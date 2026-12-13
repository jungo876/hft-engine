// Pre-trade risk checks — every order passes through here before it is sent.
//
// Mirrors the controls required of market-access brokers (e.g. SEC Rule
// 15c3-5) and that every HFT firm runs in its own gateway:
//   * max order size (fat-finger)
//   * worst-case position limit: position + all open orders on that side
//   * order-rate throttle (token bucket)
//   * kill switch on drawdown: stop quoting, cancel everything
// Cancels are never blocked: they only ever reduce risk.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

#include "hft/types.hpp"

namespace hft {

struct RiskLimits {
    Qty max_order_qty = 1'000;
    Qty max_position = 2'000;           // absolute shares, worst case incl. open orders
    double max_orders_per_sec = 500.0;  // token-bucket refill rate (and burst size)
    double max_drawdown = 5'000.0;      // $ from peak PnL -> kill switch
};

enum class RiskCheck : std::uint8_t { Ok, OrderTooLarge, PositionLimit, RateLimit, KillSwitch };

class RiskManager {
public:
    explicit RiskManager(const RiskLimits& limits = {})
        : limits_(limits), tokens_(limits.max_orders_per_sec) {}

    [[nodiscard]] RiskCheck check_new(Side side, Qty qty, Timestamp now) {
        RiskCheck r = evaluate(side, qty, now);
        ++counts_[static_cast<std::size_t>(r)];
        return r;
    }

    void on_order_sent(Side side, Qty qty) noexcept {
        open(side) += qty;
        tokens_ -= 1.0;
    }
    void on_fill(Side side, Qty qty) noexcept {
        open(side) -= qty;
        position_ += side == Side::Buy ? qty : -qty;
    }
    void on_order_closed(Side side, Qty unfilled) noexcept { open(side) -= unfilled; }

    void on_pnl(double pnl) noexcept {
        peak_pnl_ = std::max(peak_pnl_, pnl);
        if (peak_pnl_ - pnl > limits_.max_drawdown) killed_ = true;
    }

    [[nodiscard]] bool killed() const noexcept { return killed_; }
    [[nodiscard]] Qty position() const noexcept { return position_; }
    [[nodiscard]] Qty open_qty(Side s) const noexcept {
        return s == Side::Buy ? open_buy_ : open_sell_;
    }
    [[nodiscard]] std::uint64_t count(RiskCheck r) const noexcept {
        return counts_[static_cast<std::size_t>(r)];
    }
    [[nodiscard]] const RiskLimits& limits() const noexcept { return limits_; }

private:
    RiskCheck evaluate(Side side, Qty qty, Timestamp now) {
        if (killed_) return RiskCheck::KillSwitch;
        if (qty <= 0 || qty > limits_.max_order_qty) return RiskCheck::OrderTooLarge;
        const Qty worst = side == Side::Buy ? position_ + open_buy_ + qty
                                            : -position_ + open_sell_ + qty;
        if (worst > limits_.max_position) return RiskCheck::PositionLimit;
        refill(now);
        if (tokens_ < 1.0) return RiskCheck::RateLimit;
        return RiskCheck::Ok;
    }

    void refill(Timestamp now) noexcept {
        if (last_refill_ != 0) {
            const double secs = static_cast<double>(now - last_refill_) * 1e-9;
            tokens_ = std::min(limits_.max_orders_per_sec, tokens_ + secs * limits_.max_orders_per_sec);
        }
        last_refill_ = now;
    }

    Qty& open(Side s) noexcept { return s == Side::Buy ? open_buy_ : open_sell_; }

    RiskLimits limits_;
    Qty position_ = 0;
    Qty open_buy_ = 0;
    Qty open_sell_ = 0;
    double tokens_;
    Timestamp last_refill_ = 0;
    double peak_pnl_ = 0.0;
    bool killed_ = false;
    std::array<std::uint64_t, 5> counts_{};
};

}  // namespace hft
