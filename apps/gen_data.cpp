// Generates a synthetic L3 market-data feed and writes it in the binary
// ITCH-style wire format.
//
//   gen_data [--events 1000000] [--seed 42] [--out data/feed.bin]
#include <chrono>
#include <cstdio>
#include <filesystem>

#include "hft/cli.hpp"
#include "hft/market_generator.hpp"
#include "hft/protocol.hpp"

int main(int argc, char** argv) {
    using namespace hft;
    const Args args(argc, argv);

    GeneratorConfig cfg;
    cfg.num_events = static_cast<std::size_t>(args.integer("events", 1'000'000));
    cfg.seed = static_cast<std::uint64_t>(args.integer("seed", 42));
    cfg.informed_frac = args.num("informed", cfg.informed_frac);
    cfg.value_vol = args.num("vol", cfg.value_vol);
    cfg.value_lean = args.num("lean", cfg.value_lean);
    cfg.hft_joiners = args.num("joiners", cfg.hft_joiners);
    cfg.hft_latency_us = args.num("hft-latency-us", cfg.hft_latency_us);
    cfg.market_rate = args.num("market-rate", cfg.market_rate);
    cfg.limit_rate = args.num("limit-rate", cfg.limit_rate);
    cfg.cancel_rate = args.num("cancel-rate", cfg.cancel_rate);
    cfg.placement_p = args.num("placement-p", cfg.placement_p);
    cfg.jump_rate = args.num("jump-rate", cfg.jump_rate);
    cfg.jump_ticks = args.num("jump-ticks", cfg.jump_ticks);
    cfg.sniper_latency_us = args.num("sniper-latency-us", cfg.sniper_latency_us);
    cfg.snipe_ticks = args.num("snipe-ticks", cfg.snipe_ticks);
    const std::string out = args.str("out", "data/feed.bin");

    const auto t0 = std::chrono::steady_clock::now();
    MarketGenerator gen(cfg);
    const auto events = gen.generate();

    proto::Encoder enc;
    std::size_t adds = 0, cancels = 0, markets = 0;
    for (const auto& e : events) {
        enc.encode(e);
        adds += e.type == proto::MsgType::AddOrder;
        cancels += e.type == proto::MsgType::Cancel;
        markets += e.type == proto::MsgType::MarketOrder;
    }
    const auto parent = std::filesystem::path(out).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent);
    enc.write_file(out);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    const double span = static_cast<double>(events.back().ts - events.front().ts) * 1e-9;
    std::printf("Generated %zu events (%zu add / %zu cancel / %zu market) in %.2fs\n",
                events.size(), adds, cancels, markets, secs);
    std::printf("Simulated session: %.1f s of trading, %.0f msgs/s\n", span,
                static_cast<double>(events.size()) / span);
    std::printf("Wrote %.1f MB to %s (seed %llu)\n",
                static_cast<double>(enc.bytes().size()) / 1e6, out.c_str(),
                static_cast<unsigned long long>(cfg.seed));
    return 0;
}
