// Micro-benchmarks. Every optimised component is measured against the
// "obvious" implementation, because a latency number with no baseline says
// nothing.
//
//   bench [--feed data/feed.bin] [--core-a 2] [--core-b 4] [--json results/bench.json]
//
//   1. Order book:  HFT book vs std::map book, replaying real order flow.
//      Throughput, plus per-operation latency percentiles (add/cancel/market).
//   2. Queues:      lock-free SPSC vs mutex+deque, thread-to-thread throughput.
//   3. Core-to-core: SPSC ping-pong round trip (one-way latency = RTT/2).
//   4. Feed parser: binary decode throughput (msgs/s and GB/s).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>

#include "hft/cli.hpp"
#include "hft/clock.hpp"
#include "hft/latency_stats.hpp"
#include "hft/map_order_book.hpp"
#include "hft/market_generator.hpp"
#include "hft/order_book.hpp"
#include "hft/platform.hpp"
#include "hft/protocol.hpp"
#include "hft/spsc_queue.hpp"

namespace {

using namespace hft;
using Clock = std::chrono::steady_clock;

volatile std::uint64_t g_sink = 0;  // defeats dead-code elimination

// Machine-readable results for --json (consumed by analysis/export_web.py).
struct JsonReport {
    std::vector<std::string> items;
    void num(const std::string& key, double v) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.9g", v);
        items.push_back("\"" + key + "\": " + buf);
    }
    void lat(const std::string& key, const LatencySummary& s) {
        char buf[320];
        std::snprintf(buf, sizeof buf,
                      "{\"count\": %zu, \"mean\": %.5g, \"p50\": %.5g, \"p90\": %.5g, \"p99\": %.5g, "
                      "\"p999\": %.5g, \"p9999\": %.5g, \"max\": %.5g}",
                      s.count, s.mean, s.p50, s.p90, s.p99, s.p999, s.p9999, s.max);
        items.push_back("\"" + key + "\": " + buf);
    }
    void write(const std::string& path) const {
        std::FILE* f = std::fopen(path.c_str(), "w");
        if (f == nullptr) return;
        std::fputs("{\n", f);
        for (std::size_t i = 0; i < items.size(); ++i)
            std::fprintf(f, "  %s%s\n", items[i].c_str(), i + 1 < items.size() ? "," : "");
        std::fputs("}\n", f);
        std::fclose(f);
    }
};
JsonReport g_json;

template <typename Book>
inline void apply(Book& b, const proto::MdEvent& e) {
    switch (e.type) {
        case proto::MsgType::AddOrder: b.add_limit(e.id, e.side, e.price, e.qty); break;
        case proto::MsgType::Cancel: b.cancel(e.id); break;
        case proto::MsgType::MarketOrder: b.add_market(e.id, e.side, e.qty); break;
        case proto::MsgType::Reference: break;  // not a book event
    }
}

/// Book-only events (the bench measures the order book, not the strategy).
std::vector<proto::MdEvent> book_events(const std::vector<proto::MdEvent>& all) {
    std::vector<proto::MdEvent> out;
    out.reserve(all.size());
    for (const auto& e : all)
        if (e.type != proto::MsgType::Reference) out.push_back(e);
    return out;
}

