#include <random>
#include <vector>

#include "hft/map_order_book.hpp"
#include "hft/order_book.hpp"
#include "test_framework.hpp"

using namespace hft;

namespace {

struct Recorder {
    std::vector<Trade>* trades;
    std::vector<std::pair<OrderId, CloseReason>>* closes;
    void on_trade(const Trade& t) { trades->push_back(t); }
    void on_close(OrderId id, OwnerId, CloseReason r) { closes->emplace_back(id, r); }
};

struct Fixture {
    std::vector<Trade> trades;
    std::vector<std::pair<OrderId, CloseReason>> closes;
    OrderBook<Recorder> book{BookConfig{0, 1023, 1024}, Recorder{&trades, &closes}};
};

}  // namespace

TEST_CASE(book_empty) {
    OrderBook<> b(BookConfig{0, 1023, 64});
    CHECK(!b.has_bid());
    CHECK(!b.has_ask());
    CHECK_EQ(b.order_count(), 0u);
    CHECK(b.validate());
}

TEST_CASE(book_add_sets_best_prices) {
    OrderBook<> b(BookConfig{0, 1023, 64});
    CHECK(b.add_limit(1, Side::Buy, 100, 10).ok());
    CHECK(b.add_limit(2, Side::Buy, 101, 5).ok());
    CHECK(b.add_limit(3, Side::Sell, 105, 7).ok());
    CHECK(b.add_limit(4, Side::Sell, 104, 3).ok());
    CHECK_EQ(b.best_bid(), 101);
    CHECK_EQ(b.best_ask(), 104);
    CHECK_EQ(b.depth(Side::Buy, 100), 10);
    const auto t = b.top();
    CHECK_EQ(t.bid_qty, 5);
    CHECK_EQ(t.ask_qty, 3);
    CHECK_EQ(t.spread(), 3);
    CHECK(b.validate());
}

TEST_CASE(book_price_time_priority) {
    Fixture f;
    f.book.add_limit(1, Side::Buy, 100, 10);
    f.book.add_limit(2, Side::Buy, 100, 20);
    f.book.add_limit(3, Side::Buy, 100, 30);
    f.book.add_limit(4, Side::Buy, 101, 5);  // better price: first in line overall
    CHECK_EQ(f.book.queue_ahead(3), 30);

    const auto r = f.book.add_market(10, Side::Sell, 25);
    CHECK_EQ(r.filled, 25);
    REQUIRE(f.trades.size() == 3);
    CHECK_EQ(f.trades[0].maker_id, 4u);  // price priority
    CHECK_EQ(f.trades[0].price, 101);
    CHECK_EQ(f.trades[1].maker_id, 1u);  // then time priority
    CHECK_EQ(f.trades[1].qty, 10);
    CHECK_EQ(f.trades[2].maker_id, 2u);
    CHECK_EQ(f.trades[2].qty, 10);
    CHECK_EQ(f.trades[2].maker_remaining, 10);
    CHECK_EQ(f.book.best_bid(), 100);
    CHECK_EQ(f.book.depth(Side::Buy, 100), 40);
    CHECK_EQ(f.book.queue_ahead(3), 10);
    CHECK(f.book.validate());
}

TEST_CASE(book_market_sweeps_levels) {
    Fixture f;
    f.book.add_limit(1, Side::Sell, 200, 10);
    f.book.add_limit(2, Side::Sell, 201, 10);
    f.book.add_limit(3, Side::Sell, 205, 10);
    const auto r = f.book.add_market(9, Side::Buy, 25);
    CHECK_EQ(r.filled, 25);
    CHECK_EQ(r.resting, 0);
    REQUIRE(f.trades.size() == 3);
    CHECK_EQ(f.trades[2].price, 205);
    CHECK_EQ(f.book.best_ask(), 205);
    CHECK_EQ(f.book.depth(Side::Sell, 205), 5);
    CHECK(f.book.validate());

    // Larger than the whole book: market orders never rest.
    const auto r2 = f.book.add_market(10, Side::Buy, 100);
    CHECK_EQ(r2.filled, 5);
    CHECK(!f.book.has_ask());
    CHECK(!f.book.has_bid());
    CHECK(f.book.validate());
}

