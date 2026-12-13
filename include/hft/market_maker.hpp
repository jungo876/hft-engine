// Market-making strategy: Avellaneda-Stoikov (2008) quoting with an
// order-book-imbalance fair-value signal.
//
//   fair value     f = mid + w * I * spread/2 + beta * (L - mid)
//                  I = (Qb - Qa) / (Qb + Qa)   (w = 1 gives the "micro-price")
//                  L = lead-instrument price   (lead-lag signal)
//   reservation    r = f - q * gamma * sigma^2 * tau
//   half spread    h = max(h_min, gamma*sigma^2*tau/2 + (1/gamma) * ln(1 + gamma/k))
//   quotes         bid = floor(r - h), ask = ceil(r + h), post-only, never crossing
//
// q is inventory in clips (position / quote size), sigma^2 is realised
// variance of the mid in ticks^2 per second, estimated online, and tau is a
// risk horizon in seconds. Inventory pushes both quotes the same way (skew),
// so a long market maker sells more readily than it buys.
//
// Queue position is valuable, so a resting quote is only replaced when the
// target price moves by at least `requote_ticks`.
//
// Large-tick regime: when the spread is pinned at one tick (most liquid US
// equities / futures), the continuous A-S spread collapses to a discrete
// decision per side: join the touch, or back off a tick. With h < 0.5 a side
// is pulled exactly when the alpha (fair - mid) or the inventory skew pushes
// the reservation price more than (0.5 - h) ticks against it — i.e. the model
// avoids standing in front of a predicted price move (adverse selection).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "hft/order_book.hpp"
#include "hft/types.hpp"

namespace hft {

/// Top of book as the strategy sees it, *excluding its own orders*. Using the
/// raw book would create a feedback loop: improve the bid -> mid rises ->
/// requote higher -> ...
struct MarketView {
    Price bid = 0, ask = 0;
    Qty bid_qty = 0, ask_qty = 0;
    double lead = 0.0;  // lead-instrument price, ticks
    bool has_lead = false;
    bool valid = false;
    [[nodiscard]] double mid() const noexcept { return 0.5 * static_cast<double>(bid + ask); }
};

struct MMConfig {
    Qty quote_qty = 100;
    Qty max_position = 1'000;
    double gamma = 0.05;           // risk aversion
    double k = 4.0;                // fill-intensity decay per tick of distance
    double horizon_sec = 1.0;      // tau
    double sigma2_prior = 1.0;     // ticks^2 / second, until the estimator warms up
    double imbalance_weight = 1.0; // 0 = plain mid, 1 = micro-price
    double lead_weight = 1.0;      // beta: pull toward the lead instrument (0 = ignore)
    double min_half_spread = 0.25; // ticks (< 0.5 => join the touch when fair == mid)
    bool inventory_skew = true;
    Price requote_ticks = 1;
    double vol_alpha = 0.1;        // EWMA weight per 1-second variance window
};

struct Quote {
    OrderId id = 0;
    Price price = 0;
    Qty open = 0;
};

class MarketMaker {
public:
    explicit MarketMaker(const MMConfig& cfg = {}) : cfg_(cfg), sigma2_(cfg.sigma2_prior) {}

