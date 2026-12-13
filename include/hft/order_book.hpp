// Limit order book + price-time-priority matching engine (L3 / order-by-order).
//
// Data-structure choices (each one is a deliberate latency decision):
//
//   Price ladder   A dense array of PriceLevel indexed by (price - min_price).
//                  Locating a level is one subtraction, not an O(log n) tree
//                  walk like std::map. Real books cluster within a few hundred
//                  ticks of the touch, so the memory cost is small.
//
//   Level bitmap   One bit per price level per side. When the best level
//                  empties, the next best is found with countl_zero /
//                  countr_zero over 64 levels per instruction instead of
//                  scanning PriceLevel structs one by one.
//
//   FIFO queues    Orders at a level form an intrusive doubly-linked list
//                  (prev/next live inside Order). Append, cancel-from-middle
//                  and pop-front are all O(1) with zero allocation.
//
//   Order storage  Orders come from a pre-faulted ObjectPool; id -> Order* is
//                  an open-addressing FlatIdMap. No malloc on the hot path.
//
//   Events         The Listener is a template parameter, so trade / close
//                  callbacks are resolved at compile time and inlined: no
//                  virtual dispatch, no std::function.
//
// Listeners must NOT call back into the book from inside a callback.
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "hft/flat_id_map.hpp"
#include "hft/object_pool.hpp"
#include "hft/types.hpp"

namespace hft {

struct Order {
    OrderId id = 0;
    Price price = 0;
    Qty qty = 0;  // remaining open quantity
    Timestamp ts = 0;
    Order* prev = nullptr;
    Order* next = nullptr;
    OwnerId owner = 0;
    Side side = Side::Buy;
};
static_assert(sizeof(Order) <= kCacheLine, "an order should fit in one cache line");

struct PriceLevel {
    Order* head = nullptr;
    Order* tail = nullptr;
    Qty total_qty = 0;
    std::uint32_t count = 0;
};
static_assert(sizeof(PriceLevel) == 32, "two price levels per cache line");

struct Trade {
    OrderId maker_id;
    OrderId taker_id;
    OwnerId maker_owner;
    OwnerId taker_owner;
    Price price;
    Qty qty;
    Qty maker_remaining;  // maker's open qty after this fill
    Side taker_side;
    Timestamp ts;
};

struct NullListener {
    void on_trade(const Trade&) noexcept {}
    void on_close(OrderId, OwnerId, CloseReason) noexcept {}
};

struct ExecResult {
    Qty filled = 0;   // quantity executed immediately
    Qty resting = 0;  // quantity left resting on the book
    Reject reject = Reject::None;
    [[nodiscard]] bool ok() const noexcept { return reject == Reject::None; }
};

struct BookConfig {
    Price min_price = 0;
    Price max_price = (1 << 15) - 1;
    std::size_t max_orders = 1 << 20;
};

struct TopOfBook {
    Price bid = 0, ask = 0;
    Qty bid_qty = 0, ask_qty = 0;
    bool has_bid = false, has_ask = false;
    [[nodiscard]] bool two_sided() const noexcept { return has_bid && has_ask; }
    [[nodiscard]] double mid() const noexcept { return 0.5 * static_cast<double>(bid + ask); }
    [[nodiscard]] Price spread() const noexcept { return ask - bid; }
};

template <typename Listener = NullListener>
class OrderBook {
public:
    explicit OrderBook(const BookConfig& cfg = {}, Listener listener = {})
        : cfg_(cfg),
          num_levels_(static_cast<std::size_t>(cfg.max_price - cfg.min_price + 1)),
          bids_(num_levels_),
          asks_(num_levels_),
          bid_bits_((num_levels_ + 63) / 64, 0),
          ask_bits_((num_levels_ + 63) / 64, 0),
          pool_(cfg.max_orders),
          index_(cfg.max_orders),
          listener_(std::move(listener)),
          best_bid_(no_bid()),
          best_ask_(no_ask()) {}

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;

    // ------------------------------------------------------------------ orders

