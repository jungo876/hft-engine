// Event-driven exchange simulator / backtester.
//
// Most "HFT backtests" assume you get filled whenever the price touches your
// quote. That assumption is the single biggest source of fake PnL. Here the
// simulated exchange is a full matching engine: replayed market orders and
// our orders share one book with price-time priority, so
//
//   * we only get filled when the queue *ahead of us* has been consumed,
//   * our order reaches the book `md_latency + order_latency` after the
//     event we reacted to; everything that happens in between hits first,
//   * a post-only quote that would cross on arrival is rejected,
//   * a cancel can lose the race against an incoming fill.
//
// Known simplifications (see README): replayed background flow does not
// react to our orders, and fills are reported to the strategy immediately.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <fstream>
#include <iomanip>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#include "hft/market_maker.hpp"
#include "hft/order_book.hpp"
#include "hft/protocol.hpp"
#include "hft/risk.hpp"

namespace hft {

inline constexpr OwnerId kOurOwner = 1;

struct SimConfig {
    Timestamp md_latency_ns = 2'000;     // exchange event -> our strategy sees it
    Timestamp order_latency_ns = 2'000;  // our strategy -> order reaches the book
    double tick_size = 0.01;             // $ per tick
    double maker_rebate = 0.0020;        // $ per share received for adding liquidity
    double taker_fee = 0.0030;           // $ per share paid for removing liquidity
    Timestamp sample_ns = 10'000'000;    // time-series sampling interval (10 ms)
};

struct FillRecord {
    Timestamp ts;
    OrderId id;
    Side side;
    Price price;
    Qty qty;
    bool maker;
    Qty position_after;
    double mid_at_fill;  // ticks
};

struct Sample {
    Timestamp ts;
    double mid;  // ticks
    Price best_bid, best_ask;
    Price our_bid, our_ask;  // 0 = not quoting
    Qty position;
    double pnl;
};

/// Optional recording of a window of the session for visualisation.
struct ReplayConfig {
    bool enabled = false;
    double start_sec = 300.0;  // offset from the first event
    double duration_sec = 30.0;
    double frame_ms = 25.0;
    int levels = 12;  // price levels per side per frame
};

/// A "cancel race": a lead-instrument tick made one of our resting quotes
/// stale and a sniper swept its price level. We win if our cancel reached the
/// book first.
struct RaceRecord {
    Timestamp sniper_delay_ns;  // snipe time - lead tick time
    Side our_side;
    bool won;
};

struct SimSummary {
    std::uint64_t events = 0;
    double sim_seconds = 0;
    std::uint64_t orders_sent = 0, cancels_sent = 0, post_only_rejects = 0;
    std::uint64_t risk_rejects = 0, fills = 0;
    std::uint64_t races_won = 0, races_lost = 0;
    Qty volume = 0, max_abs_position = 0, final_position = 0;
    double pnl = 0, gross_pnl = 0, fees_net = 0, max_drawdown = 0;
    double pnl_tstat = 0;  // t-statistic of 1-second PnL increments (is the edge real?)
    double pnl_per_share = 0, fill_ratio = 0;
    bool kill_switch = false;
    std::vector<std::pair<double, double>> markouts;  // (horizon s, avg ticks/share)
};

class Simulator {
public:
    Simulator(const SimConfig& sim, const MMConfig& mm, const RiskLimits& risk)
        : cfg_(sim),
          book_(BookConfig{0, (1 << 15) - 1, 1 << 18}, Listener{this}),
          strategy_(mm),
          risk_(risk) {}

    Simulator(const Simulator&) = delete;
    Simulator& operator=(const Simulator&) = delete;

    void enable_replay(const ReplayConfig& cfg) { replay_ = cfg; }

