// Replays a feed through the exchange simulator with the market maker.
//
//   backtest [--feed data/feed.bin] [--out results]
//            [--gamma 0.05] [--k 4] [--horizon 1] [--imbalance 1] [--lead 1]
//            [--skew 1] [--min-half 0.25] [--requote 1] [--qty 100] [--max-pos 1000]
//            [--md-latency-us 2] [--order-latency-us 2] [--quiet]
//
//            [--replay-out results/replay.json --replay-start 300 --replay-secs 30
//             --replay-ms 25 --replay-levels 12]
//
// Writes <out>/timeseries.csv, <out>/fills.csv and <out>/summary.json (and the
// replay window for the web demo when --replay-out is given).
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "hft/cli.hpp"
#include "hft/protocol.hpp"
#include "hft/simulator.hpp"

namespace {

void write_json(const std::string& path, const hft::SimSummary& s, const hft::MMConfig& mm,
                const hft::SimConfig& sim) {
    std::ofstream o(path);
    o << "{\n"
      << "  \"pnl\": " << s.pnl << ",\n"
      << "  \"gross_pnl\": " << s.gross_pnl << ",\n"
      << "  \"fees_net\": " << s.fees_net << ",\n"
      << "  \"volume\": " << s.volume << ",\n"
      << "  \"fills\": " << s.fills << ",\n"
      << "  \"pnl_per_share\": " << s.pnl_per_share << ",\n"
      << "  \"max_drawdown\": " << s.max_drawdown << ",\n"
      << "  \"pnl_tstat\": " << s.pnl_tstat << ",\n"
      << "  \"max_abs_position\": " << s.max_abs_position << ",\n"
      << "  \"final_position\": " << s.final_position << ",\n"
      << "  \"orders_sent\": " << s.orders_sent << ",\n"
      << "  \"cancels_sent\": " << s.cancels_sent << ",\n"
      << "  \"post_only_rejects\": " << s.post_only_rejects << ",\n"
      << "  \"risk_rejects\": " << s.risk_rejects << ",\n"
      << "  \"fill_ratio\": " << s.fill_ratio << ",\n"
      << "  \"races_won\": " << s.races_won << ",\n"
      << "  \"races_lost\": " << s.races_lost << ",\n"
      << "  \"kill_switch\": " << (s.kill_switch ? "true" : "false") << ",\n"
      << "  \"sim_seconds\": " << s.sim_seconds << ",\n"
      << "  \"md_latency_ns\": " << sim.md_latency_ns << ",\n"
      << "  \"order_latency_ns\": " << sim.order_latency_ns << ",\n"
      << "  \"gamma\": " << mm.gamma << ",\n"
      << "  \"imbalance_weight\": " << mm.imbalance_weight << ",\n"
      << "  \"lead_weight\": " << mm.lead_weight << ",\n"
      << "  \"inventory_skew\": " << (mm.inventory_skew ? "true" : "false") << ",\n"
      << "  \"markouts\": {";
    for (std::size_t i = 0; i < s.markouts.size(); ++i) {
        o << (i ? ", " : "") << "\"" << s.markouts[i].first << "\": " << s.markouts[i].second;
    }
    o << "}\n}\n";
}

}  // namespace

