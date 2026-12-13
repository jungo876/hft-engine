// Tiny `--key value` / `--key=value` argument parser for the apps.
#pragma once

#include <cstdlib>
#include <map>
#include <string>

namespace hft {

class Args {
public:
    Args(int argc, char** argv) {
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--", 0) != 0) continue;
            a = a.substr(2);
            const auto eq = a.find('=');
            if (eq != std::string::npos) {
                kv_[a.substr(0, eq)] = a.substr(eq + 1);
            } else if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0) {
                kv_[a] = argv[++i];
            } else {
                kv_[a] = "1";
            }
        }
    }

    [[nodiscard]] bool has(const std::string& k) const { return kv_.count(k) != 0; }

    [[nodiscard]] std::string str(const std::string& k, const std::string& def) const {
        auto it = kv_.find(k);
        return it == kv_.end() ? def : it->second;
    }
    [[nodiscard]] double num(const std::string& k, double def) const {
        auto it = kv_.find(k);
        return it == kv_.end() ? def : std::strtod(it->second.c_str(), nullptr);
    }
    [[nodiscard]] long long integer(const std::string& k, long long def) const {
        auto it = kv_.find(k);
        return it == kv_.end() ? def : std::strtoll(it->second.c_str(), nullptr, 10);
    }

private:
    std::map<std::string, std::string> kv_;
};

}  // namespace hft