    void run(const std::vector<proto::MdEvent>& events) {
        if (events.empty()) return;
        first_ts_ = events.front().ts;
        next_sample_ = first_ts_;
        replay_start_ = first_ts_ + static_cast<Timestamp>(replay_.start_sec * 1e9);
        replay_end_ = replay_start_ + static_cast<Timestamp>(replay_.duration_sec * 1e9);
        next_frame_ = replay_start_;
        for (const auto& ev : events) {
            if (replay_.enabled) capture_frames_before(ev.ts);
            deliver_orders_until(ev.ts);
            apply(ev);
            ++events_;
            now_ = ev.ts;

            const MarketView mv = market_view();
            if (mv.valid) last_mid_ = mv.mid();
            const double pnl = mark_to_market();
            risk_.on_pnl(pnl);
            if (risk_.killed() && !halted_) {
                halted_ = true;
                Gateway gw{this, ev.ts + cfg_.md_latency_ns};
                strategy_.halt(gw);
            }
            Gateway gw{this, ev.ts + cfg_.md_latency_ns};
            strategy_.on_market(mv, gw.now, gw);

            if (last_mid_ <= 0.0) next_sample_ = ev.ts;  // no two-sided market yet
            while (last_mid_ > 0.0 && ev.ts >= next_sample_) {
                samples_.push_back(Sample{next_sample_, last_mid_, book_.best_bid(), book_.best_ask(),
                                          strategy_.bid().price, strategy_.ask().price,
                                          position_, pnl});
                next_sample_ += cfg_.sample_ns;
            }
        }
        last_ts_ = events.back().ts;
    }

