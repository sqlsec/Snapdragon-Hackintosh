// SPDX-License-Identifier: MIT
// Host ASan/UBSan/TSan regression tests for X1EPerfHelpers.hpp:
//   1. X1EBoundedLruCache (MSL RAM LRU): distinct-address equal-content keys,
//      1000x repeated lookup stability, hot-item promotion, exact capacity-64 eviction,
//      byte-cap eviction, concurrent threads, lock-free value destruction, and
//      memory-pressure warn/critical trimming.
//   2. X1ELargeStackWorkerPool: 16 temporary caller threads x 64 concurrent tasks
//      creating thread_local resources inside the worker block (<= 4 created, 100%
//      same-thread affinity, 0 caller-thread creations), plus inline nested fallback.
#include "X1EPerfHelpers.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

std::string make_heap_key(uint32_t id) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "pack:msl_shader_cache_key_%08u_0123456789abcdef0123456789abcdef", id);
    return std::string(buf);
}

void test_bounded_lru_distinct_keys_and_eviction() {
    constexpr size_t kCap = 64u;
    constexpr size_t kMaxBytes = 32u * 1024u * 1024u;
    constexpr size_t kMaxSingle = 8u * 1024u * 1024u;
    X1EBoundedLruCache<std::shared_ptr<const std::vector<uint8_t>>> cache(kCap, kMaxBytes, kMaxSingle);

    const std::string hotKeyOrig = make_heap_key(0u);
    auto hotVal = std::make_shared<std::vector<uint8_t>>(1024u, 0xABu);
    cache.put(hotKeyOrig, hotVal, hotVal->size());
    assert(cache.entry_count() == 1u);
    assert(cache.order_size() == 1u);
    assert(cache.total_bytes() == 1024u);

    size_t distinctPtrSeen = 0u;
    for (int i = 0; i < 1000; ++i) {
        auto freshKey = std::make_unique<std::string>(make_heap_key(0u));
        if (freshKey->data() != hotKeyOrig.data()) ++distinctPtrSeen;
        std::shared_ptr<const std::vector<uint8_t>> out;
        assert(cache.get(*freshKey, out));
        assert(out && out->size() == 1024u && (*out)[0] == 0xABu);
    }
    assert(distinctPtrSeen == 1000u);
    assert(cache.entry_count() == 1u);
    assert(cache.order_size() == 1u);
    assert(cache.total_bytes() == 1024u);
    assert(cache.mru_key() == hotKeyOrig);

    for (uint32_t i = 1u; i < kCap; ++i) {
        auto v = std::make_shared<std::vector<uint8_t>>(1024u, static_cast<uint8_t>(i));
        cache.put(make_heap_key(i), v, v->size());
    }
    assert(cache.entry_count() == kCap);
    assert(cache.order_size() == kCap);
    assert(cache.total_bytes() == kCap * 1024u);
    assert(cache.lru_key() == make_heap_key(0u));
    assert(cache.mru_key() == make_heap_key(63u));

    {
        auto freshHot = std::make_unique<std::string>(make_heap_key(0u));
        assert(freshHot->data() != hotKeyOrig.data());
        std::shared_ptr<const std::vector<uint8_t>> out;
        assert(cache.get(*freshHot, out));
        assert(out && (*out)[0] == 0xABu);
    }
    assert(cache.lru_key() == make_heap_key(1u));
    assert(cache.mru_key() == make_heap_key(0u));

    {
        auto v64 = std::make_shared<std::vector<uint8_t>>(1024u, 64u);
        cache.put(make_heap_key(64u), v64, v64->size());
    }
    assert(cache.entry_count() == kCap);
    assert(cache.order_size() == kCap);
    {
        std::shared_ptr<const std::vector<uint8_t>> probe;
        assert(!cache.get(make_heap_key(1u), probe));
        assert(cache.get(make_heap_key(0u), probe) && probe && (*probe)[0] == 0xABu);
        assert(cache.get(make_heap_key(64u), probe) && probe && (*probe)[0] == 64u);
    }

    {
        auto updated = std::make_shared<std::vector<uint8_t>>(2048u, 0xCDu);
        cache.put(make_heap_key(0u), updated, updated->size());
        assert(cache.entry_count() == kCap);
        assert(cache.order_size() == kCap);
        assert(cache.total_bytes() == (kCap - 1u) * 1024u + 2048u);
        assert(cache.mru_key() == make_heap_key(0u));
    }

    for (uint32_t j = 0u; j < 10u; ++j) {
        for (int r = 0; r < 100; ++r) {
            std::shared_ptr<const std::vector<uint8_t>> probe;
            assert(cache.get(make_heap_key(0u), probe));
        }
        auto vj = std::make_shared<std::vector<uint8_t>>(1024u, static_cast<uint8_t>(65u + j));
        cache.put(make_heap_key(65u + j), vj, vj->size());
    }
    assert(cache.entry_count() == kCap);
    assert(cache.order_size() == kCap);
    {
        std::shared_ptr<const std::vector<uint8_t>> probe;
        assert(cache.get(make_heap_key(0u), probe) && probe && (*probe)[0] == 0xCDu);
        for (uint32_t evicted = 1u; evicted <= 11u; ++evicted) {
            assert(!cache.get(make_heap_key(evicted), probe));
        }
        assert(cache.get(make_heap_key(12u), probe));
    }
}

