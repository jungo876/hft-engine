// Two-thread trading pipeline with internal tick-to-trade measurement.
//
//   [feed thread, core A]                      [engine thread, core B]
//   raw bytes -> decode -> stamp rx  --SPSC-->  update book -> strategy -> order decision
//                  ^ t_rx (rdtsc)                                           ^ t_decide
//
// tick-to-trade = t_decide - t_rx: decode + core-to-core hop + book update +
// fair value + quote decision. This is the number HFT firms obsess over (on
// real hardware it is measured wire-to-wire with NIC timestamps; here it is the
// software portion). The feed is paced at a fixed message rate so we measure
// latency, not queue backlog.
//
//   live_pipeline [--feed data/feed.bin] [--rate 1000000] [--core-feed 2]
//                 [--core-engine 4] [--out results]
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <thread>

#include "hft/cli.hpp"
#include "hft/clock.hpp"
#include "hft/latency_stats.hpp"
#include "hft/market_maker.hpp"
#include "hft/order_book.hpp"
#include "hft/platform.hpp"
#include "hft/protocol.hpp"
#include "hft/spsc_queue.hpp"

namespace {

using namespace hft;

struct Tick {
    proto::MdEvent ev;
    std::uint64_t t_rx;  // rdtsc when the feed handler picked up the message
};

/// Stand-in for the order-entry session: counts the orders the strategy
/// decided to send. (In production: encode an OUCH/FIX message and write it
/// to a kernel-bypass socket.)
struct CountingGateway {
    std::uint64_t sends = 0, cancels = 0;
    OrderId next = 1;
    OrderId send(Side, Price, Qty) {
        ++sends;
        return next++;
    }
    void cancel(OrderId) { ++cancels; }
};

}  // namespace

