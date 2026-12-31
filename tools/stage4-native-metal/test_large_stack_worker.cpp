// SPDX-License-Identifier: MIT
// Host unit test: X1EPerfHelpers.hpp X1ELargeStackWorkerPool (sole large-stack executor;
// replaces the duplicate single-thread LargeStackWorker previously in X1EMetalPackCache.hpp).
// Verifies:
//   - 100 calls on a 1-worker pool reuse ONE single pthread_t (no per-call pthread_create/join)
//   - Worker stack size >= 16 MiB (verified via pthread_get_stacksize_np + 2 MiB stack frame)
//   - 4-worker pool executes concurrent callers safely with <= 4 worker threads
//   - Recursive invocation from inside a worker runs inline with ZERO deadlock
//   - Forked child safely executes inline without joining/waiting on parent's dead worker tids
//   - RAII DoneGuard propagates exceptions without deadlock and keeps pool healthy
//   - Configurable idle-timeout worker reclamation releases TLS + stack and respawns on demand
#include "X1EPerfHelpers.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <set>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr size_t kLargeStackDefaultBytes = 16u << 20;

struct ProbeCtx {
    pthread_t seen_tid{};
    size_t stack_bytes = 0;
    uint32_t checksum = 0;
    int depth = 0;
    int max_depth = 0;
    pthread_t nested_tid{};
    X1ELargeStackWorkerPool *pool = nullptr;
};

__attribute__((noinline)) uint32_t exercise_large_stack_frame(uint32_t seed) {
    // Allocate 2 MiB on the worker stack (would overflow default 512 KiB macOS pthread stack!).
    volatile uint8_t buf[2u * 1024u * 1024u];
    buf[0] = static_cast<uint8_t>(seed & 0xFFu);
    buf[sizeof(buf) / 2u] = static_cast<uint8_t>((seed >> 8) & 0xFFu);
    buf[sizeof(buf) - 1u] = static_cast<uint8_t>((seed >> 16) & 0xFFu);
    return static_cast<uint32_t>(buf[0]) +
           (static_cast<uint32_t>(buf[sizeof(buf) / 2u]) << 8) +
           (static_cast<uint32_t>(buf[sizeof(buf) - 1u]) << 16);
}

size_t query_current_thread_stack_size() {
#ifdef __APPLE__
    return pthread_get_stacksize_np(pthread_self());
#else
    pthread_attr_t attr;
    size_t sz = 0;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        (void)pthread_attr_getstacksize(&attr, &sz);
        pthread_attr_destroy(&attr);
    }
    return sz;
#endif
}

void probe_callback(void *raw) {
    auto *ctx = static_cast<ProbeCtx *>(raw);
    ctx->seen_tid = pthread_self();
    ctx->stack_bytes = query_current_thread_stack_size();
    ctx->checksum = exercise_large_stack_frame(0x123456u);
}

void recursive_callback(void *raw) {
    auto *ctx = static_cast<ProbeCtx *>(raw);
    ctx->depth += 1;
    if (ctx->depth == 1) {
        ctx->seen_tid = pthread_self();
    } else {
        ctx->nested_tid = pthread_self();
    }
    if (ctx->depth < ctx->max_depth) {
        ctx->pool->run_sync(recursive_callback, ctx);
    }
}

struct MtWorkCtx {
    std::mutex *mu;
    std::set<std::thread::id> *worker_ids;
    std::atomic<int> *counter;
};

void mt_work_cb(void *raw) {
    auto *wctx = static_cast<MtWorkCtx *>(raw);
    {
        std::lock_guard<std::mutex> lk(*wctx->mu);
        wctx->worker_ids->insert(std::this_thread::get_id());
    }
    wctx->counter->fetch_add(1, std::memory_order_relaxed);
}

} // namespace