    /// Called on every market-data update. Gateway must provide
    ///   OrderId send(Side, Price, Qty)   (0 = rejected by risk)
    ///   void    cancel(OrderId)
    template <typename Gateway>
    void on_market(const MarketView& mv, Timestamp now, Gateway& gw) {
        if (!mv.valid) return;
        update_volatility(mv.mid(), now);

        const double spread = static_cast<double>(mv.ask - mv.bid);
        const double depth = static_cast<double>(mv.bid_qty + mv.ask_qty);
        const double imbalance =
            depth > 0 ? static_cast<double>(mv.bid_qty - mv.ask_qty) / depth : 0.0;
        fair_ = mv.mid() + cfg_.imbalance_weight * imbalance * spread * 0.5;
        if (mv.has_lead) fair_ += cfg_.lead_weight * std::clamp(mv.lead - mv.mid(), -3.0, 3.0);

        const double q = static_cast<double>(position_) / static_cast<double>(cfg_.quote_qty);
        const double risk = cfg_.gamma * sigma2_ * cfg_.horizon_sec;
        const double reservation = fair_ - (cfg_.inventory_skew ? q * risk : 0.0);
        const double half = std::max(cfg_.min_half_spread,
                                     0.5 * risk + std::log1p(cfg_.gamma / cfg_.k) / cfg_.gamma);

        Price bid_px = static_cast<Price>(std::floor(reservation - half + 1e-9));
        Price ask_px = static_cast<Price>(std::ceil(reservation + half - 1e-9));
        bid_px = std::min(bid_px, mv.ask - 1);  // post-only: never take liquidity
        ask_px = std::max(ask_px, mv.bid + 1);

        const bool want_bid = position_ + cfg_.quote_qty <= cfg_.max_position;
        const bool want_ask = position_ - cfg_.quote_qty >= -cfg_.max_position;
        reconcile(bid_, Side::Buy, want_bid && !halted_, bid_px, gw);
        reconcile(ask_, Side::Sell, want_ask && !halted_, ask_px, gw);
    }

    void on_fill(OrderId id, Side side, Price /*price*/, Qty qty) noexcept {
        position_ += side == Side::Buy ? qty : -qty;
        Quote& qt = side == Side::Buy ? bid_ : ask_;
        if (qt.id == id) qt.open -= qty;
    }

    void on_close(OrderId id) noexcept {
        if (bid_.id == id) bid_ = Quote{};
        if (ask_.id == id) ask_ = Quote{};
    }

    /// Kill switch: stop quoting and pull both quotes.
    template <typename Gateway>
    void halt(Gateway& gw) {
        halted_ = true;
        if (bid_.id != 0) gw.cancel(bid_.id);
        if (ask_.id != 0) gw.cancel(ask_.id);
        bid_ = ask_ = Quote{};
    }

    [[nodiscard]] Qty position() const noexcept { return position_; }
    [[nodiscard]] const Quote& bid() const noexcept { return bid_; }
    [[nodiscard]] const Quote& ask() const noexcept { return ask_; }
    [[nodiscard]] double sigma2() const noexcept { return sigma2_; }
    [[nodiscard]] double fair() const noexcept { return fair_; }
    [[nodiscard]] const MMConfig& config() const noexcept { return cfg_; }

private:
    template <typename Gateway>
    void reconcile(Quote& qt, Side side, bool want, Price px, Gateway& gw) {
        if (qt.id != 0) {
            const bool keep = want && std::abs(qt.price - px) < cfg_.requote_ticks;
            if (keep) return;  // keep our place in the queue
            gw.cancel(qt.id);
            qt = Quote{};
        }
        if (!want) return;
        const OrderId id = gw.send(side, px, cfg_.quote_qty);
        if (id != 0) qt = Quote{id, px, cfg_.quote_qty};
    }

    // Realised variance of the mid over 1-second windows, EWMA-smoothed.
    void update_volatility(double mid, Timestamp now) {
        if (last_mid_ > 0.0) {
            const double d = mid - last_mid_;
            sq_sum_ += d * d;
        }
        last_mid_ = mid;
        if (window_start_ == 0) window_start_ = now;
        const double elapsed = static_cast<double>(now - window_start_) * 1e-9;
        if (elapsed >= 1.0) {
            sigma2_ = (1.0 - cfg_.vol_alpha) * sigma2_ + cfg_.vol_alpha * (sq_sum_ / elapsed);
            sq_sum_ = 0.0;
            window_start_ = now;
        }
    }

    MMConfig cfg_;
    Quote bid_, ask_;
    Qty position_ = 0;
    double sigma2_;
    double fair_ = 0.0;
    double last_mid_ = 0.0;
    double sq_sum_ = 0.0;
    Timestamp window_start_ = 0;
    bool halted_ = false;
};

}  // namespace hft