int main(int argc, char** argv) {
    const Args args(argc, argv);
    const std::string feed = args.str("feed", "data/feed.bin");
    const std::string out = args.str("out", "results");
    const double rate = args.num("rate", 1'000'000.0);
    const int core_feed = static_cast<int>(args.integer("core-feed", 2));
    const int core_engine = static_cast<int>(args.integer("core-engine", 4));

    std::vector<std::uint8_t> bytes;
    try {
        bytes = proto::read_file(feed);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s (run gen_data first)\n", e.what());
        return 1;
    }

    const auto& tsc = TscClock::instance();
    auto queue = std::make_unique<SpscQueue<Tick, 1 << 16>>();
    std::atomic<bool> engine_ready{false};

    constexpr std::size_t kWarmup = 20'000;
    LatencyRecorder tick_to_trade(bytes.size() / proto::kCancelSize);
    LatencyRecorder processing(bytes.size() / proto::kCancelSize);
    CountingGateway gw;
    std::uint64_t processed = 0;
    proto::ParseStats feed_stats;
    bool feed_pinned = false, engine_pinned = false, boosted = false;

    std::thread engine([&] {
        engine_pinned = pin_current_thread(core_engine);
        boosted = boost_current_thread();
        auto book = std::make_unique<OrderBook<>>(BookConfig{0, (1 << 15) - 1, 1 << 18});
        MarketMaker mm;
        double lead = 0.0;
        bool has_lead = false;
        engine_ready.store(true, std::memory_order_release);
        Tick t{};
        for (;;) {
            if (!queue->try_pop(t)) {
                cpu_relax();
                continue;
            }
            if (t.ev.seq == 0) break;  // end-of-stream sentinel
            const std::uint64_t t_start = cycles();
            const auto& e = t.ev;
            switch (e.type) {
                case proto::MsgType::AddOrder: book->add_limit(e.id, e.side, e.price, e.qty); break;
                case proto::MsgType::Cancel: book->cancel(e.id); break;
                case proto::MsgType::MarketOrder: book->add_market(e.id, e.side, e.qty); break;
                case proto::MsgType::Reference:
                    lead = static_cast<double>(e.price) / proto::kRefScale;
                    has_lead = true;
                    break;
            }
            const TopOfBook top = book->top();
            MarketView mv;
            mv.bid = top.bid;
            mv.ask = top.ask;
            mv.bid_qty = top.bid_qty;
            mv.ask_qty = top.ask_qty;
            mv.lead = lead;
            mv.has_lead = has_lead;
            mv.valid = top.two_sided();
            mm.on_market(mv, e.ts, gw);
            const std::uint64_t t_done = cycles();
            if (++processed > kWarmup) {
                tick_to_trade.add(tsc.to_ns(t_done - t.t_rx));
                processing.add(tsc.to_ns(t_done - t_start));
            }
        }
    });

    std::thread feeder([&] {
        feed_pinned = pin_current_thread(core_feed);
        boost_current_thread();
        while (!engine_ready.load(std::memory_order_acquire)) cpu_relax();
        const double cycles_per_msg = rate > 0 ? tsc.ghz() * 1e9 / rate : 0.0;
        double next_send = static_cast<double>(cycles());
        std::uint64_t expected_seq = 1;
        std::size_t off = 0;
        while (off < bytes.size()) {
            if (cycles_per_msg > 0) {
                while (static_cast<double>(cycles()) < next_send) cpu_relax();
                next_send += cycles_per_msg;
            }
            Tick t;
            t.t_rx = cycles();
            const std::size_t len = proto::Parser::decode_one(bytes.data() + off, bytes.size() - off, t.ev);
            if (len == 0) {
                ++feed_stats.malformed;
                break;
            }
            if (t.ev.seq != expected_seq) ++feed_stats.gaps;
            expected_seq = t.ev.seq + 1;
            off += len;
            ++feed_stats.messages;
            while (!queue->try_push(t)) cpu_relax();
        }
        Tick end{};
        end.ev.seq = 0;
        while (!queue->try_push(end)) cpu_relax();
    });

    const auto t0 = std::chrono::steady_clock::now();
    feeder.join();
    engine.join();
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::printf("\n=== Live pipeline: feed thread -> SPSC -> book + strategy thread ===\n");
    std::printf("threads pinned  feed->core %d (%s), engine->core %d (%s), RT priority %s\n",
                core_feed, feed_pinned ? "ok" : "FAILED", core_engine,
                engine_pinned ? "ok" : "FAILED", boosted ? "ok" : "unavailable");
    std::printf("messages        %llu at target %.2fM msgs/s, %llu gaps, %.2fs wall\n",
                static_cast<unsigned long long>(feed_stats.messages), rate / 1e6,
                static_cast<unsigned long long>(feed_stats.gaps), wall);
    std::printf("decisions       %llu new orders, %llu cancels\n\n",
                static_cast<unsigned long long>(gw.sends), static_cast<unsigned long long>(gw.cancels));
    LatencyRecorder::print_header();
    tick_to_trade.print("tick-to-trade (internal)");
    processing.print("book + strategy only");

    std::filesystem::create_directories(out);
    tick_to_trade.write_csv(out + "/latency_tick_to_trade.csv");
    processing.write_csv(out + "/latency_processing.csv");

    // Exact percentiles from every sample (the CSVs are decimated for plotting).
    auto json_lat = [](const LatencySummary& s) {
        char buf[320];
        std::snprintf(buf, sizeof buf,
                      "{\"count\": %zu, \"mean\": %.5g, \"p50\": %.5g, \"p90\": %.5g, \"p99\": %.5g, "
                      "\"p999\": %.5g, \"p9999\": %.5g, \"max\": %.5g}",
                      s.count, s.mean, s.p50, s.p90, s.p99, s.p999, s.p9999, s.max);
        return std::string(buf);
    };
    if (std::FILE* f = std::fopen((out + "/live_pipeline.json").c_str(), "w")) {
        std::fprintf(f, "{\n  \"rate_msgs_per_s\": %.0f,\n  \"messages\": %llu,\n  \"pinned\": %s,\n"
                        "  \"rt_priority\": %s,\n  \"tick_to_trade\": %s,\n  \"processing\": %s\n}\n",
                     rate, static_cast<unsigned long long>(feed_stats.messages),
                     feed_pinned && engine_pinned ? "true" : "false", boosted ? "true" : "false",
                     json_lat(tick_to_trade.summarize()).c_str(), json_lat(processing.summarize()).c_str());
        std::fclose(f);
    }
    std::printf("\nwrote %s/{latency_tick_to_trade.csv, latency_processing.csv, live_pipeline.json}\n",
                out.c_str());
    return 0;
}
