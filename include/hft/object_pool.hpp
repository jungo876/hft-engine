// Fixed-capacity object pool.
//
// All memory is allocated (and touched, so pages are faulted in) once at
// start-up. acquire()/release() are O(1) pointer pushes/pops on a free list,
// so the trading hot path never calls malloc/new, never takes the allocator
// lock, and never triggers a page fault.
#pragma once

#include <cstddef>
#include <memory>
#include <type_traits>
#include <vector>

namespace hft {

template <typename T>
class ObjectPool {
    static_assert(std::is_trivially_destructible_v<T>,
                  "pool objects are recycled without running destructors");

public:
    explicit ObjectPool(std::size_t capacity)
        : storage_(std::make_unique<T[]>(capacity)),  // value-init => pre-faulted
          capacity_(capacity) {
        free_.reserve(capacity);
        // Push in reverse so the first acquire() returns slot 0, then 1, ...
        // (sequential addresses are friendlier to the hardware prefetcher).
        for (std::size_t i = capacity; i-- > 0;) free_.push_back(&storage_[i]);
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    /// Returns a value-initialised object, or nullptr if the pool is exhausted.
    [[nodiscard]] T* acquire() noexcept {
        if (free_.empty()) [[unlikely]] return nullptr;
        T* p = free_.back();
        free_.pop_back();
        *p = T{};
        return p;
    }

    void release(T* p) noexcept { free_.push_back(p); }

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::size_t available() const noexcept { return free_.size(); }
    [[nodiscard]] std::size_t in_use() const noexcept { return capacity_ - free_.size(); }

private:
    std::unique_ptr<T[]> storage_;
    std::vector<T*> free_;  // reserved to capacity: push_back never reallocates
    std::size_t capacity_;
};

}  // namespace hft
