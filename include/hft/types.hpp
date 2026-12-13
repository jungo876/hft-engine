// Core vocabulary types shared by every component.
//
// Design rule: prices are integer ticks, never floating point, on the hot path.
// Floating point is only used in the strategy layer (signals, fair value) and
// accounting, where it is converted back to ticks before touching the book.
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace hft {

using Price     = std::int64_t;   // price in integer ticks
using Qty       = std::int64_t;   // shares / contracts
using OrderId   = std::uint64_t;  // 0 is reserved as "invalid"
using OwnerId   = std::uint32_t;  // 0 = background market, >0 = our strategies
using Timestamp = std::int64_t;   // nanoseconds

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

[[nodiscard]] constexpr Side opposite(Side s) noexcept {
    return s == Side::Buy ? Side::Sell : Side::Buy;
}

[[nodiscard]] constexpr const char* to_string(Side s) noexcept {
    return s == Side::Buy ? "BUY" : "SELL";
}

enum class TimeInForce : std::uint8_t {
    GTC,       // rest the remainder on the book
    IOC,       // immediate-or-cancel: never rests
    PostOnly,  // reject instead of taking liquidity (market makers live on this)
};

enum class Reject : std::uint8_t {
    None,
    InvalidId,
    DuplicateId,
    InvalidQty,
    PriceOutOfRange,
    WouldCross,      // post-only order that would have taken liquidity
    PoolExhausted,
    UnknownOrder,
};

[[nodiscard]] constexpr const char* to_string(Reject r) noexcept {
    switch (r) {
        case Reject::None: return "None";
        case Reject::InvalidId: return "InvalidId";
        case Reject::DuplicateId: return "DuplicateId";
        case Reject::InvalidQty: return "InvalidQty";
        case Reject::PriceOutOfRange: return "PriceOutOfRange";
        case Reject::WouldCross: return "WouldCross";
        case Reject::PoolExhausted: return "PoolExhausted";
        case Reject::UnknownOrder: return "UnknownOrder";
    }
    return "?";
}

enum class CloseReason : std::uint8_t { Filled, Cancelled, Expired, Rejected };

inline constexpr std::size_t kCacheLine = 64;  // x86-64 / most ARM server cores

}  // namespace hft