int main(int argc, char** argv) {
    using namespace hft;
    const Args args(argc, argv);
    const std::string feed = args.str("feed", "data/feed.bin");
    const std::string out = args.str("out", "results");
    const bool quiet = args.has("quiet");

    MMConfig mm;
    mm.gamma = args.num("gamma", mm.gamma);
    mm.k = args.num("k", mm.k);
    mm.horizon_sec = args.num("horizon", mm.horizon_sec);
    mm.imbalance_weight = args.num("imbalance", mm.imbalance_weight);
    mm.lead_weight = args.num("lead", mm.lead_weight);
    mm.inventory_skew = args.integer("skew", 1) != 0;
    mm.min_half_spread = args.num("min-half", mm.min_half_spread);
    mm.requote_ticks = args.integer("requote", mm.requote_ticks);
    mm.quote_qty = args.integer("qty", mm.quote_qty);
    mm.max_position = args.integer("max-pos", mm.max_position);

    SimConfig sim;
    sim.md_latency_ns = static_cast<Timestamp>(args.num("md-latency-us", 2.0) * 1'000);
    sim.order_latency_ns = static_cast<Timestamp>(args.num("order-latency-us", 2.0) * 1'000);

    RiskLimits risk;
    risk.max_position = mm.max_position + 2 * mm.quote_qty;

    const auto t0 = std::chrono::steady_clock::now();
    proto::ParseStats ps;
    std::vector<proto::MdEvent> events;
    try {
        events = proto::load_events(feed, &ps);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "error: %s (run gen_data first)\n", e.what());
        return 1;
    }
    const auto t1 = std::chrono::steady_clock::now();

    ReplayConfig replay;
    const std::string replay_out = args.str("replay-out", "");
    replay.enabled = !replay_out.empty();
    replay.start_sec = args.num("replay-start", replay.start_sec);
    replay.duration_sec = args.num("replay-secs", replay.duration_sec);
    replay.frame_ms = args.num("replay-ms", replay.frame_ms);
    replay.levels = static_cast<int>(args.integer("replay-levels", replay.levels));

    Simulator simulator(sim, mm, risk);
    simulator.enable_replay(replay);
    simulator.run(events);
    const auto t2 = std::chrono::steady_clock::now();

    std::filesystem::create_directories(out);
    simulator.write_samples(out + "/timeseries.csv");
    simulator.write_fills(out + "/fills.csv");
    const SimSummary s = simulator.summary();
    write_json(out + "/summary.json", s, mm, sim);
    if (replay.enabled) simulator.write_replay(replay_out);

    if (quiet) return 0;
    const double parse_s = std::chrono::duration<double>(t1 - t0).count();
    const double run_s = std::chrono::duration<double>(t2 - t1).count();
    std::printf("\n=== Backtest: Avellaneda-Stoikov market maker ===\n");
    std::printf("feed            %s: %llu msgs, %llu gaps, parsed+loaded in %.3fs\n", feed.c_str(),
                static_cast<unsigned long long>(ps.messages), static_cast<unsigned long long>(ps.gaps),
                parse_s);
    std::printf("simulation      %.1fs of market time in %.3fs wall (%.2fM events/s)\n",
                s.sim_seconds, run_s, static_cast<double>(s.events) / run_s / 1e6);
    std::printf("latency         md %.1fus + order %.1fus\n", sim.md_latency_ns / 1e3,
                sim.order_latency_ns / 1e3);
    std::printf("params          gamma=%.3f k=%.2f horizon=%.1fs imbalance=%.2f lead=%.2f skew=%s\n",
                mm.gamma, mm.k, mm.horizon_sec, mm.imbalance_weight, mm.lead_weight,
                mm.inventory_skew ? "on" : "off");
    std::printf("\n-- PnL --\n");
    std::printf("net PnL         $%10.2f   (spread capture $%.2f + rebates/fees $%.2f)\n", s.pnl,
                s.gross_pnl, s.fees_net);
    std::printf("PnL / share     $%10.5f\n", s.pnl_per_share);
    std::printf("max drawdown    $%10.2f\n", s.max_drawdown);
    std::printf("PnL t-stat      %10.2f   (1-second PnL increments; > 2 = edge unlikely to be noise)\n",
                s.pnl_tstat);
    std::printf("\n-- Execution --\n");
    std::printf("orders sent     %10llu   cancels %llu, post-only rejects %llu, risk rejects %llu\n",
                static_cast<unsigned long long>(s.orders_sent),
                static_cast<unsigned long long>(s.cancels_sent),
                static_cast<unsigned long long>(s.post_only_rejects),
                static_cast<unsigned long long>(s.risk_rejects));
    std::printf("fills           %10llu   volume %lld shares, fill ratio %.1f%%\n",
                static_cast<unsigned long long>(s.fills), static_cast<long long>(s.volume),
                100.0 * s.fill_ratio);
    const auto races = s.races_won + s.races_lost;
    std::printf("cancel races    %10llu   won %llu (%.0f%%) - our cancel beat the sniper\n",
                static_cast<unsigned long long>(races), static_cast<unsigned long long>(s.races_won),
                races ? 100.0 * static_cast<double>(s.races_won) / static_cast<double>(races) : 0.0);
    std::printf("inventory       max |pos| %lld, final %lld%s\n",
                static_cast<long long>(s.max_abs_position), static_cast<long long>(s.final_position),
                s.kill_switch ? "   ** KILL SWITCH TRIPPED **" : "");
    std::printf("\n-- Markouts (ticks/share, + = favourable) --\n  ");
    for (const auto& [h, m] : s.markouts) std::printf("t+%-5gs %+.3f   ", h, m);
    std::printf("\n\nwrote %s/{timeseries.csv, fills.csv, summary.json}\n", out.c_str());
    return 0;
}
