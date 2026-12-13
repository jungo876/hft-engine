#include <memory>
#include <random>
#include <thread>
#include <unordered_map>

#include "hft/flat_id_map.hpp"
#include "hft/object_pool.hpp"
#include "hft/spsc_queue.hpp"
#include "test_framework.hpp"

using namespace hft;

TEST_CASE(flat_map_basic) {
    FlatIdMap<int> m(8);
    CHECK(m.insert(1, 10));
    CHECK(m.insert(2, 20));
    CHECK(!m.insert(1, 99));  // duplicate
    CHECK(!m.insert(0, 1));   // reserved key
    REQUIRE(m.find(1) != nullptr);
    CHECK_EQ(*m.find(1), 10);
    CHECK(m.find(3) == nullptr);
    CHECK(m.erase(1));
    CHECK(!m.erase(1));
    CHECK(m.find(1) == nullptr);
    CHECK_EQ(*m.find(2), 20);
    CHECK_EQ(m.size(), 1u);
}

TEST_CASE(flat_map_capacity_is_enforced) {
    FlatIdMap<int> m(4);
    std::size_t inserted = 0;
    for (OrderId k = 1; k <= 1000; ++k) inserted += m.insert(k, 0);
    CHECK_EQ(inserted, m.capacity());
}

// Randomised against std::unordered_map, small table => long probe chains,
// which is exactly where backward-shift deletion bugs hide. Run for both hash
// policies, and with a strided key pattern that forces heavy clustering.
template <IdHash H>
void flat_map_fuzz(std::uint64_t seed, OrderId stride) {
    std::mt19937_64 rng(seed);
    FlatIdMap<std::uint64_t, H> m(512);
    std::unordered_map<OrderId, std::uint64_t> ref;
    std::uniform_int_distribution<OrderId> key(1, 2000);
    for (int i = 0; i < 300'000; ++i) {
        const OrderId k = key(rng) * stride;
        switch (rng() % 3) {
            case 0: {
                const bool room = ref.size() < m.capacity();
                const bool expect = room && ref.count(k) == 0;
                CHECK_EQ(m.insert(k, k * 3), expect);
                if (expect) ref[k] = k * 3;
                break;
            }
            case 1:
                CHECK_EQ(m.erase(k), ref.erase(k) == 1);
                break;
            default: {
                const auto* v = m.find(k);
                const auto it = ref.find(k);
                REQUIRE((v != nullptr) == (it != ref.end()));
                if (v) CHECK_EQ(*v, it->second);
            }
        }
        REQUIRE(m.size() == ref.size());
    }
    for (const auto& [k, v] : ref) {
        REQUIRE(m.find(k) != nullptr);
        CHECK_EQ(*m.find(k), v);
    }
}

TEST_CASE(flat_map_fuzz_sequential_hash) { flat_map_fuzz<IdHash::Sequential>(7, 1); }
TEST_CASE(flat_map_fuzz_sequential_hash_strided_keys) { flat_map_fuzz<IdHash::Sequential>(8, 64); }
TEST_CASE(flat_map_fuzz_fibonacci_hash) { flat_map_fuzz<IdHash::Fibonacci>(9, 1); }
TEST_CASE(flat_map_fuzz_fibonacci_hash_strided_keys) { flat_map_fuzz<IdHash::Fibonacci>(10, 64); }

TEST_CASE(object_pool_acquire_release) {
    struct Obj {
        int a = 0;
        double b = 0;
    };
    ObjectPool<Obj> pool(3);
    Obj* x = pool.acquire();
    Obj* y = pool.acquire();
    Obj* z = pool.acquire();
    REQUIRE(x && y && z);
    CHECK(pool.acquire() == nullptr);
    CHECK_EQ(pool.in_use(), 3u);
    x->a = 42;
    pool.release(x);
    Obj* w = pool.acquire();
    CHECK(w == x);       // LIFO reuse: hot in cache
    CHECK_EQ(w->a, 0);   // value-initialised on acquire
    CHECK_EQ(pool.available(), 0u);
}

TEST_CASE(spsc_single_thread_semantics) {
    auto q = std::make_unique<SpscQueue<int, 4>>();
    int v = 0;
    CHECK(!q->try_pop(v));
    for (int i = 0; i < 4; ++i) CHECK(q->try_push(i));
    CHECK(!q->try_push(99));  // full
    for (int round = 0; round < 10; ++round) {  // exercise index wrap-around
        CHECK(q->try_pop(v));
        CHECK_EQ(v, round);
        CHECK(q->try_push(round + 4));
    }
    CHECK_EQ(q->size_approx(), 4u);
}

TEST_CASE(spsc_two_threads_preserve_order) {
    constexpr std::uint64_t N = 2'000'000;
    auto q = std::make_unique<SpscQueue<std::uint64_t, 1024>>();
    std::uint64_t errors = 0, sum = 0;
    std::thread consumer([&] {
        std::uint64_t expect = 0, v = 0;
        while (expect < N) {
            if (q->try_pop(v)) {
                errors += (v != expect);
                sum += v;
                ++expect;
            }
        }
    });
    for (std::uint64_t i = 0; i < N; ++i)
        while (!q->try_push(i)) {
        }
    consumer.join();
    CHECK_EQ(errors, 0u);
    CHECK_EQ(sum, N * (N - 1) / 2);
}