    ExecResult add_limit(OrderId id, Side side, Price price, Qty qty,
                         TimeInForce tif = TimeInForce::GTC, OwnerId owner = 0,
                         Timestamp ts = 0) {
        if (id == 0) [[unlikely]] return reject(id, owner, Reject::InvalidId);
        if (qty <= 0) [[unlikely]] return reject(id, owner, Reject::InvalidQty);
        if (price < cfg_.min_price || price > cfg_.max_price) [[unlikely]]
            return reject(id, owner, Reject::PriceOutOfRange);
        if (index_.find(id) != nullptr) [[unlikely]] return reject(id, owner, Reject::DuplicateId);
        if (tif == TimeInForce::PostOnly && crosses(side, price))
            return reject(id, owner, Reject::WouldCross);

        ExecResult r;
        const Qty remaining = match(id, side, price, qty, owner, ts);
        r.filled = qty - remaining;
        if (remaining == 0) {
            listener_.on_close(id, owner, CloseReason::Filled);
            return r;
        }
        if (tif == TimeInForce::IOC) {
            listener_.on_close(id, owner, CloseReason::Expired);
            return r;
        }

        Order* o = pool_.acquire();
        if (o == nullptr) [[unlikely]] {
            listener_.on_close(id, owner, CloseReason::Rejected);
            r.reject = Reject::PoolExhausted;
            return r;
        }
        o->id = id;
        o->price = price;
        o->qty = remaining;
        o->ts = ts;
        o->owner = owner;
        o->side = side;

        PriceLevel& lvl = level(side, price);
        append(lvl, o);
        if (lvl.count == 1) {
            set_bit(side, price);
            if (side == Side::Buy) {
                if (price > best_bid_) best_bid_ = price;
            } else {
                if (price < best_ask_) best_ask_ = price;
            }
        }
        index_.insert(id, o);
        r.resting = remaining;
        return r;
    }

    /// Market order = IOC at the worst possible price. Never rests.
    ExecResult add_market(OrderId id, Side side, Qty qty, OwnerId owner = 0, Timestamp ts = 0) {
        const Price limit = side == Side::Buy ? cfg_.max_price : cfg_.min_price;
        return add_limit(id, side, limit, qty, TimeInForce::IOC, owner, ts);
    }

    bool cancel(OrderId id) {
        Order** slot = index_.find(id);
        if (slot == nullptr) return false;
        Order* o = *slot;
        const OwnerId owner = o->owner;
        remove_resting(o);
        listener_.on_close(id, owner, CloseReason::Cancelled);
        return true;
    }

    /// Reduce open quantity in place. Keeps queue priority (exchanges allow
    /// size-down without losing your place; size-up requires cancel/replace).
    bool reduce(OrderId id, Qty new_qty) {
        Order** slot = index_.find(id);
        if (slot == nullptr) return false;
        Order* o = *slot;
        if (new_qty <= 0) return cancel(id);
        if (new_qty >= o->qty) return false;
        level(o->side, o->price).total_qty -= (o->qty - new_qty);
        o->qty = new_qty;
        return true;
    }

    // ----------------------------------------------------------------- queries

    [[nodiscard]] bool has_bid() const noexcept { return best_bid_ >= cfg_.min_price; }
    [[nodiscard]] bool has_ask() const noexcept { return best_ask_ <= cfg_.max_price; }
    [[nodiscard]] Price best_bid() const noexcept { return best_bid_; }
    [[nodiscard]] Price best_ask() const noexcept { return best_ask_; }

    [[nodiscard]] TopOfBook top() const noexcept {
        TopOfBook t;
        t.has_bid = has_bid();
        t.has_ask = has_ask();
        if (t.has_bid) {
            t.bid = best_bid_;
            t.bid_qty = level(Side::Buy, best_bid_).total_qty;
        }
        if (t.has_ask) {
            t.ask = best_ask_;
            t.ask_qty = level(Side::Sell, best_ask_).total_qty;
        }
        return t;
    }

    [[nodiscard]] Qty depth(Side side, Price price) const noexcept {
        if (price < cfg_.min_price || price > cfg_.max_price) return 0;
        return level(side, price).total_qty;
    }

    [[nodiscard]] std::uint32_t orders_at(Side side, Price price) const noexcept {
        if (price < cfg_.min_price || price > cfg_.max_price) return 0;
        return level(side, price).count;
    }

    /// Visits up to `max_levels` non-empty levels from the touch outward:
    /// fn(Price, Qty total, uint32_t order_count).
    template <typename Fn>
    void for_each_level(Side side, std::size_t max_levels, Fn&& fn) const {
        Price p = side == Side::Buy ? best_bid_ : best_ask_;
        for (std::size_t n = 0; n < max_levels; ++n) {
            if (side == Side::Buy ? p < cfg_.min_price : p > cfg_.max_price) return;
            const PriceLevel& lvl = level(side, p);
            fn(p, lvl.total_qty, lvl.count);
            p = side == Side::Buy ? next_bid_below(p) : next_ask_above(p);
        }
    }

    [[nodiscard]] const Order* find(OrderId id) const noexcept {
        Order* const* slot = index_.find(id);
        return slot ? *slot : nullptr;
    }

    /// Quantity queued ahead of `id` at its price level (queue position).
    [[nodiscard]] Qty queue_ahead(OrderId id) const noexcept {
        const Order* o = find(id);
        if (o == nullptr) return -1;
        Qty ahead = 0;
        for (const Order* p = o->prev; p != nullptr; p = p->prev) ahead += p->qty;
        return ahead;
    }