    [[nodiscard]] SimSummary summary() const {
        SimSummary s;
        s.events = events_;
        s.sim_seconds = static_cast<double>(last_ts_ - first_ts_) * 1e-9;
        s.orders_sent = orders_sent_;
        s.cancels_sent = cancels_sent_;
        s.post_only_rejects = post_only_rejects_;
        s.risk_rejects = risk_.count(RiskCheck::OrderTooLarge) + risk_.count(RiskCheck::PositionLimit) +
                         risk_.count(RiskCheck::RateLimit) + risk_.count(RiskCheck::KillSwitch);
        s.fills = fills_.size();
        s.races_won = races_won_;
        s.races_lost = races_lost_;
        s.volume = volume_;
        s.max_abs_position = max_abs_position_;
        s.final_position = position_;
        s.pnl = mark_to_market();
        s.fees_net = fees_net_;
        s.gross_pnl = s.pnl - fees_net_;
        s.kill_switch = halted_;
        s.pnl_per_share = volume_ > 0 ? s.pnl / static_cast<double>(volume_) : 0.0;
        s.fill_ratio = qty_sent_ > 0 ? static_cast<double>(volume_) / static_cast<double>(qty_sent_) : 0.0;

        // Max drawdown and t-stat from the sampled PnL path (1-second buckets).
        // An annualised Sharpe from minutes of data would be meaningless; the
        // t-stat answers the question that matters: is mean PnL > 0 beyond noise?
        double peak = 0.0;
        for (const auto& smp : samples_) {
            peak = std::max(peak, smp.pnl);
            s.max_drawdown = std::max(s.max_drawdown, peak - smp.pnl);
        }
        const std::size_t step =
            std::max<std::size_t>(1, static_cast<std::size_t>(1'000'000'000 / cfg_.sample_ns));
        std::vector<double> rets;
        for (std::size_t i = step; i < samples_.size(); i += step)
            rets.push_back(samples_[i].pnl - samples_[i - step].pnl);
        if (rets.size() > 2) {
            double mean = 0, var = 0;
            for (double r : rets) mean += r;
            mean /= static_cast<double>(rets.size());
            for (double r : rets) var += (r - mean) * (r - mean);
            var /= static_cast<double>(rets.size() - 1);
            if (var > 0)
                s.pnl_tstat = mean / std::sqrt(var) * std::sqrt(static_cast<double>(rets.size()));
        }

        // Markouts: average (mid at t+h - fill price) * side, in ticks/share.
        // Negative short-horizon markouts = adverse selection.
        for (double h : {0.0, 0.1, 1.0, 5.0, 30.0}) {
            double acc = 0;
            Qty q = 0;
            for (const auto& f : fills_) {
                const double m = mid_at(f.ts + static_cast<Timestamp>(h * 1e9));
                if (m <= 0) continue;
                const double sign = f.side == Side::Buy ? 1.0 : -1.0;
                acc += sign * (m - static_cast<double>(f.price)) * static_cast<double>(f.qty);
                q += f.qty;
            }
            s.markouts.emplace_back(h, q > 0 ? acc / static_cast<double>(q) : 0.0);
        }
        return s;
    }

    void write_samples(const std::string& path) const {
        std::ofstream out(path);
        out << "ts_ns,mid,best_bid,best_ask,our_bid,our_ask,position,pnl\n";
        for (const auto& s : samples_) {
            out << s.ts << ',' << s.mid << ',' << s.best_bid << ',' << s.best_ask << ','
                << s.our_bid << ',' << s.our_ask << ',' << s.position << ',' << s.pnl << '\n';
        }
    }

    void write_fills(const std::string& path) const {
        std::ofstream out(path);
        out << "ts_ns,order_id,side,price,qty,liquidity,position_after,mid_at_fill\n";
        for (const auto& f : fills_) {
            out << f.ts << ',' << f.id << ',' << (f.side == Side::Buy ? 'B' : 'S') << ','
                << f.price << ',' << f.qty << ',' << (f.maker ? 'M' : 'T') << ','
                << f.position_after << ',' << f.mid_at_fill << '\n';
        }
    }

    [[nodiscard]] const std::vector<FillRecord>& fills() const noexcept { return fills_; }
    [[nodiscard]] const std::vector<Sample>& samples() const noexcept { return samples_; }
    [[nodiscard]] const std::vector<RaceRecord>& races() const noexcept { return races_; }

    /// Writes the recorded replay window (frames one per line) plus every
    /// cancel race of the session as JSON.
    void write_replay(const std::string& path) const {
        std::ofstream o(path);
        o << std::setprecision(10);
        o << "{\n\"session_start_ns\": " << first_ts_ << ",\n\"window_start_ns\": " << replay_start_
          << ",\n\"frame_ns\": " << static_cast<Timestamp>(replay_.frame_ms * 1e6)
          << ",\n\"tick_size\": " << cfg_.tick_size
          << ",\n\"round_trip_ns\": " << cfg_.md_latency_ns + cfg_.order_latency_ns << ",\n\"frames\": [\n";
        for (std::size_t i = 0; i < frames_.size(); ++i) {
            const auto& f = frames_[i];
            o << "{\"t\":" << f.ts << ",\"mid\":" << f.mid << ",\"lead\":" << f.lead
              << ",\"pos\":" << f.position << ",\"pnl\":" << f.pnl << ",\"b\":[";
            for (std::size_t k = 0; k < f.bids.size(); ++k)
                o << (k ? "," : "") << '[' << f.bids[k].price << ',' << f.bids[k].qty << ',' << f.bids[k].own << ']';
            o << "],\"a\":[";
            for (std::size_t k = 0; k < f.asks.size(); ++k)
                o << (k ? "," : "") << '[' << f.asks[k].price << ',' << f.asks[k].qty << ',' << f.asks[k].own << ']';
            o << "],\"o\":[";
            for (std::size_t k = 0; k < f.ours.size(); ++k)
                o << (k ? "," : "") << '[' << (f.ours[k].side == Side::Buy ? 0 : 1) << ',' << f.ours[k].price << ','
                  << f.ours[k].qty << ',' << f.ours[k].ahead << ']';
            o << "]}" << (i + 1 < frames_.size() ? ",\n" : "\n");
        }
        o << "],\n\"trades\": [\n";  // [ts, price, qty, taker side 0=buy/1=sell, flags 1=our maker 2=snipe 4=our taker]
        for (std::size_t i = 0; i < replay_trades_.size(); ++i) {
            const auto& t = replay_trades_[i];
            o << '[' << t.ts << ',' << t.price << ',' << t.qty << ',' << (t.taker_side == Side::Buy ? 0 : 1) << ','
              << t.flags << ']' << (i + 1 < replay_trades_.size() ? ",\n" : "\n");
        }
        o << "],\n\"leads\": [\n";  // [ts, lead price in ticks]
        for (std::size_t i = 0; i < replay_leads_.size(); ++i) {
            o << '[' << replay_leads_[i].first << ',' << replay_leads_[i].second << ']'
              << (i + 1 < replay_leads_.size() ? ",\n" : "\n");
        }
        o << "],\n\"fills\": [\n";  // [ts, side 0=buy/1=sell, price, qty]
        bool first = true;
        for (const auto& f : fills_) {
            if (f.ts < replay_start_ || f.ts > replay_end_) continue;
            o << (first ? "" : ",\n") << '[' << f.ts << ',' << (f.side == Side::Buy ? 0 : 1) << ',' << f.price
              << ',' << f.qty << ']';
            first = false;
        }
        o << "\n],\n\"races\": [\n";  // [sniper delay ns, won 0/1, our side 0=bid/1=ask]
        for (std::size_t i = 0; i < races_.size(); ++i) {
            o << '[' << races_[i].sniper_delay_ns << ',' << (races_[i].won ? 1 : 0) << ','
              << (races_[i].our_side == Side::Buy ? 0 : 1) << ']' << (i + 1 < races_.size() ? ",\n" : "\n");
        }
        o << "]\n}\n";
    }

private:
    // ------------------------------------------------------------ book events
    struct Listener {
        Simulator* sim = nullptr;
        void on_trade(const Trade& t) {
            sim->on_any_trade(t);
            if (t.maker_owner == kOurOwner) sim->on_our_fill(t.maker_id, t.price, t.qty, true, t.ts);
            if (t.taker_owner == kOurOwner) sim->on_our_fill(t.taker_id, t.price, t.qty, false, t.ts);
        }
        void on_close(OrderId id, OwnerId owner, CloseReason reason) {
            if (owner == kOurOwner) sim->on_our_close(id, reason);
        }
    };

    // ------------------------------------------------------------ order flow
    struct Pending {
        Timestamp arrive;
        bool is_cancel;
        OrderId id;
        Side side;
        Price price;
        Qty qty;
    };

    struct LiveOrder {
        Side side;
        Qty open;
    };

    /// Handed to the strategy: risk-checks and puts orders "on the wire".
    struct Gateway {
        Simulator* sim;
        Timestamp now;
        OrderId send(Side side, Price price, Qty qty) { return sim->send_order(side, price, qty, now); }
        void cancel(OrderId id) { sim->send_cancel(id, now); }
    };

    OrderId send_order(Side side, Price price, Qty qty, Timestamp now) {
        if (risk_.check_new(side, qty, now) != RiskCheck::Ok) return 0;
        const OrderId id = next_id_++;
        risk_.on_order_sent(side, qty);
        live_.emplace(id, LiveOrder{side, qty});
        wire_.push_back(Pending{now + cfg_.order_latency_ns, false, id, side, price, qty});
        ++orders_sent_;
        qty_sent_ += qty;
        return id;
    }

    void send_cancel(OrderId id, Timestamp now) {
        wire_.push_back(Pending{now + cfg_.order_latency_ns, true, id, Side::Buy, 0, 0});
        ++cancels_sent_;
    }

    // Constant latency => the wire is FIFO and already sorted by arrival time.
    void deliver_orders_until(Timestamp t) {
        while (!wire_.empty() && wire_.front().arrive <= t) {
            const Pending p = wire_.front();
            wire_.pop_front();
            if (p.is_cancel) {
                book_.cancel(p.id);  // may lose the race to a fill: that's fine
            } else {
                const auto r = book_.add_limit(p.id, p.side, p.price, p.qty, TimeInForce::PostOnly,
                                               kOurOwner, p.arrive);
                if (r.reject == Reject::WouldCross) ++post_only_rejects_;
            }
        }
    }

    void apply(const proto::MdEvent& ev) {
        switch (ev.type) {
            case proto::MsgType::AddOrder:
                book_.add_limit(ev.id, ev.side, ev.price, ev.qty, TimeInForce::GTC, 0, ev.ts);
                break;
            case proto::MsgType::Cancel:
                book_.cancel(ev.id);  // may already be gone (we traded with it)
                break;
            case proto::MsgType::MarketOrder: {
                // A market order shortly after a lead tick is a snipe: score the race
                // for every one of our quotes that the tick made stale.
                ev_is_snipe_ = last_ref_ts_ >= 0 && ev.ts - last_ref_ts_ <= kSnipeWindowNs;
                ev_min_px_ = std::numeric_limits<Price>::max();
                ev_max_px_ = std::numeric_limits<Price>::min();
                ev_our_fills_.clear();
                book_.add_market(ev.id, ev.side, ev.qty, 0, ev.ts);
                if (ev_is_snipe_ && ev_max_px_ >= ev_min_px_) score_races(ev.ts, opposite(ev.side));
                ev_is_snipe_ = false;
                break;
            }
            case proto::MsgType::Reference:
                lead_ = static_cast<double>(ev.price) / proto::kRefScale;
                has_lead_ = true;
                last_ref_ts_ = ev.ts;
                threats_.clear();
                for (const auto& [id, lo] : live_) {
                    const Order* o = book_.find(id);
                    if (o != nullptr) threats_.push_back(Threat{id, lo.side, o->price, false, false});
                }
                if (recording(ev.ts)) replay_leads_.emplace_back(ev.ts, lead_);
                break;
        }
    }

    // A threatened quote whose level the snipe swept: lost if the snipe filled
    // it, won if our cancel had already removed it from the book.
    void score_races(Timestamp ts, Side hit_side) {
        for (auto& th : threats_) {
            if (th.resolved || th.side != hit_side) continue;
            if (th.price < ev_min_px_ || th.price > ev_max_px_) continue;  // level not swept
            const bool filled =
                std::find(ev_our_fills_.begin(), ev_our_fills_.end(), th.id) != ev_our_fills_.end();
            if (!filled && !th.cancelled) continue;  // still resting, just deeper in the queue
            th.resolved = true;
            (filled ? races_lost_ : races_won_) += 1;
            races_.push_back(RaceRecord{ts - last_ref_ts_, th.side, !filled});
        }
    }

    void on_any_trade(const Trade& t) {
        ev_min_px_ = std::min(ev_min_px_, t.price);
        ev_max_px_ = std::max(ev_max_px_, t.price);
        if (recording(t.ts)) {
            int flags = 0;
            if (t.maker_owner == kOurOwner) flags |= 1;
            if (ev_is_snipe_) flags |= 2;
            if (t.taker_owner == kOurOwner) flags |= 4;
            replay_trades_.push_back(ReplayTrade{t.ts, t.price, t.qty, t.taker_side, flags});
        }
    }

    [[nodiscard]] bool recording(Timestamp t) const noexcept {
        return replay_.enabled && t >= replay_start_ && t <= replay_end_;
    }

    // Frames are captured *before* applying the event at time t, so each frame
    // shows the book exactly as it stood at the frame time.
    void capture_frames_before(Timestamp t) {
        const auto frame_ns = static_cast<Timestamp>(replay_.frame_ms * 1e6);
        while (next_frame_ < t && next_frame_ <= replay_end_) {
            ReplayFrame f;
            f.ts = next_frame_;
            f.mid = last_mid_;
            f.lead = lead_;
            f.position = position_;
            f.pnl = mark_to_market();
            const auto levels = static_cast<std::size_t>(replay_.levels);
            book_.for_each_level(Side::Buy, levels, [&](Price p, Qty q, std::uint32_t) {
                f.bids.push_back(ReplayLevel{p, q, own_qty_at(Side::Buy, p)});
            });
            book_.for_each_level(Side::Sell, levels, [&](Price p, Qty q, std::uint32_t) {
                f.asks.push_back(ReplayLevel{p, q, own_qty_at(Side::Sell, p)});
            });
            for (const auto& [id, lo] : live_) {
                const Order* o = book_.find(id);
                if (o != nullptr) f.ours.push_back(ReplayOrder{lo.side, o->price, o->qty, book_.queue_ahead(id)});
            }
            frames_.push_back(std::move(f));
            next_frame_ += frame_ns;
        }
    }

    void on_our_fill(OrderId id, Price price, Qty qty, bool maker, Timestamp ts) {
        auto it = live_.find(id);
        if (it == live_.end()) return;
        const Side side = it->second.side;
        it->second.open -= qty;
        const double notional = static_cast<double>(price) * cfg_.tick_size * static_cast<double>(qty);
        cash_ += side == Side::Buy ? -notional : notional;
        const double fee = (maker ? cfg_.maker_rebate : -cfg_.taker_fee) * static_cast<double>(qty);
        cash_ += fee;
        fees_net_ += fee;
        position_ += side == Side::Buy ? qty : -qty;
        volume_ += qty;
        max_abs_position_ = std::max(max_abs_position_, std::abs(position_));
        risk_.on_fill(side, qty);
        strategy_.on_fill(id, side, price, qty);
        fills_.push_back(FillRecord{ts, id, side, price, qty, maker, position_, last_mid_});
        ev_our_fills_.push_back(id);
    }

    void on_our_close(OrderId id, CloseReason reason) {
        auto it = live_.find(id);
        if (it == live_.end()) return;
        if (reason == CloseReason::Cancelled) {
            for (auto& th : threats_)
                if (th.id == id) th.cancelled = true;
        }
        risk_.on_order_closed(it->second.side, it->second.open);
        live_.erase(it);
        strategy_.on_close(id);
    }

    // Our own resting quantity at a price level.
    [[nodiscard]] Qty own_qty_at(Side s, Price p) const {
        Qty own = 0;
        for (const auto& [id, lo] : live_) {
            if (lo.side != s) continue;
            const Order* o = book_.find(id);
            if (o != nullptr && o->price == p) own += o->qty;
        }
        return own;
    }

    // Best bid/ask with our own resting quantity removed.
    [[nodiscard]] MarketView market_view() const {
        MarketView mv;
        bool has_bid = false, has_ask = false;
        book_.for_each_level(Side::Buy, 4, [&](Price p, Qty total, std::uint32_t) {
            if (has_bid) return;
            const Qty ext = total - own_qty_at(Side::Buy, p);
            if (ext > 0) { mv.bid = p; mv.bid_qty = ext; has_bid = true; }
        });
        book_.for_each_level(Side::Sell, 4, [&](Price p, Qty total, std::uint32_t) {
            if (has_ask) return;
            const Qty ext = total - own_qty_at(Side::Sell, p);
            if (ext > 0) { mv.ask = p; mv.ask_qty = ext; has_ask = true; }
        });
        mv.valid = has_bid && has_ask && mv.bid < mv.ask;
        mv.lead = lead_;
        mv.has_lead = has_lead_;
        return mv;
    }

    [[nodiscard]] double mark_to_market() const {
        return cash_ + static_cast<double>(position_) * last_mid_ * cfg_.tick_size;
    }

    [[nodiscard]] double mid_at(Timestamp t) const {
        auto it = std::lower_bound(samples_.begin(), samples_.end(), t,
                                   [](const Sample& s, Timestamp v) { return s.ts < v; });
        if (it == samples_.end()) return -1.0;
        return it->mid;
    }

    // ------------------------------------------------- races and replay types
    struct Threat {
        OrderId id;
        Side side;
        Price price;
        bool cancelled;
        bool resolved;
    };
    struct ReplayLevel {
        Price price;
        Qty qty;
        Qty own;
    };
    struct ReplayOrder {
        Side side;
        Price price;
        Qty qty;
        Qty ahead;  // queue position: quantity in front of us at this price
    };
    struct ReplayFrame {
        Timestamp ts = 0;
        double mid = 0, lead = 0, pnl = 0;
        Qty position = 0;
        std::vector<ReplayLevel> bids, asks;
        std::vector<ReplayOrder> ours;
    };
    struct ReplayTrade {
        Timestamp ts;
        Price price;
        Qty qty;
        Side taker_side;
        int flags;
    };

    static constexpr Timestamp kSnipeWindowNs = 50'000;  // snipes land within 50us of a lead tick

    SimConfig cfg_;
    OrderBook<Listener> book_;
    MarketMaker strategy_;
    RiskManager risk_;
    std::deque<Pending> wire_;
    std::unordered_map<OrderId, LiveOrder> live_;
    std::vector<FillRecord> fills_;
    std::vector<Sample> samples_;

    // cancel-race scoring
    std::vector<Threat> threats_;
    std::vector<RaceRecord> races_;
    std::uint64_t races_won_ = 0, races_lost_ = 0;
    Timestamp last_ref_ts_ = -1;
    bool ev_is_snipe_ = false;
    Price ev_min_px_ = 0, ev_max_px_ = 0;
    std::vector<OrderId> ev_our_fills_;

    // replay recording
    ReplayConfig replay_;
    Timestamp replay_start_ = 0, replay_end_ = 0, next_frame_ = 0;
    std::vector<ReplayFrame> frames_;
    std::vector<ReplayTrade> replay_trades_;
    std::vector<std::pair<Timestamp, double>> replay_leads_;

    OrderId next_id_ = 1ull << 62;  // disjoint from exchange-assigned ids
    Timestamp now_ = 0, first_ts_ = 0, last_ts_ = 0, next_sample_ = 0;
    double cash_ = 0.0, fees_net_ = 0.0, last_mid_ = 0.0, lead_ = 0.0;
    bool has_lead_ = false;
    Qty position_ = 0, volume_ = 0, max_abs_position_ = 0, qty_sent_ = 0;
    std::uint64_t events_ = 0, orders_sent_ = 0, cancels_sent_ = 0, post_only_rejects_ = 0;
    bool halted_ = false;
};

}  // namespace hft