void test_bounded_lru_byte_cap_and_concurrent_threads() {
    {
        X1EBoundedLruCache<int> cache(64u, 1024u, 512u);
        cache.put(make_heap_key(1u), 1, 600u);
        assert(cache.entry_count() == 0u && cache.order_size() == 0u && cache.total_bytes() == 0u);
        cache.put(make_heap_key(1u), 1, 0u);
        assert(cache.entry_count() == 0u);
        cache.put(make_heap_key(1u), 10, 400u);
        cache.put(make_heap_key(2u), 20, 400u);
        assert(cache.entry_count() == 2u && cache.total_bytes() == 800u);
        int out = 0;
        assert(cache.get(make_heap_key(1u), out) && out == 10);
        cache.put(make_heap_key(3u), 30, 400u);
        assert(cache.entry_count() == 2u && cache.order_size() == 2u && cache.total_bytes() == 800u);
        assert(!cache.get(make_heap_key(2u), out));
        assert(cache.get(make_heap_key(1u), out) && out == 10);
        assert(cache.get(make_heap_key(3u), out) && out == 30);
    }

    {
        struct TrackedVal {
            X1EBoundedLruCache<TrackedVal> *owner = nullptr;
            std::atomic<int> *dtorCount = nullptr;
            TrackedVal() = default;
            TrackedVal(X1EBoundedLruCache<TrackedVal> *o, std::atomic<int> *c)
                : owner(o), dtorCount(c) {}
            TrackedVal(const TrackedVal &other) : owner(other.owner), dtorCount(other.dtorCount) {}
            TrackedVal(TrackedVal &&other) noexcept
                : owner(other.owner), dtorCount(other.dtorCount) {
                other.owner = nullptr;
                other.dtorCount = nullptr;
            }
            TrackedVal &operator=(const TrackedVal &other) {
                if (this != &other) {
                    owner = other.owner;
                    dtorCount = other.dtorCount;
                }
                return *this;
            }
            TrackedVal &operator=(TrackedVal &&other) noexcept {
                if (this != &other) {
                    owner = other.owner;
                    dtorCount = other.dtorCount;
                    other.owner = nullptr;
                    other.dtorCount = nullptr;
                }
                return *this;
            }
            ~TrackedVal() {
                if (owner && dtorCount) {
                    (void)owner->entry_count();
                    dtorCount->fetch_add(1, std::memory_order_relaxed);
                }
            }
        };
        std::atomic<int> dtors{0};
        X1EBoundedLruCache<TrackedVal> cache(1u, 1024u, 512u);
        cache.put("k1", TrackedVal(&cache, &dtors), 64u);
        cache.put("k2", TrackedVal(&cache, &dtors), 64u);
        assert(dtors.load() >= 1);
        cache.put("k2", TrackedVal(&cache, &dtors), 64u);
        assert(dtors.load() >= 2);
    }

    {
        X1EBoundedLruCache<std::shared_ptr<const std::vector<uint8_t>>> cache(64u, 256u * 1024u, 4096u);
        std::vector<std::thread> threads;
        for (uint32_t t = 0u; t < 8u; ++t) {
            threads.emplace_back([&cache, t]() {
                for (uint32_t i = 0u; i < 500u; ++i) {
                    const uint32_t id = (t * 19u + i) % 96u;
                    const std::string k = make_heap_key(id);
                    if ((i & 1u) == 0u) {
                        auto v = std::make_shared<std::vector<uint8_t>>(1024u, static_cast<uint8_t>(id));
                        cache.put(k, v, v->size());
                    } else {
                        std::shared_ptr<const std::vector<uint8_t>> out;
                        if (cache.get(k, out)) {
                            assert(out && out->size() == 1024u && (*out)[0] == static_cast<uint8_t>(id));
                        }
                    }
                }
            });
        }
        for (auto &th : threads) th.join();
        assert(cache.entry_count() == cache.order_size());
        assert(cache.entry_count() <= 64u);
        assert(cache.total_bytes() <= 256u * 1024u);
    }
}