    [[nodiscard]] std::size_t order_count() const noexcept { return index_.size(); }
    [[nodiscard]] Qty traded_volume() const noexcept { return traded_volume_; }
    [[nodiscard]] std::uint64_t trade_count() const noexcept { return trade_count_; }
    [[nodiscard]] const BookConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] Listener& listener() noexcept { return listener_; }

    /// Full structural invariant check — O(levels + orders). Tests only.
    [[nodiscard]] bool validate() const {
        std::size_t orders = 0;
        Price true_best_bid = no_bid(), true_best_ask = no_ask();
        for (int s = 0; s < 2; ++s) {
            const Side side = s == 0 ? Side::Buy : Side::Sell;
            const auto& ladder = side == Side::Buy ? bids_ : asks_;
            for (std::size_t i = 0; i < num_levels_; ++i) {
                const PriceLevel& lvl = ladder[i];
                const Price px = cfg_.min_price + static_cast<Price>(i);
                Qty total = 0;
                std::uint32_t count = 0;
                const Order* prev = nullptr;
                for (const Order* o = lvl.head; o != nullptr; o = o->next) {
                    if (o->prev != prev || o->price != px || o->side != side || o->qty <= 0)
                        return false;
                    if (find(o->id) != o) return false;
                    total += o->qty;
                    ++count;
                    prev = o;
                }
                if (lvl.tail != prev || lvl.total_qty != total || lvl.count != count) return false;
                if (test_bit(side, px) != (count > 0)) return false;
                if (count > 0) {
                    if (side == Side::Buy) true_best_bid = std::max(true_best_bid, px);
                    else true_best_ask = std::min(true_best_ask, px);
                }
                orders += count;
            }
        }
        if (true_best_bid != best_bid_ || true_best_ask != best_ask_) return false;
        if (has_bid() && has_ask() && best_bid_ >= best_ask_) return false;  // crossed book
        return orders == index_.size() && orders == pool_.in_use();
    }

private:
    [[nodiscard]] Price no_bid() const noexcept { return cfg_.min_price - 1; }
    [[nodiscard]] Price no_ask() const noexcept { return cfg_.max_price + 1; }

    [[nodiscard]] std::size_t idx(Price p) const noexcept {
        return static_cast<std::size_t>(p - cfg_.min_price);
    }
    [[nodiscard]] PriceLevel& level(Side s, Price p) noexcept {
        return s == Side::Buy ? bids_[idx(p)] : asks_[idx(p)];
    }
    [[nodiscard]] const PriceLevel& level(Side s, Price p) const noexcept {
        return s == Side::Buy ? bids_[idx(p)] : asks_[idx(p)];
    }

    [[nodiscard]] bool crosses(Side side, Price price) const noexcept {
        return side == Side::Buy ? (has_ask() && price >= best_ask_)
                                 : (has_bid() && price <= best_bid_);
    }

    ExecResult reject(OrderId id, OwnerId owner, Reject why) {
        listener_.on_close(id, owner, CloseReason::Rejected);
        ExecResult r;
        r.reject = why;
        return r;
    }

    // Walk the opposite side from the touch while the limit price allows.
    Qty match(OrderId taker_id, Side side, Price limit, Qty qty, OwnerId owner, Timestamp ts) {
        if (side == Side::Buy) {
            while (qty > 0 && best_ask_ <= limit) {  // no_ask() > any limit
                PriceLevel& lvl = asks_[idx(best_ask_)];
                qty = consume(lvl, best_ask_, taker_id, side, qty, owner, ts);
                if (lvl.count == 0) {
                    clear_bit(Side::Sell, best_ask_);
                    best_ask_ = next_ask_above(best_ask_);
                }
            }
        } else {
            while (qty > 0 && best_bid_ >= limit) {  // no_bid() < any limit
                PriceLevel& lvl = bids_[idx(best_bid_)];
                qty = consume(lvl, best_bid_, taker_id, side, qty, owner, ts);
                if (lvl.count == 0) {
                    clear_bit(Side::Buy, best_bid_);
                    best_bid_ = next_bid_below(best_bid_);
                }
            }
        }
        return qty;
    }