TEST_CASE(book_crossing_limit_rests_remainder) {
    Fixture f;
    f.book.add_limit(1, Side::Sell, 100, 10);
    f.book.add_limit(2, Side::Sell, 102, 10);
    const auto r = f.book.add_limit(3, Side::Buy, 101, 25);  // takes 10 @100, rests 15 @101
    CHECK_EQ(r.filled, 10);
    CHECK_EQ(r.resting, 15);
    CHECK_EQ(f.book.best_bid(), 101);
    CHECK_EQ(f.book.best_ask(), 102);
    CHECK(f.book.validate());
}

TEST_CASE(book_ioc_and_post_only) {
    Fixture f;
    f.book.add_limit(1, Side::Sell, 100, 10);
    const auto ioc = f.book.add_limit(2, Side::Buy, 100, 15, TimeInForce::IOC);
    CHECK_EQ(ioc.filled, 10);
    CHECK_EQ(ioc.resting, 0);
    CHECK(!f.book.has_bid());  // IOC remainder discarded
    CHECK(f.closes.back() == std::make_pair(OrderId{2}, CloseReason::Expired));

    f.book.add_limit(3, Side::Sell, 105, 10);
    const auto po_bad = f.book.add_limit(4, Side::Buy, 105, 10, TimeInForce::PostOnly);
    CHECK(po_bad.reject == Reject::WouldCross);
    CHECK_EQ(f.book.depth(Side::Sell, 105), 10);  // nothing traded
    const auto po_ok = f.book.add_limit(5, Side::Buy, 104, 10, TimeInForce::PostOnly);
    CHECK(po_ok.ok());
    CHECK_EQ(po_ok.resting, 10);
    CHECK(f.book.validate());
}

TEST_CASE(book_cancel_middle_of_queue) {
    Fixture f;
    f.book.add_limit(1, Side::Buy, 100, 10);
    f.book.add_limit(2, Side::Buy, 100, 10);
    f.book.add_limit(3, Side::Buy, 100, 10);
    CHECK(f.book.cancel(2));
    CHECK(!f.book.cancel(2));  // already gone
    CHECK(f.closes.back() == std::make_pair(OrderId{2}, CloseReason::Cancelled));
    CHECK_EQ(f.book.queue_ahead(3), 10);
    f.book.add_market(9, Side::Sell, 20);
    REQUIRE(f.trades.size() == 2);
    CHECK_EQ(f.trades[0].maker_id, 1u);
    CHECK_EQ(f.trades[1].maker_id, 3u);
    CHECK(f.book.validate());
}

TEST_CASE(book_best_price_recovery_across_bitmap_words) {
    // Levels deliberately straddle 64-bit word boundaries of the bitmap.
    OrderBook<> b(BookConfig{0, 1023, 64});
    for (Price p : {5, 63, 64, 127, 128, 700}) b.add_limit(static_cast<OrderId>(p + 1), Side::Buy, p, 1);
    for (Price p : {701, 760, 767, 768, 1000, 1023}) b.add_limit(static_cast<OrderId>(p + 1), Side::Sell, p, 1);
    const Price bids[] = {700, 128, 127, 64, 63, 5};
    for (Price expect : bids) {
        CHECK_EQ(b.best_bid(), expect);
        b.cancel(static_cast<OrderId>(expect + 1));
        CHECK(b.validate());
    }
    CHECK(!b.has_bid());
    const Price asks[] = {701, 760, 767, 768, 1000, 1023};
    for (Price expect : asks) {
        CHECK_EQ(b.best_ask(), expect);
        b.add_market(9000 + static_cast<OrderId>(expect), Side::Buy, 1);
        CHECK(b.validate());
    }
    CHECK(!b.has_ask());
}

TEST_CASE(book_reduce_keeps_priority) {
    Fixture f;
    f.book.add_limit(1, Side::Sell, 100, 50);
    f.book.add_limit(2, Side::Sell, 100, 50);
    CHECK(f.book.reduce(1, 20));
    CHECK(!f.book.reduce(1, 30));  // size-up is not allowed in place
    CHECK_EQ(f.book.depth(Side::Sell, 100), 70);
    f.book.add_market(9, Side::Buy, 20);
    REQUIRE(f.trades.size() == 1);
    CHECK_EQ(f.trades[0].maker_id, 1u);  // still first in the queue
    CHECK(f.book.validate());
}