int main() {
    std::printf("=== test_large_stack_worker (X1ELargeStackWorkerPool) ===\n");

    const pthread_t main_tid = pthread_self();

    // 1. 100 calls on a 1-worker 16 MiB pool reuse ONE single pthread_t.
    {
        X1ELargeStackWorkerPool single_pool(1u, kLargeStackDefaultBytes);
        pthread_t first_worker_tid{};
        for (int i = 0; i < 100; ++i) {
            ProbeCtx ctx{};
            single_pool.run_sync(probe_callback, &ctx);
            assert(pthread_equal(ctx.seen_tid, main_tid) == 0);
            assert(ctx.stack_bytes >= kLargeStackDefaultBytes);
            assert(ctx.checksum == (0x56u + (0x34u << 8) + (0x12u << 16)));
            if (i == 0) {
                first_worker_tid = ctx.seen_tid;
            } else {
                assert(pthread_equal(ctx.seen_tid, first_worker_tid) != 0);
            }
        }
        std::printf("  [PASS] 100 calls reused 1 single worker pthread_t (stack >= %zu MiB)\n",
                    kLargeStackDefaultBytes >> 20);

        // 2. Recursive invocation inside the worker runs inline with ZERO deadlock.
        ProbeCtx rctx{};
        rctx.max_depth = 5;
        rctx.pool = &single_pool;
        single_pool.run_sync(recursive_callback, &rctx);
        assert(rctx.depth == 5);
        assert(pthread_equal(rctx.seen_tid, first_worker_tid) != 0);
        assert(pthread_equal(rctx.nested_tid, first_worker_tid) != 0);
        std::printf("  [PASS] 5-level recursive invocation ran inline on worker with zero deadlock\n");
    }

    // 3. Default 4-worker x 16 MiB pool handles 6 concurrent callers with <= 4 workers.
    {
        X1ELargeStackWorkerPool pool(4u, kLargeStackDefaultBytes);
        constexpr int kCallers = 6;
        std::atomic<int> counter{0};
        std::mutex mu;
        std::set<std::thread::id> worker_ids;
        std::vector<std::thread> callers;
        for (int i = 0; i < kCallers; ++i) {
            callers.emplace_back([&]() {
                for (int j = 0; j < 25; ++j) {
                    MtWorkCtx wctx{&mu, &worker_ids, &counter};
                    pool.run_sync(mt_work_cb, &wctx);
                }
            });
        }
        for (auto &t : callers) t.join();
        assert(counter.load() == kCallers * 25);
        assert(!worker_ids.empty() && worker_ids.size() <= 4u);
        std::printf("  [PASS] 6 concurrent callers ran 150 jobs across %zu (<=4) workers\n",
                    worker_ids.size());

        // 4. Fork safety: child must run inline without deadlocking or joining stale parent tids.
        const pid_t pid = ::fork();
        assert(pid >= 0);
        if (pid == 0) {
            int ran = 0;
            pool.run_sync([](void *p) { *static_cast<int *>(p) = 42; }, &ran);
            _exit(ran == 42 ? 0 : 1);
        }
        int status = 0;
        assert(::waitpid(pid, &status, 0) == pid);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        std::printf("  [PASS] forked child ran inline with zero stale-pthread join/deadlock\n");
    }

    // 5. RAII DoneGuard exception safety: throwing inside job->fn MUST NOT deadlock caller,
    //    must rethrow cleanly, and pool remains healthy for subsequent jobs.
    {
        X1ELargeStackWorkerPool pool(2u, kLargeStackDefaultBytes);
        bool caught = false;
        try {
            pool.run_sync(
                [](void *) { throw std::runtime_error("x1e_simulated_codegen_throw"); },
                nullptr);
        } catch (const std::runtime_error &e) {
            caught = (std::strcmp(e.what(), "x1e_simulated_codegen_throw") == 0);
        }
        assert(caught);
        int ok = 0;
        pool.run_sync([](void *p) { *static_cast<int *>(p) = 777; }, &ok);
        assert(ok == 777);
        std::printf("  [PASS] RAII DoneGuard propagates exception without deadlock and keeps pool healthy\n");
    }

    // 6. Configurable idle-timeout worker reclamation (50 ms): idle worker exits, invokes
    //    thread_local destructors (releasing TLS MTLCodeGenService + 16 MiB stack), drops
    //    worker_count() to 0, and respawns cleanly on demand for the next request.
    {
        static std::atomic<int> tlsDtorCount{0};
        struct TlsSentinel {
            bool active = false;
            ~TlsSentinel() {
                if (active) tlsDtorCount.fetch_add(1, std::memory_order_acq_rel);
            }
        };
        tlsDtorCount.store(0, std::memory_order_release);

        X1ELargeStackWorkerPool pool(2u, kLargeStackDefaultBytes, /*idleTimeoutMs=*/50ULL);
        ProbeCtx first{};
        pool.run_sync(
            [](void *raw) {
                static thread_local TlsSentinel sentinel{};
                sentinel.active = true;
                probe_callback(raw);
            },
            &first);
        assert(pthread_equal(first.seen_tid, main_tid) == 0);
        assert(first.stack_bytes >= kLargeStackDefaultBytes);
        assert(pool.worker_count() == 1u);

        for (int waitedMs = 0; waitedMs < 2000; waitedMs += 10) {
            if (pool.worker_count() == 0u && tlsDtorCount.load(std::memory_order_acquire) >= 1) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(pool.worker_count() == 0u);
        assert(tlsDtorCount.load(std::memory_order_acquire) == 1);

        ProbeCtx second{};
        pool.run_sync(
            [](void *raw) {
                static thread_local TlsSentinel sentinel{};
                sentinel.active = true;
                probe_callback(raw);
            },
            &second);
        assert(pthread_equal(second.seen_tid, main_tid) == 0);
        assert(second.stack_bytes >= kLargeStackDefaultBytes);
        assert(second.checksum == first.checksum);
        assert(pool.worker_count() == 1u);
        std::printf("  [PASS] 50ms idle timeout reclaimed worker + TLS dtor and respawned cleanly on demand\n");
    }

    std::printf("ALL test_large_stack_worker CHECKS PASSED!\n");
    return 0;
}