template <typename Fn>
double seconds(Fn&& fn) {
    const auto t0 = Clock::now();
    fn();
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

template <typename MakeBook>
double best_replay_seconds(const std::vector<proto::MdEvent>& ev, MakeBook make, int reps = 3) {
    double best = 1e30;
    for (int r = 0; r < reps; ++r) {
        auto book = make();
        best = std::min(best, seconds([&] {
                            for (const auto& e : ev) apply(*book, e);
                        }));
        g_sink = g_sink + static_cast<std::uint64_t>(book->traded_volume());
    }
    return best;
}

template <typename Book>
void per_op_latency(const std::vector<proto::MdEvent>& ev, Book& book, const char* label,
                    const std::string& key) {
    const auto& tsc = TscClock::instance();
    LatencyRecorder add(ev.size()), cxl(ev.size()), mkt(ev.size());
    for (const auto& e : ev) {
        const std::uint64_t c0 = cycles();
        apply(book, e);
        const std::uint64_t c1 = cycles();
        const double ns = tsc.to_ns(c1 - c0);
        switch (e.type) {
            case proto::MsgType::AddOrder: add.add(ns); break;
            case proto::MsgType::Cancel: cxl.add(ns); break;
            case proto::MsgType::MarketOrder: mkt.add(ns); break;
            case proto::MsgType::Reference: break;
        }
    }
    add.print(std::string(label) + " add_limit");
    cxl.print(std::string(label) + " cancel");
    mkt.print(std::string(label) + " market (match)");
    g_json.lat(key + "_add", add.summarize());
    g_json.lat(key + "_cancel", cxl.summarize());
    g_json.lat(key + "_market", mkt.summarize());
}

double timer_overhead_ns() {
    const auto& tsc = TscClock::instance();
    LatencyRecorder r(100'000);
    for (int i = 0; i < 100'000; ++i) {
        const auto c0 = cycles();
        const auto c1 = cycles();
        r.add(tsc.to_ns(c1 - c0));
    }
    return r.summarize().p50;
}

void bench_order_book(const std::vector<proto::MdEvent>& ev) {
    std::printf("\n[1] Order book: replay of %zu L3 events (add / cancel / market)\n", ev.size());
    const BookConfig cfg{0, (1 << 15) - 1, 1 << 18};

    const double fast = best_replay_seconds(ev, [&] { return std::make_unique<OrderBook<>>(cfg); });
    const double slow = best_replay_seconds(ev, [] { return std::make_unique<MapOrderBook>(); });
    const double n = static_cast<double>(ev.size());
    std::printf("  %-34s %8.2f M ops/s   %6.1f ns/op\n", "HFT book (ladder+bitmap+pool)",
                n / fast / 1e6, fast / n * 1e9);
    std::printf("  %-34s %8.2f M ops/s   %6.1f ns/op\n", "std::map + std::list baseline",
                n / slow / 1e6, slow / n * 1e9);
    std::printf("  => speed-up: %.1fx\n", slow / fast);
    g_json.num("book_events", n);
    g_json.num("book_hft_ns_per_op", fast / n * 1e9);
    g_json.num("book_map_ns_per_op", slow / n * 1e9);

    const double overhead = timer_overhead_ns();
    g_json.num("timer_overhead_ns", overhead);
    std::printf("\n  Per-operation latency (rdtsc; timer overhead ~%.0f ns included)\n", overhead);
    LatencyRecorder::print_header();
    {
        auto book = std::make_unique<OrderBook<>>(cfg);
        per_op_latency(ev, *book, "HFT", "hft");
    }
    {
        auto book = std::make_unique<MapOrderBook>();
        per_op_latency(ev, *book, "map", "map");
    }
}

// --------------------------------------------------------------- queues

void bench_queues(int core_a, int core_b) {
    std::printf("\n[2] Inter-thread queue throughput (producer core %d -> consumer core %d)\n",
                core_a, core_b);
    {
        constexpr std::uint64_t N = 50'000'000;
        auto q = std::make_unique<SpscQueue<std::uint64_t, 1 << 14>>();
        std::uint64_t errors = 0;
        const auto t0 = Clock::now();
        std::thread consumer([&] {
            pin_current_thread(core_b);
            std::uint64_t expect = 0, v = 0;
            while (expect < N) {
                if (q->try_pop(v)) {
                    errors += (v != expect);
                    ++expect;
                } else {
                    cpu_relax();
                }
            }
        });
        std::thread producer([&] {
            pin_current_thread(core_a);
            for (std::uint64_t i = 0; i < N; ++i)
                while (!q->try_push(i)) cpu_relax();
        });
        producer.join();
        consumer.join();
        const double s = std::chrono::duration<double>(Clock::now() - t0).count();
        std::printf("  %-34s %8.1f M msgs/s   (%llu ordering errors)\n", "lock-free SPSC ring",
                    static_cast<double>(N) / s / 1e6, static_cast<unsigned long long>(errors));
        g_json.num("spsc_msgs_per_s", static_cast<double>(N) / s);
    }
    {
        constexpr std::uint64_t N = 5'000'000;
        std::mutex m;
        std::deque<std::uint64_t> dq;
        const auto t0 = Clock::now();
        std::thread consumer([&] {
            pin_current_thread(core_b);
            std::uint64_t got = 0;
            while (got < N) {
                std::lock_guard<std::mutex> lk(m);
                while (!dq.empty()) {
                    dq.pop_front();
                    ++got;
                }
            }
        });
        std::thread producer([&] {
            pin_current_thread(core_a);
            for (std::uint64_t i = 0; i < N; ++i) {
                std::lock_guard<std::mutex> lk(m);
                dq.push_back(i);
            }
        });
        producer.join();
        consumer.join();
        const double s = std::chrono::duration<double>(Clock::now() - t0).count();
        std::printf("  %-34s %8.1f M msgs/s\n", "std::mutex + std::deque",
                    static_cast<double>(N) / s / 1e6);
        g_json.num("mutex_msgs_per_s", static_cast<double>(N) / s);
    }
}

void bench_ping_pong(int core_a, int core_b) {
    std::printf("\n[3] Core-to-core latency: SPSC ping-pong, one-way = RTT/2\n");
    constexpr int kIters = 1'000'000;
    constexpr int kWarmup = 10'000;
    auto ping = std::make_unique<SpscQueue<std::uint64_t, 64>>();
    auto pong = std::make_unique<SpscQueue<std::uint64_t, 64>>();
    const auto& tsc = TscClock::instance();
    LatencyRecorder rec(kIters);

    std::thread echo([&] {
        pin_current_thread(core_b);
        std::uint64_t v = 0;
        for (int i = 0; i < kIters + kWarmup; ++i) {
            while (!ping->try_pop(v)) cpu_relax();
            while (!pong->try_push(v)) cpu_relax();
        }
    });
    std::thread driver([&] {
        pin_current_thread(core_a);
        std::uint64_t v = 0;
        for (int i = 0; i < kIters + kWarmup; ++i) {
            const auto c0 = cycles();
            while (!ping->try_push(static_cast<std::uint64_t>(i))) cpu_relax();
            while (!pong->try_pop(v)) cpu_relax();
            const auto c1 = cycles();
            if (i >= kWarmup) rec.add(tsc.to_ns(c1 - c0) / 2.0);
        }
    });
    driver.join();
    echo.join();
    LatencyRecorder::print_header();
    rec.print("one-way core->core");
    g_json.lat("core_to_core", rec.summarize());
}

void bench_parser(const std::vector<proto::MdEvent>& ev) {
    std::printf("\n[4] Feed parser (big-endian ITCH-style decode + gap detection)\n");
    proto::Encoder enc;
    for (const auto& e : ev) enc.encode(e);
    const auto& buf = enc.bytes();
    double best = 1e30;
    std::uint64_t msgs = 0;
    for (int r = 0; r < 5; ++r) {
        proto::Parser p;
        std::uint64_t acc = 0;
        proto::ParseStats st;
        const double s = seconds([&] {
            st = p.parse(buf.data(), buf.size(), [&](const proto::MdEvent& e) { acc += e.id ^ e.qty; });
        });
        g_sink = g_sink + acc;
        msgs = st.messages;
        best = std::min(best, s);
    }
    std::printf("  %-34s %8.1f M msgs/s   %5.2f GB/s   %5.1f ns/msg\n", "decode + sequence check",
                static_cast<double>(msgs) / best / 1e6,
                static_cast<double>(buf.size()) / best / 1e9, best / static_cast<double>(msgs) * 1e9);
    g_json.num("parser_msgs_per_s", static_cast<double>(msgs) / best);
    g_json.num("parser_gb_per_s", static_cast<double>(buf.size()) / best / 1e9);
    g_json.num("parser_ns_per_msg", best / static_cast<double>(msgs) * 1e9);
}

}  // namespace

int main(int argc, char** argv) {
    const Args args(argc, argv);
    const std::string feed = args.str("feed", "data/feed.bin");
    const int core_a = static_cast<int>(args.integer("core-a", 2));
    const int core_b = static_cast<int>(args.integer("core-b", 4));

    std::printf("hft-engine benchmarks | TSC %.2f GHz | %u hardware threads\n",
                TscClock::instance().ghz(), std::thread::hardware_concurrency());
    g_json.num("tsc_ghz", TscClock::instance().ghz());
    g_json.num("hw_threads", std::thread::hardware_concurrency());

    std::vector<proto::MdEvent> events;
    if (std::filesystem::exists(feed)) {
        events = proto::load_events(feed);
        std::printf("order flow: %s\n", feed.c_str());
    } else {
        GeneratorConfig g;
        g.num_events = 1'000'000;
        events = MarketGenerator(g).generate();
        std::printf("order flow: generated in memory (run gen_data to use a file)\n");
    }

    bench_order_book(book_events(events));
    bench_queues(core_a, core_b);
    bench_ping_pong(core_a, core_b);
    bench_parser(events);
    std::printf("\n(sink %llu)\n", static_cast<unsigned long long>(g_sink % 10));
    if (args.has("json")) {
        g_json.write(args.str("json", "results/bench.json"));
        std::printf("wrote %s\n", args.str("json", "results/bench.json").c_str());
    }
    return 0;
}
