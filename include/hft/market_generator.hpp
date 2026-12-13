// Synthetic order-flow generator (agent-based, Cont-Stoikov-Talreja style).
//
// Real L3 data (e.g. NASDAQ ITCH, LOBSTER) is licensed, so the project ships
// with a stochastic model that produces order-by-order flow with the features
// a market maker actually cares about:
//
//   * A latent value v(t) follows a random walk with occasional jumps. It is
//     the price of a correlated, more liquid *lead* instrument (think ES
//     futures vs SPY), published on the feed as 'R' messages whenever it
//     moves by `ref_step` ticks.
//   * Limit orders arrive at a constant rate, placed a geometric number of
//     ticks from the touch. Liquidity providers are uninformed.
//   * Each resting order is cancelled at a constant per-order rate, so book
//     depth is mean-reverting (the classic CST queueing model). The mid only
//     moves when a touch queue is exhausted, as in real large-tick markets.
//   * Market orders arrive at a constant rate; a fraction are *informed*
//     (they trade toward v(t)): slow adverse selection.
//   * Snipers: microseconds after each lead-instrument update, fast traders
//     sweep any quote that is now stale by more than `snipe_ticks`. This is
//     the latency arms race (Budish, Cramton & Shim 2015): a market maker
//     that cannot cancel faster than the snipers gets picked off.
//   * Competing HFT makers race to join every newly formed touch level, so
//     queue position at new levels is contested.
//
// The generator keeps its own OrderBook so that every event is consistent
// (cancels refer to live orders, limit orders never cross).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

#include "hft/order_book.hpp"
#include "hft/protocol.hpp"

namespace hft {

struct GeneratorConfig {
    std::uint64_t seed = 42;
    std::size_t num_events = 1'000'000;
    Price start_price = 10'000;        // $100.00 at a $0.01 tick
    Timestamp start_ts = 34'200'000'000'000;  // 09:30:00.000 in ns since midnight

    double limit_rate = 800.0;          // limit order arrivals per second
    double market_rate = 80.0;          // market order arrivals per second
    double cancel_rate = 4.0;          // per resting order, per second
    double informed_frac = 0.40;       // share of market orders that know v(t)

    double value_vol = 0.4;            // diffusive volatility of v, ticks / sqrt(second)
    double jump_rate = 2.0;            // lead-instrument jumps per second
    double jump_ticks = 1.0;           // mean jump size, ticks (exponential)
    double value_lean = 0.0;           // how far limit placement leans from mid toward v

    // Competing HFT liquidity providers: whenever the touch moves to a new
    // price, fast participants race to join the new level. Without them a
    // backtested strategy with microsecond latency is always first in the
    // queue, which hugely overstates fills and PnL.
    double hft_joiners = 4.0;          // mean number of fast orders per new touch level
    double hft_latency_us = 4.0;       // their reaction latency: 0.5us + Exp(mean)

    double ref_step = 0.25;            // publish the lead price when it moves this much (ticks)
    double snipe_ticks = 0.6;          // snipe a level when v is beyond it by this much
    double sniper_latency_us = 3.0;    // sniper reaction: 1us + Exp(mean)
    int snipe_max_levels = 3;

    double placement_p = 0.15;         // geometric param: distance (ticks) from reference
    Qty lot = 100;
    double limit_lots_p = 0.45;        // geometric param: limit size in lots (>= 1)
    double market_lots_p = 0.55;       // geometric param: market size in lots (>= 1)
    std::size_t min_orders_per_side = 8;
};

class MarketGenerator {
public:
    explicit MarketGenerator(const GeneratorConfig& cfg)
        : cfg_(cfg),
          rng_(cfg.seed),
          book_(BookConfig{0, (1 << 15) - 1, 1 << 17}),
          place_dist_(cfg.placement_p),
          limit_lots_(cfg.limit_lots_p),
          market_lots_(cfg.market_lots_p),
          value_(static_cast<double>(cfg.start_price) + 0.5),
          now_(cfg.start_ts) {}

    std::vector<proto::MdEvent> generate() {
        std::vector<proto::MdEvent> out;
        out.reserve(cfg_.num_events);
        seed_book(out);
        while (out.size() < cfg_.num_events) step(out);
        return out;
    }

    [[nodiscard]] double true_value() const noexcept { return value_; }

private:
    void seed_book(std::vector<proto::MdEvent>& out) {
        for (int lvl = 0; lvl < 10; ++lvl) {
            for (int k = 0; k < 3; ++k) {
                add(out, Side::Buy, cfg_.start_price - lvl);
                add(out, Side::Sell, cfg_.start_price + 1 + lvl);
            }
        }
    }