void test_pool_worker_thread_local_bounded() {
    X1ELargeStackWorkerPool pool(4u, 1u << 20);

    struct FakeService {
        std::thread::id creatorThread;
        int id;
    };
    struct SharedState {
        std::atomic<int> createCount{0};
        std::atomic<int> completed{0};
        std::atomic<int> wrongThreadAffinity{0};
        std::atomic<int> createdOnCallerThread{0};
        std::mutex mu;
        std::set<std::thread::id> callerIds;
        std::set<std::thread::id> workerIds;
        std::vector<std::unique_ptr<FakeService>> services;
    } state;

    struct TaskCtx {
        SharedState *st;
        std::thread::id callerId;
    };

    auto taskFn = [](void *raw) {
        auto *ctx = static_cast<TaskCtx *>(raw);
        SharedState *st = ctx->st;
        const std::thread::id self = std::this_thread::get_id();
        static thread_local FakeService *tlFakeService = nullptr;
        if (!tlFakeService) {
            const int id = st->createCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (self == ctx->callerId) {
                st->createdOnCallerThread.fetch_add(1, std::memory_order_relaxed);
            }
            auto svc = std::make_unique<FakeService>(FakeService{self, id});
            tlFakeService = svc.get();
            std::lock_guard<std::mutex> lk(st->mu);
            st->services.push_back(std::move(svc));
            st->workerIds.insert(self);
        }
        if (tlFakeService->creatorThread != self) {
            st->wrongThreadAffinity.fetch_add(1, std::memory_order_relaxed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        st->completed.fetch_add(1, std::memory_order_relaxed);
    };

    std::vector<std::thread> callers;
    callers.reserve(16u);
    for (int t = 0; t < 16; ++t) {
        callers.emplace_back([&pool, &state, &taskFn]() {
            const std::thread::id callerId = std::this_thread::get_id();
            {
                std::lock_guard<std::mutex> lk(state.mu);
                state.callerIds.insert(callerId);
            }
            for (int i = 0; i < 4; ++i) {
                TaskCtx ctx{&state, callerId};
                pool.run_sync(taskFn, &ctx);
            }
        });
    }
    for (auto &th : callers) th.join();

    assert(state.completed.load() == 64);
    assert(state.createCount.load() >= 1 && state.createCount.load() <= 4);
    assert(state.workerIds.size() <= 4u);
    assert(state.wrongThreadAffinity.load() == 0);
    assert(state.createdOnCallerThread.load() == 0);

    struct NestedCtx {
        X1ELargeStackWorkerPool *pool;
        SharedState *st;
        void (*fn)(void *);
        std::thread::id outerWorker;
        int innerRan;
    } nested{&pool, &state, taskFn, {}, 0};
    pool.run_sync(
        [](void *raw) {
            auto *n = static_cast<NestedCtx *>(raw);
            n->outerWorker = std::this_thread::get_id();
            assert(n->pool->is_worker_thread());
            TaskCtx inner{n->st, std::thread::id{}};
            n->pool->run_sync(n->fn, &inner);
            assert(std::this_thread::get_id() == n->outerWorker);
            n->innerRan = 1;
        },
        &nested);
    assert(nested.innerRan == 1);
    assert(state.completed.load() == 65);
    assert(state.createCount.load() <= 4);
}

void test_bounded_lru_memory_pressure_trim_and_clear() {
    X1EBoundedLruCache<int> cache(16u, 16384u, 4096u);
    for (uint32_t i = 0u; i < 8u; ++i) {
        cache.put(make_heap_key(i), static_cast<int>(i), 1024u);
    }
    assert(cache.entry_count() == 8u && cache.total_bytes() == 8192u);
    const size_t warnEvicted = cache.trim_for_memory_pressure(false);
    assert(warnEvicted == 4u);
    assert(cache.entry_count() == 4u && cache.order_size() == 4u && cache.total_bytes() == 4096u);
    int out = -1;
    for (uint32_t i = 0u; i < 4u; ++i) assert(!cache.get(make_heap_key(i), out));
    for (uint32_t i = 4u; i < 8u; ++i) assert(cache.get(make_heap_key(i), out) && out == static_cast<int>(i));
    const size_t critEvicted = cache.trim_for_memory_pressure(true);
    assert(critEvicted == 4u);
    assert(cache.entry_count() == 0u && cache.order_size() == 0u && cache.total_bytes() == 0u);
}

} // namespace

int main() {
    test_bounded_lru_distinct_keys_and_eviction();
    std::printf("  [PASS] 01_bounded_lru_distinct_keys_1000_lookups_cap64_eviction\n");
    test_bounded_lru_byte_cap_and_concurrent_threads();
    std::printf("  [PASS] 02_bounded_lru_byte_cap_lockfree_dtor_and_threads\n");
    test_pool_worker_thread_local_bounded();
    std::printf("  [PASS] 03_worker_pool_16_callers_64_tasks_thread_local_le_4\n");
    test_bounded_lru_memory_pressure_trim_and_clear();
    std::printf("  [PASS] 04_bounded_lru_memory_pressure_warn_and_critical\n");
    std::printf("ALL PERF HELPERS TESTS PASSED!\n");
    return 0;
}
