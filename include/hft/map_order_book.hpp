// The "textbook" order book: std::map<price, std::list<order>> + unordered_map.
//
// This is what most people write first. It is used for two things:
//   1. a performance baseline in bench (how much do the HFT choices buy?)
//   2. a reference oracle in tests: random operation streams are applied to
//      both books and every observable must agree (differential testing).
#pragma once

#include <algorithm>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <unordered_map>

#include "hft/types.hpp"

namespace hft {

class MapOrderBook {
public:
    /// Returns filled quantity, or -1 if rejected.
    Qty add_limit(OrderId id, Side side, Price price, Qty qty,
                  TimeInForce tif = TimeInForce::GTC) {
        if (id == 0 || qty <= 0 || index_.count(id) != 0) return -1;
        if (tif == TimeInForce::PostOnly) {
            const bool crosses = side == Side::Buy ? (!asks_.empty() && price >= asks_.begin()->first)
                                                   : (!bids_.empty() && price <= bids_.begin()->first);
            if (crosses) return -1;
        }
        Qty remaining = side == Side::Buy ? match(asks_, qty, [&](Price p) { return p <= price; })
                                          : match(bids_, qty, [&](Price p) { return p >= price; });
        const Qty filled = qty - remaining;
        if (remaining > 0 && tif != TimeInForce::IOC) {
            auto& queue = side == Side::Buy ? bids_[price] : asks_[price];
            queue.push_back(Entry{id, remaining});
            index_.emplace(id, Loc{side, price, std::prev(queue.end())});
        }
        return filled;
    }

    Qty add_market(OrderId id, Side side, Qty qty) {
        return add_limit(id, side,
                         side == Side::Buy ? std::numeric_limits<Price>::max()
                                           : std::numeric_limits<Price>::min(),
                         qty, TimeInForce::IOC);
    }

    bool cancel(OrderId id) {
        auto it = index_.find(id);
        if (it == index_.end()) return false;
        const Loc loc = it->second;
        index_.erase(it);
        if (loc.side == Side::Buy) erase_from(bids_, loc);
        else erase_from(asks_, loc);
        return true;
    }

    [[nodiscard]] bool has_bid() const { return !bids_.empty(); }
    [[nodiscard]] bool has_ask() const { return !asks_.empty(); }
    [[nodiscard]] Price best_bid() const { return bids_.begin()->first; }
    [[nodiscard]] Price best_ask() const { return asks_.begin()->first; }

    [[nodiscard]] Qty depth(Side side, Price price) const {
        auto sum = [](const Queue& q) {
            Qty t = 0;
            for (const auto& e : q) t += e.qty;
            return t;
        };
        if (side == Side::Buy) {
            auto it = bids_.find(price);
            return it == bids_.end() ? 0 : sum(it->second);
        }
        auto it = asks_.find(price);
        return it == asks_.end() ? 0 : sum(it->second);
    }

    [[nodiscard]] std::size_t order_count() const { return index_.size(); }
    [[nodiscard]] Qty traded_volume() const { return traded_volume_; }

private:
    struct Entry {
        OrderId id;
        Qty qty;
    };
    using Queue = std::list<Entry>;
    struct Loc {
        Side side;
        Price price;
        Queue::iterator it;
    };

    template <typename Book, typename PriceOk>
    Qty match(Book& book, Qty qty, PriceOk price_ok) {
        while (qty > 0 && !book.empty()) {
            auto lvl = book.begin();
            if (!price_ok(lvl->first)) break;
            Queue& q = lvl->second;
            while (qty > 0 && !q.empty()) {
                Entry& e = q.front();
                const Qty fill = std::min(e.qty, qty);
                e.qty -= fill;
                qty -= fill;
                traded_volume_ += fill;
                if (e.qty == 0) {
                    index_.erase(e.id);
                    q.pop_front();
                }
            }
            if (q.empty()) book.erase(lvl);
        }
        return qty;
    }

    template <typename Book>
    static void erase_from(Book& book, const Loc& loc) {
        auto lvl = book.find(loc.price);
        lvl->second.erase(loc.it);
        if (lvl->second.empty()) book.erase(lvl);
    }

    std::map<Price, Queue, std::greater<Price>> bids_;  // best (highest) first
    std::map<Price, Queue> asks_;                        // best (lowest) first
    std::unordered_map<OrderId, Loc> index_;
    Qty traded_volume_ = 0;
};

}  // namespace hft