    void step(std::vector<proto::MdEvent>& out) {
        const double n_resting = static_cast<double>(live_.size());
        const double r_add = cfg_.limit_rate;
        const double r_mkt = cfg_.market_rate;
        const double r_cxl = cfg_.cancel_rate * n_resting;
        const double total = r_add + r_mkt + r_cxl;

        // Poisson clock: exponential inter-arrival times.
        const double dt = std::exponential_distribution<double>(total)(rng_);
        now_ += std::max<Timestamp>(1, static_cast<Timestamp>(dt * 1e9));
        evolve_value(dt);

        const Price bid0 = book_.has_bid() ? book_.best_bid() : -1;
        const Price ask0 = book_.has_ask() ? book_.best_ask() : -1;

        // Keep both sides alive (a real market never fully empties).
        if (!book_.has_bid() || side_orders(Side::Buy) < cfg_.min_orders_per_side) {
            add(out, Side::Buy, placement_price(Side::Buy));
        } else if (!book_.has_ask() || side_orders(Side::Sell) < cfg_.min_orders_per_side) {
            add(out, Side::Sell, placement_price(Side::Sell));
        } else {
            const double u = uni_(rng_) * total;
            if (u < r_add) {
                const Side side = uni_(rng_) < 0.5 ? Side::Buy : Side::Sell;
                add(out, side, placement_price(side));
            } else if (u < r_add + r_mkt) {
                market(out);
            } else {
                cancel_random(out);
            }
        }

        // Lead instrument ticked: publish it, then snipers race stale quotes.
        if (std::abs(value_ - last_ref_) >= cfg_.ref_step) {
            last_ref_ = value_;
            out.push_back(proto::MdEvent{now_, 0, 0, static_cast<Price>(std::lround(value_ * proto::kRefScale)),
                                         0, proto::MsgType::Reference, Side::Buy});
            snipe(out, now_);
        }

        // Fast competitors race to join a freshly formed touch level.
        const Timestamp t_event = now_;
        if (book_.has_bid() && book_.best_bid() != bid0) hft_join(out, Side::Buy, t_event);
        if (book_.has_ask() && book_.best_ask() != ask0) hft_join(out, Side::Sell, t_event);
    }

