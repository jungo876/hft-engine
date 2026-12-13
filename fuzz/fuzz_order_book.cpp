// Differential libFuzzer target: the optimised OrderBook against MapOrderBook, a
// deliberately simple std::map implementation used as the specification.
//
// Each 4 input bytes are one operation (limit order with a time-in-force, market order,
// or cancel of a resting order). After every operation both books must agree on the
// fill, the top of book, the depth at the top, the order count and the traded volume,
// and the fast book's internal invariants (OrderBook::validate) must hold. The fuzzer
// steers toward inputs that reach new code paths, which a fixed random seed won't.
#include <cstdint>
#include <vector>

#include "hft/map_order_book.hpp"
#include "hft/order_book.hpp"

using namespace hft;

namespace {
inline void check(bool ok) {
    if (!ok) __builtin_trap();
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    // Narrow price band so orders cross and queues build; room for every order libFuzzer
    // can create (max_len / 4 operations).
    OrderBook<> fast(BookConfig{0, 255, 1 << 11});  // 4096-byte inputs create at most 1024 orders
    MapOrderBook ref;
    std::vector<OrderId> resting;
    OrderId next = 1;

    for (std::size_t off = 0; off + 4 <= size; off += 4) {
        const std::uint8_t op = data[off], a = data[off + 1], b = data[off + 2], c = data[off + 3];
        const Side side = (op & 1) ? Side::Buy : Side::Sell;
        const Qty qty = 1 + (b % 64);
        switch ((op >> 1) % 4) {
            case 0:
            case 1: {  // limit order
                const TimeInForce tif = c % 8 < 6 ? TimeInForce::GTC
                                        : c % 8 == 6 ? TimeInForce::IOC
                                                     : TimeInForce::PostOnly;
                const OrderId id = next++;
                const auto r = fast.add_limit(id, side, static_cast<Price>(a), qty, tif);
                const Qty ref_filled = ref.add_limit(id, side, static_cast<Price>(a), qty, tif);
                check((r.ok() ? r.filled : -1) == ref_filled);
                if (r.resting > 0) resting.push_back(id);
                break;
            }
            case 2: {  // market order
                const OrderId id = next++;
                check(fast.add_market(id, side, qty * 4).filled == ref.add_market(id, side, qty * 4));
                break;
            }
            default: {  // cancel: a resting order (maybe already filled), or an unknown id
                OrderId id = next + a;  // never issued
                if (!resting.empty() && (c & 1)) {
                    const std::size_t k = a % resting.size();
                    id = resting[k];
                    resting[k] = resting.back();
                    resting.pop_back();
                }
                check(fast.cancel(id) == ref.cancel(id));
                break;
            }
        }

        check(fast.has_bid() == ref.has_bid() && fast.has_ask() == ref.has_ask());
        if (fast.has_bid()) {
            check(fast.best_bid() == ref.best_bid());
            check(fast.depth(Side::Buy, fast.best_bid()) == ref.depth(Side::Buy, ref.best_bid()));
        }
        if (fast.has_ask()) {
            check(fast.best_ask() == ref.best_ask());
            check(fast.depth(Side::Sell, fast.best_ask()) == ref.depth(Side::Sell, ref.best_ask()));
        }
        check(fast.order_count() == ref.order_count());
        check(fast.traded_volume() == ref.traded_volume());
    }
    check(fast.validate());
    return 0;
}
