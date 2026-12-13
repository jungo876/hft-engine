// Latency sample recorder with tail percentiles.
//
// In HFT the mean is almost meaningless; what matters is the tail (p99,
// p99.9, max), because the opportunities you lose are exactly the ones where
// the market moved fast and your system hiccupped. Samples are stored in a
// pre-reserved buffer so recording never allocates.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <numeric>
#include <string>
#include <vector>

namespace hft {

struct LatencySummary {
    std::size_t count = 0;
    double mean = 0, min = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, p9999 = 0, max = 0;
};

class LatencyRecorder {
public:
    explicit LatencyRecorder(std::size_t reserve = 1'000'000) { samples_.reserve(reserve); }

    void add(double ns) {
        if (samples_.size() < samples_.capacity()) [[likely]] samples_.push_back(ns);
    }

    void clear() { samples_.clear(); }
    [[nodiscard]] std::size_t size() const { return samples_.size(); }
    [[nodiscard]] const std::vector<double>& samples() const { return samples_; }

    [[nodiscard]] LatencySummary summarize() const {
        LatencySummary s;
        if (samples_.empty()) return s;
        std::vector<double> v = samples_;
        std::sort(v.begin(), v.end());
        auto pct = [&](double p) {
            const auto idx = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1));
            return v[idx];
        };
        s.count = v.size();
        s.mean = std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
        s.min = v.front();
        s.p50 = pct(0.50);
        s.p90 = pct(0.90);
        s.p99 = pct(0.99);
        s.p999 = pct(0.999);
        s.p9999 = pct(0.9999);
        s.max = v.back();
        return s;
    }

    static void print_header() {
        std::printf("  %-28s %10s %8s %8s %8s %8s %9s %10s %10s\n", "operation (ns)", "count",
                    "mean", "p50", "p90", "p99", "p99.9", "p99.99", "max");
    }

    void print(const std::string& name) const {
        const auto s = summarize();
        std::printf("  %-28s %10zu %8.1f %8.1f %8.1f %8.1f %9.1f %10.1f %10.1f\n", name.c_str(),
                    s.count, s.mean, s.p50, s.p90, s.p99, s.p999, s.p9999, s.max);
    }

    /// Writes raw samples (one per line) for offline plotting.
    void write_csv(const std::string& path, std::size_t max_rows = 200'000) const {
        std::ofstream out(path);
        out << "latency_ns\n";
        const std::size_t stride = std::max<std::size_t>(1, samples_.size() / max_rows);
        for (std::size_t i = 0; i < samples_.size(); i += stride) out << samples_[i] << '\n';
    }

private:
    std::vector<double> samples_;
};

}  // namespace hft