    // Sweep touch levels that the new lead price has made stale.
    void snipe(std::vector<proto::MdEvent>& out, Timestamp t_pub) {
        double delay_us = 1.0 + std::exponential_distribution<double>(1.0 / cfg_.sniper_latency_us)(rng_);
        for (int lvl = 0; lvl < cfg_.snipe_max_levels; ++lvl) {
            if (!book_.has_bid() || !book_.has_ask()) return;
            Side side;
            Qty qty;
            if (value_ - static_cast<double>(book_.best_ask()) >= cfg_.snipe_ticks) {
                side = Side::Buy;
                qty = book_.depth(Side::Sell, book_.best_ask());
            } else if (static_cast<double>(book_.best_bid()) - value_ >= cfg_.snipe_ticks) {
                side = Side::Sell;
                qty = book_.depth(Side::Buy, book_.best_bid());
            } else {
                return;
            }
            now_ = std::max(now_, t_pub + static_cast<Timestamp>(delay_us * 1'000.0));
            const OrderId id = next_id_++;
            book_.add_market(id, side, qty, 0, now_);
            out.push_back(proto::MdEvent{now_, 0, id, 0, qty, proto::MsgType::MarketOrder, side});
            refresh_side_counts();
            delay_us += 0.2;
        }
    }

    void hft_join(std::vector<proto::MdEvent>& out, Side side, Timestamp t_event) {
        const int n = std::poisson_distribution<int>(cfg_.hft_joiners)(rng_);
        if (n == 0) return;
        std::vector<double> delays_us(static_cast<std::size_t>(n));
        std::exponential_distribution<double> lat(1.0 / cfg_.hft_latency_us);
        for (auto& d : delays_us) d = 0.5 + lat(rng_);
        std::sort(delays_us.begin(), delays_us.end());
        const Price px = side == Side::Buy ? book_.best_bid() : book_.best_ask();
        for (double d : delays_us) {
            now_ = std::max(now_, t_event + static_cast<Timestamp>(d * 1'000.0));
            add(out, side, px);
        }
    }

    void evolve_value(double dt) {
        value_ += cfg_.value_vol * std::sqrt(dt) * normal_(rng_);
        if (uni_(rng_) < cfg_.jump_rate * dt) {
            const double size = std::exponential_distribution<double>(1.0 / cfg_.jump_ticks)(rng_);
            value_ += uni_(rng_) < 0.5 ? size : -size;
        }
        value_ = std::clamp(value_, 2'000.0, 30'000.0);
    }

    [[nodiscard]] double mid() const {
        return 0.5 * static_cast<double>(book_.best_bid() + book_.best_ask());
    }

    // Reference leans toward true value: informed liquidity providers.
    [[nodiscard]] Price placement_price(Side side) {
        const bool two_sided = book_.has_bid() && book_.has_ask();
        const double m = two_sided ? mid() : value_;
        const double ref = m + cfg_.value_lean * (value_ - m);
        const Price dist = place_dist_(rng_);
        if (side == Side::Buy) {
            Price p = static_cast<Price>(std::floor(ref)) - dist;
            if (book_.has_ask()) p = std::min(p, book_.best_ask() - 1);  // never cross
            return std::max<Price>(p, 1);
        }
        Price p = static_cast<Price>(std::ceil(ref)) + dist;
        if (book_.has_bid()) p = std::max(p, book_.best_bid() + 1);
        return std::min<Price>(p, (1 << 15) - 2);
    }

    void add(std::vector<proto::MdEvent>& out, Side side, Price price) {
        const Qty qty = cfg_.lot * (1 + limit_lots_(rng_));
        const OrderId id = next_id_++;
        const auto r = book_.add_limit(id, side, price, qty, TimeInForce::GTC, 0, now_);
        if (!r.ok()) return;
        if (r.resting > 0) {
            live_.push_back(id);
            ++side_count_[static_cast<int>(side)];
        }
        out.push_back(proto::MdEvent{now_, 0, id, price, qty, proto::MsgType::AddOrder, side});
    }

    void market(std::vector<proto::MdEvent>& out) {
        Side side;
        const double gap = value_ - mid();
        if (uni_(rng_) < cfg_.informed_frac && std::abs(gap) > 0.5) {
            side = gap > 0 ? Side::Buy : Side::Sell;  // informed: trade toward value
        } else {
            side = uni_(rng_) < 0.5 ? Side::Buy : Side::Sell;  // noise trader
        }
        const Qty qty = cfg_.lot * (1 + market_lots_(rng_));
        const OrderId id = next_id_++;
        book_.add_market(id, side, qty, 0, now_);
        out.push_back(proto::MdEvent{now_, 0, id, 0, qty, proto::MsgType::MarketOrder, side});
        refresh_side_counts();
    }

    void cancel_random(std::vector<proto::MdEvent>& out) {
        // Lazy deletion: ids of orders already filled are purged on sight.
        while (!live_.empty()) {
            const std::size_t i = std::uniform_int_distribution<std::size_t>(0, live_.size() - 1)(rng_);
            const OrderId id = live_[i];
            live_[i] = live_.back();
            live_.pop_back();
            const Order* o = book_.find(id);
            if (o == nullptr) continue;
            --side_count_[static_cast<int>(o->side)];
            book_.cancel(id);
            out.push_back(proto::MdEvent{now_, 0, id, 0, 0, proto::MsgType::Cancel, Side::Buy});
            return;
        }
    }

    // Exact side counts after market orders consume resting orders.
    void refresh_side_counts() {
        std::size_t live_count = 0;
        side_count_[0] = side_count_[1] = 0;
        std::size_t w = 0;
        for (std::size_t r = 0; r < live_.size(); ++r) {
            const Order* o = book_.find(live_[r]);
            if (o == nullptr) continue;
            ++side_count_[static_cast<int>(o->side)];
            live_[w++] = live_[r];
            ++live_count;
        }
        live_.resize(live_count);
    }

    [[nodiscard]] std::size_t side_orders(Side s) const {
        return side_count_[static_cast<int>(s)];
    }

    GeneratorConfig cfg_;
    std::mt19937_64 rng_;
    OrderBook<> book_;
    std::geometric_distribution<Price> place_dist_;
    std::geometric_distribution<Qty> limit_lots_;
    std::geometric_distribution<Qty> market_lots_;
    std::uniform_real_distribution<double> uni_{0.0, 1.0};
    std::normal_distribution<double> normal_{0.0, 1.0};
    std::vector<OrderId> live_;
    std::size_t side_count_[2] = {0, 0};
    double value_;
    double last_ref_ = 0.0;
    Timestamp now_;
    OrderId next_id_ = 1;
};

}  // namespace hft