    // Fill against one level in FIFO order (this *is* time priority).
    Qty consume(PriceLevel& lvl, Price px, OrderId taker_id, Side taker_side, Qty qty,
                OwnerId taker_owner, Timestamp ts) {
        Order* o = lvl.head;
        while (o != nullptr && qty > 0) {
            const Qty fill = std::min(o->qty, qty);
            o->qty -= fill;
            lvl.total_qty -= fill;
            qty -= fill;
            traded_volume_ += fill;
            ++trade_count_;
            listener_.on_trade(Trade{o->id, taker_id, o->owner, taker_owner, px, fill, o->qty,
                                     taker_side, ts});
            Order* next = o->next;
            if (o->qty == 0) {  // o is always the head here
                lvl.head = next;
                if (next != nullptr) next->prev = nullptr;
                else lvl.tail = nullptr;
                --lvl.count;
                const OrderId maker_id = o->id;
                const OwnerId maker_owner = o->owner;
                index_.erase(maker_id);
                pool_.release(o);
                listener_.on_close(maker_id, maker_owner, CloseReason::Filled);
            }
            o = next;
        }
        return qty;
    }

    static void append(PriceLevel& lvl, Order* o) noexcept {
        o->prev = lvl.tail;
        o->next = nullptr;
        if (lvl.tail != nullptr) lvl.tail->next = o;
        else lvl.head = o;
        lvl.tail = o;
        lvl.total_qty += o->qty;
        ++lvl.count;
    }

    static void unlink(PriceLevel& lvl, Order* o) noexcept {
        if (o->prev != nullptr) o->prev->next = o->next;
        else lvl.head = o->next;
        if (o->next != nullptr) o->next->prev = o->prev;
        else lvl.tail = o->prev;
        lvl.total_qty -= o->qty;
        --lvl.count;
    }

    void remove_resting(Order* o) {
        PriceLevel& lvl = level(o->side, o->price);
        unlink(lvl, o);
        if (lvl.count == 0) {
            clear_bit(o->side, o->price);
            if (o->side == Side::Buy && o->price == best_bid_) best_bid_ = next_bid_below(o->price);
            if (o->side == Side::Sell && o->price == best_ask_) best_ask_ = next_ask_above(o->price);
        }
        index_.erase(o->id);
        pool_.release(o);
    }

    // ---------------------------------------------------------------- bitmaps

    [[nodiscard]] std::vector<std::uint64_t>& bits(Side s) noexcept {
        return s == Side::Buy ? bid_bits_ : ask_bits_;
    }
    [[nodiscard]] const std::vector<std::uint64_t>& bits(Side s) const noexcept {
        return s == Side::Buy ? bid_bits_ : ask_bits_;
    }
    void set_bit(Side s, Price p) noexcept {
        const auto i = idx(p);
        bits(s)[i >> 6] |= (1ull << (i & 63));
    }
    void clear_bit(Side s, Price p) noexcept {
        const auto i = idx(p);
        bits(s)[i >> 6] &= ~(1ull << (i & 63));
    }
    [[nodiscard]] bool test_bit(Side s, Price p) const noexcept {
        const auto i = idx(p);
        return (bits(s)[i >> 6] >> (i & 63)) & 1ull;
    }

    // Highest non-empty bid level strictly below p.
    [[nodiscard]] Price next_bid_below(Price p) const noexcept {
        if (p <= cfg_.min_price) return no_bid();
        const std::size_t i = idx(p - 1);
        std::size_t w = i >> 6;
        const unsigned b = static_cast<unsigned>(i & 63);
        std::uint64_t word = bid_bits_[w] & (b == 63 ? ~0ull : ((1ull << (b + 1)) - 1));
        for (;;) {
            if (word != 0) {
                const std::size_t hit = (w << 6) + (63 - static_cast<std::size_t>(std::countl_zero(word)));
                return cfg_.min_price + static_cast<Price>(hit);
            }
            if (w == 0) return no_bid();
            word = bid_bits_[--w];
        }
    }

    // Lowest non-empty ask level strictly above p.
    [[nodiscard]] Price next_ask_above(Price p) const noexcept {
        if (p >= cfg_.max_price) return no_ask();
        const std::size_t i = idx(p + 1);
        std::size_t w = i >> 6;
        std::uint64_t word = ask_bits_[w] & (~0ull << (i & 63));
        for (;;) {
            if (word != 0) {
                const std::size_t hit = (w << 6) + static_cast<std::size_t>(std::countr_zero(word));
                return hit < num_levels_ ? cfg_.min_price + static_cast<Price>(hit) : no_ask();
            }
            if (++w == ask_bits_.size()) return no_ask();
            word = ask_bits_[w];
        }
    }

    BookConfig cfg_;
    std::size_t num_levels_;
    std::vector<PriceLevel> bids_;
    std::vector<PriceLevel> asks_;
    std::vector<std::uint64_t> bid_bits_;
    std::vector<std::uint64_t> ask_bits_;
    ObjectPool<Order> pool_;
    FlatIdMap<Order*> index_;
    Listener listener_;
    Price best_bid_;
    Price best_ask_;
    Qty traded_volume_ = 0;
    std::uint64_t trade_count_ = 0;
};

}  // namespace hft