TEST_CASE(book_rejects) {
    Fixture f;
    CHECK(f.book.add_limit(0, Side::Buy, 100, 10).reject == Reject::InvalidId);
    CHECK(f.book.add_limit(1, Side::Buy, 100, 0).reject == Reject::InvalidQty);
    CHECK(f.book.add_limit(1, Side::Buy, 5000, 10).reject == Reject::PriceOutOfRange);
    CHECK(f.book.add_limit(1, Side::Buy, -1, 10).reject == Reject::PriceOutOfRange);
    CHECK(f.book.add_limit(1, Side::Buy, 100, 10).ok());
    CHECK(f.book.add_limit(1, Side::Sell, 200, 10).reject == Reject::DuplicateId);
    CHECK(f.closes.back() == std::make_pair(OrderId{1}, CloseReason::Rejected));
    CHECK(f.book.validate());
}

TEST_CASE(book_pool_exhaustion_is_graceful) {
    OrderBook<> b(BookConfig{0, 1023, 4});
    for (OrderId id = 1; id <= 4; ++id) CHECK(b.add_limit(id, Side::Buy, 100, 1).ok());
    CHECK(b.add_limit(5, Side::Buy, 100, 1).reject == Reject::PoolExhausted);
    b.cancel(1);
    CHECK(b.add_limit(5, Side::Buy, 100, 1).ok());  // slot recycled
    CHECK(b.validate());
}

// Differential test: random operation stream, fast book vs std::map oracle.
TEST_CASE(book_differential_vs_map_oracle) {
    std::mt19937_64 rng(1234);
    OrderBook<> fast(BookConfig{0, 2047, 1 << 15});
    MapOrderBook ref;
    std::vector<OrderId> ids;
    OrderId next = 1;
    std::uniform_int_distribution<int> op(0, 99), qty(1, 50), off(0, 12);
    Price center = 1000;

    for (int i = 0; i < 200'000; ++i) {
        const int o = op(rng);
        if (i % 5000 == 0) center = 1000 + static_cast<Price>(std::uniform_int_distribution<int>(-40, 40)(rng));
        if (o < 50) {
            const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
            const Price px = s == Side::Buy ? center - off(rng) + 3 : center + off(rng) - 3;  // some cross
            const TimeInForce tif = o < 44 ? TimeInForce::GTC : (o < 47 ? TimeInForce::IOC : TimeInForce::PostOnly);
            const Qty q = qty(rng);
            const OrderId id = next++;
            const auto r = fast.add_limit(id, s, px, q, tif);
            const Qty ref_filled = ref.add_limit(id, s, px, q, tif);
            CHECK_EQ(r.ok() ? r.filled : -1, ref_filled);
            if (r.resting > 0) ids.push_back(id);
        } else if (o < 85 && !ids.empty()) {
            const std::size_t k = std::uniform_int_distribution<std::size_t>(0, ids.size() - 1)(rng);
            const OrderId id = ids[k];
            ids[k] = ids.back();
            ids.pop_back();
            CHECK_EQ(fast.cancel(id), ref.cancel(id));
        } else {
            const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
            const Qty q = qty(rng) * 3;
            const OrderId id = next++;
            CHECK_EQ(fast.add_market(id, s, q).filled, ref.add_market(id, s, q));
        }

        REQUIRE(fast.has_bid() == ref.has_bid());
        REQUIRE(fast.has_ask() == ref.has_ask());
        if (fast.has_bid()) {
            REQUIRE(fast.best_bid() == ref.best_bid());
            REQUIRE(fast.depth(Side::Buy, fast.best_bid()) == ref.depth(Side::Buy, ref.best_bid()));
        }
        if (fast.has_ask()) {
            REQUIRE(fast.best_ask() == ref.best_ask());
            REQUIRE(fast.depth(Side::Sell, fast.best_ask()) == ref.depth(Side::Sell, ref.best_ask()));
        }
        REQUIRE(fast.order_count() == ref.order_count());
        REQUIRE(fast.traded_volume() == ref.traded_volume());
        if (i % 10'000 == 0) REQUIRE(fast.validate());
    }
    CHECK(fast.validate());
    CHECK(fast.traded_volume() > 0);
}
