#include <cmath>
#include <vector>

#include "hft/market_generator.hpp"
#include "hft/market_maker.hpp"
#include "hft/risk.hpp"
#include "hft/simulator.hpp"
#include "test_framework.hpp"

using namespace hft;

namespace {

struct MockGateway {
    struct Sent {
        Side side;
        Price price;
        Qty qty;
    };
    std::vector<Sent> sent;
    std::vector<OrderId> cancelled;
    OrderId next = 1;
    OrderId send(Side s, Price p, Qty q) {
        sent.push_back({s, p, q});
        return next++;
    }
    void cancel(OrderId id) { cancelled.push_back(id); }
};

MarketView view(Price bid, Price ask, Qty bq = 500, Qty aq = 500) {
    MarketView mv;
    mv.bid = bid;
    mv.ask = ask;
    mv.bid_qty = bq;
    mv.ask_qty = aq;
    mv.valid = true;
    return mv;
}

}  // namespace

TEST_CASE(risk_limits) {
    RiskLimits lim;
    lim.max_order_qty = 500;
    lim.max_position = 1000;
    lim.max_orders_per_sec = 3;
    RiskManager r(lim);
    CHECK(r.check_new(Side::Buy, 600, 1) == RiskCheck::OrderTooLarge);
    CHECK(r.check_new(Side::Buy, 500, 1) == RiskCheck::Ok);
    r.on_order_sent(Side::Buy, 500);
    CHECK(r.check_new(Side::Buy, 500, 1) == RiskCheck::Ok);
    r.on_order_sent(Side::Buy, 500);
    // Worst case: 1000 open on the bid already -> any more breaches the limit.
    CHECK(r.check_new(Side::Buy, 100, 1) == RiskCheck::PositionLimit);
    CHECK(r.check_new(Side::Sell, 100, 1) == RiskCheck::Ok);
    r.on_order_sent(Side::Sell, 100);
    // Token bucket (3/s) is now empty.
    CHECK(r.check_new(Side::Sell, 100, 2) == RiskCheck::RateLimit);
    CHECK(r.check_new(Side::Sell, 100, 1'000'000'000) == RiskCheck::Ok);  // refilled

    r.on_fill(Side::Buy, 500);
    CHECK_EQ(r.position(), 500);
    CHECK_EQ(r.open_qty(Side::Buy), 500);
    r.on_order_closed(Side::Buy, 500);
    CHECK_EQ(r.open_qty(Side::Buy), 0);

    r.on_pnl(100.0);
    r.on_pnl(-5'000.0);  // drawdown 5100 > 5000
    CHECK(r.killed());
    CHECK(r.check_new(Side::Buy, 1, 2'000'000'000) == RiskCheck::KillSwitch);
}

TEST_CASE(mm_quotes_are_post_only_and_bracket_fair_value) {
    MMConfig cfg;
    MarketMaker mm(cfg);
    MockGateway gw;
    mm.on_market(view(100, 101), 1, gw);
    REQUIRE(gw.sent.size() == 2);
    const Price bid = gw.sent[0].price, ask = gw.sent[1].price;
    CHECK(bid <= 100);  // never crosses the market
    CHECK(ask >= 101);
    CHECK(bid < ask);
    // Unchanged market -> keep queue position, send nothing.
    mm.on_market(view(100, 101), 2, gw);
    CHECK_EQ(gw.sent.size(), 2u);
    CHECK(gw.cancelled.empty());
}

TEST_CASE(mm_inventory_skews_quotes_down_when_long) {
    MMConfig cfg;
    cfg.imbalance_weight = 0;
    cfg.gamma = 0.2;
    MarketMaker flat(cfg), longmm(cfg);
    MockGateway g1, g2;
    flat.on_market(view(1000, 1010), 1, g1);
    longmm.on_fill(999, Side::Buy, 1000, 500);  // long 5 clips
    longmm.on_market(view(1000, 1010), 1, g2);
    REQUIRE(g1.sent.size() == 2);
    REQUIRE(g2.sent.size() == 2);
    CHECK(g2.sent[0].price < g1.sent[0].price);  // bids lower
    CHECK(g2.sent[1].price < g1.sent[1].price);  // asks lower: eager to sell
}

TEST_CASE(mm_imbalance_moves_fair_value) {
    MMConfig cfg;
    cfg.inventory_skew = false;
    MarketMaker mm(cfg);
    MockGateway g;
    mm.on_market(view(1000, 1010, 900, 100), 1, g);  // heavy bid => price likely up
    CHECK(mm.fair() > 1005.0);
}

TEST_CASE(mm_pulls_stale_quote_when_lead_instrument_moves) {
    MMConfig cfg;
    cfg.imbalance_weight = 0;
    MarketMaker mm(cfg);
    MockGateway g;
    MarketView mv = view(100, 101);
    mv.lead = 100.5;
    mv.has_lead = true;
    mm.on_market(mv, 1, g);
    REQUIRE(g.sent.size() == 2);
    CHECK_EQ(g.sent[1].price, 101);  // ask at the touch while lead == mid
    const OrderId ask_id = 2;
    mv.lead = 102.0;  // lead jumps: our ask at 101 is now stale
    mm.on_market(mv, 2, g);
    REQUIRE(g.cancelled.size() >= 1);
    CHECK_EQ(g.cancelled[0], ask_id);
    CHECK(g.sent.back().price > 101);  // re-quoted away from the snipers
}

TEST_CASE(mm_stops_bidding_at_max_position) {
    MMConfig cfg;
    cfg.max_position = 300;
    MarketMaker mm(cfg);
    mm.on_fill(1, Side::Buy, 100, 300);
    MockGateway g;
    mm.on_market(view(100, 101), 1, g);
    REQUIRE(g.sent.size() == 1);
    CHECK(g.sent[0].side == Side::Sell);
}

TEST_CASE(simulator_accounting_is_consistent_and_deterministic) {
    GeneratorConfig gc;
    gc.num_events = 60'000;
    gc.seed = 11;
    const auto events = MarketGenerator(gc).generate();

    auto run = [&] {
        Simulator sim(SimConfig{}, MMConfig{}, RiskLimits{});
        sim.run(events);
        return std::make_pair(sim.summary(), sim.fills());
    };
    const auto [s1, fills] = run();
    const auto [s2, fills2] = run();

    CHECK(s1.fills > 0);
    CHECK_EQ(s1.pnl, s2.pnl);  // bit-for-bit deterministic
    CHECK_EQ(fills.size(), fills2.size());

    Qty pos = 0, vol = 0;
    for (const auto& f : fills) {
        pos += f.side == Side::Buy ? f.qty : -f.qty;
        vol += f.qty;
        CHECK(f.maker);  // post-only => we never take liquidity
        CHECK_EQ(f.position_after, pos);
    }
    CHECK_EQ(pos, s1.final_position);
    CHECK_EQ(vol, s1.volume);
    // Hard guarantee from the risk manager, even with cancels in flight.
    CHECK(s1.max_abs_position <= RiskLimits{}.max_position);
    CHECK(std::abs(s1.fees_net - 0.002 * static_cast<double>(vol)) < 1e-6);
}

TEST_CASE(simulator_faster_strategy_wins_more_cancel_races) {
    GeneratorConfig gc;
    gc.num_events = 150'000;
    gc.seed = 5;
    const auto events = MarketGenerator(gc).generate();
    auto race_win_rate = [&](Timestamp one_way_ns) {
        SimConfig sc;
        sc.md_latency_ns = sc.order_latency_ns = one_way_ns;
        Simulator sim(sc, MMConfig{}, RiskLimits{});
        sim.run(events);
        const auto s = sim.summary();
        CHECK_EQ(s.races_won + s.races_lost, sim.races().size());
        for (const auto& r : sim.races()) CHECK(r.sniper_delay_ns > 0 && r.sniper_delay_ns <= 50'000);
        const auto n = s.races_won + s.races_lost;
        REQUIRE(n > 20);
        return static_cast<double>(s.races_won) / static_cast<double>(n);
    };
    const double fast = race_win_rate(250);     // 0.5 us round trip: beats nearly every sniper
    const double slow = race_win_rate(25'000);  // 50 us round trip: beats almost none
    CHECK(fast > 0.8);
    CHECK(slow < 0.2);
}

TEST_CASE(generator_produces_consistent_flow) {
    GeneratorConfig gc;
    gc.num_events = 50'000;
    const auto ev = MarketGenerator(gc).generate();
    CHECK_EQ(ev.size(), gc.num_events);
    // Replaying the generated flow must never be rejected or cross the book.
    OrderBook<> book(BookConfig{0, (1 << 15) - 1, 1 << 17});
    std::size_t rejects = 0, failed_cancels = 0;
    Timestamp last = 0;
    for (const auto& e : ev) {
        CHECK(e.ts >= last);
        last = e.ts;
        switch (e.type) {
            case proto::MsgType::AddOrder:
                rejects += !book.add_limit(e.id, e.side, e.price, e.qty).ok();
                break;
            case proto::MsgType::Cancel: failed_cancels += !book.cancel(e.id); break;
            case proto::MsgType::MarketOrder: book.add_market(e.id, e.side, e.qty); break;
            case proto::MsgType::Reference: CHECK(e.price > 0); break;
        }
    }
    CHECK_EQ(rejects, 0u);
    CHECK_EQ(failed_cancels, 0u);
    CHECK(book.has_bid() && book.has_ask());
    CHECK(book.validate());
}
