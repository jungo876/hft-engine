// Open-addressing hash map: OrderId -> V.
//
// Why not std::unordered_map? It allocates a node per insert and chases a
// pointer per lookup. Here the table is one contiguous array sized up front:
//   * linear probing      -> lookups walk adjacent cache lines
//   * backward-shift erase -> no tombstones, so probe chains never degrade
// Capacity is fixed: insert() fails instead of rehashing on the hot path.
//
// Hash policy (measured, see README "Optimisation log"):
//   IdHash::Sequential  slot = id & mask. Exchange order ids are (nearly)
//                       sequential, so orders created close in time land in
//                       adjacent slots -> the working set stays in L1/L2.
//                       1.7x faster book replay than Fibonacci hashing.
//                       Degrades on adversarial ids (e.g. all multiples of 2^k).
//   IdHash::Fibonacci   slot = (id * 2^64/phi) >> shift. Robust to any id
//                       pattern, but scatters sequential ids across the whole
//                       table, so each lookup is a likely cache miss.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "hft/types.hpp"

namespace hft {

enum class IdHash : std::uint8_t { Sequential, Fibonacci };

template <typename V, IdHash Hash = IdHash::Sequential>
class FlatIdMap {
public:
    static constexpr OrderId kEmpty = 0;  // order id 0 is reserved

    /// Sized for `max_entries` at <= 50% load factor.
    explicit FlatIdMap(std::size_t max_entries) {
        std::size_t cap = 16;
        while (cap < max_entries * 2) cap <<= 1;
        slots_.assign(cap, Slot{kEmpty, V{}});
        mask_ = cap - 1;
        shift_ = 64 - static_cast<unsigned>(std::countr_zero(cap));
        max_entries_ = cap / 2;
    }

    /// Returns false if the key exists, is 0, or the table is at capacity.
    bool insert(OrderId key, V value) noexcept {
        if (key == kEmpty || size_ >= max_entries_) [[unlikely]] return false;
        std::size_t i = home(key);
        while (slots_[i].key != kEmpty) {
            if (slots_[i].key == key) return false;
            i = (i + 1) & mask_;
        }
        slots_[i] = Slot{key, value};
        ++size_;
        return true;
    }

    [[nodiscard]] V* find(OrderId key) noexcept {
        if (key == kEmpty) [[unlikely]] return nullptr;
        for (std::size_t i = home(key); slots_[i].key != kEmpty; i = (i + 1) & mask_) {
            if (slots_[i].key == key) return &slots_[i].value;
        }
        return nullptr;
    }

    [[nodiscard]] const V* find(OrderId key) const noexcept {
        return const_cast<FlatIdMap*>(this)->find(key);
    }

    bool erase(OrderId key) noexcept {
        if (key == kEmpty) [[unlikely]] return false;
        std::size_t hole = home(key);
        while (slots_[hole].key != key) {
            if (slots_[hole].key == kEmpty) return false;
            hole = (hole + 1) & mask_;
        }
        // Backward-shift deletion: pull later members of the probe chain back
        // into the hole whenever that does not move them before their home.
        std::size_t j = hole;
        for (;;) {
            j = (j + 1) & mask_;
            if (slots_[j].key == kEmpty) break;
            const std::size_t h = home(slots_[j].key);
            // Entry at j may move to `hole` iff its home is NOT in (hole, j].
            const std::size_t dist_home = (j - h) & mask_;
            const std::size_t dist_hole = (j - hole) & mask_;
            if (dist_home >= dist_hole) {
                slots_[hole] = slots_[j];
                hole = j;
            }
        }
        slots_[hole].key = kEmpty;
        --size_;
        return true;
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return max_entries_; }

private:
    struct Slot {
        OrderId key;
        V value;
    };

    [[nodiscard]] std::size_t home(OrderId key) const noexcept {
        if constexpr (Hash == IdHash::Sequential) {
            return static_cast<std::size_t>(key) & mask_;
        } else {
            return static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> shift_);
        }
    }

    std::vector<Slot> slots_;
    std::size_t mask_ = 0;
    unsigned shift_ = 0;
    std::size_t size_ = 0;
    std::size_t max_entries_ = 0;
};

}  // namespace hft
