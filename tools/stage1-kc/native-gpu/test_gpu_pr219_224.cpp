// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// test_gpu_pr219_224.cpp: Multi-threaded ASan+UBSan and TSan host stress & contract tests
// for hardened PR #219 (user-client RW gate + lock-free WaitFence + per-ring close drain)
// and hardened PR #224 (bounded 128 MiB FIFO background memory release + S2Idle/Slumber/stop).

#include "X1EGpuDeferredRelease.h"
#include "X1EGpuTlbBatch.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using SteadyClock = std::chrono::steady_clock;

static std::string readSiblingFile(const char *rel)
{
    std::string base(__FILE__);
    const size_t slash = base.find_last_of('/');
    const std::string dir = (slash == std::string::npos) ? "." : base.substr(0, slash);
    std::ifstream ifs(dir + "/" + rel, std::ios::binary);
    assert(ifs.good() && "failed to open sibling source file");
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

// ---------------------------------------------------------------------------
// Part 1: PR #219 UserClient RW Gate + Concurrent WaitFence / MapMemory / Close / Stop
// ---------------------------------------------------------------------------

struct FakeMd {
    std::atomic<int> refs{1};
    std::atomic<int> completes{0};
    uint64_t bytes = 0ULL;

    void retain()
    {
        int prev = refs.fetch_add(1, std::memory_order_relaxed);
        assert(prev > 0 && "retain on freed FakeMd");
    }
    void complete()
    {
        completes.fetch_add(1, std::memory_order_relaxed);
    }
    void release()
    {
        int prev = refs.fetch_sub(1, std::memory_order_acq_rel);
        assert(prev > 0 && "double release on FakeMd");
        if (prev == 1)
            delete this;
    }
};

struct ModelUserClient {
    static constexpr uint32_t kMaxBos = 64u;
    struct Bo {
        bool     inUse = false;
        bool     pendingFree = false;
        uint32_t pinCount = 0u;
        uint32_t token = 0u;
        uint64_t handle = 0ULL;
        FakeMd  *md = nullptr;
    };

    std::shared_mutex              gate;
    bool                           closing = false;
    std::mutex                     lock;
    std::condition_variable        cv;
    x1e_gpu::ClientCloseDrainState closeDrain{};
    x1e_gpu::ClientCloseDrainState bosCleaned{};
    x1e_gpu::ClientFenceTracker    fenceTracker{};

    Bo                           *bos = nullptr;
    uint64_t                      nextHandle = 1ULL;
    uint32_t                      nextToken = 1u;
    uint64_t                      clientId = 1ULL;
    std::atomic<uint64_t>         ringSeq[2]{};
    std::atomic<uint64_t>         ringDone[2]{};
    std::atomic<bool>             gpuReady{true};
    std::atomic<bool>             gpuPoisoned{false};
    std::atomic<bool>             gpuSlumbering{false};
    std::atomic<bool>             gpuSleeping{false};

    std::atomic<uint32_t>         drainRuns{0u};
    std::atomic<uint32_t>         cleanupRuns{0u};
    std::atomic<bool>             drainFinished{false};
    std::atomic<uint32_t>         unmapBeforeDrain{0u};
    std::atomic<uint32_t>         sliceReleaseBeforeDrain{0u};
    std::atomic<bool>             sliceReleased{false};
    std::atomic<uint64_t>         waitsCompleted{0ULL};
    std::atomic<uint64_t>         mapsSucceeded{0ULL};

    // Optional P1-1 cross-client SMMU PTE & VA-slice ownership hooks
    std::mutex                   *pteLock = nullptr;
    uint64_t                     *pteOwner = nullptr; // array of kMaxBos entries
    std::atomic<uint32_t>        *crossClientUnmaps = nullptr;
    std::atomic<uint32_t>        *sliceBusy = nullptr;
    uint32_t                      finalizeDelayUs = 0u;

    ModelUserClient()
    {
        bos = new Bo[kMaxBos]{};
    }

    ~ModelUserClient()
    {
        // Mirrors NativeAdrenoUserClient::free() — runs only after all methods/close/stop exit.
        delete[] bos;
        bos = nullptr;
    }

    bool shouldDrainOnClose() const
    {
        return gpuReady.load(std::memory_order_acquire) &&
               !gpuPoisoned.load(std::memory_order_acquire) &&
               !gpuSleeping.load(std::memory_order_acquire) &&
               !gpuSlumbering.load(std::memory_order_acquire);
    }

    int waitFence(uint32_t ring, uint64_t target, uint32_t timeoutMs)
    {
        // Never holds gate or lock!
        auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeoutMs);
        while (ringDone[ring & 1u].load(std::memory_order_acquire) < target) {
            if (SteadyClock::now() >= deadline)
                return -1; // timeout
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        waitsCompleted.fetch_add(1ULL, std::memory_order_relaxed);
        return 0;
    }

    int boAlloc(uint64_t &outHandle, uint32_t &outToken)
    {
        std::shared_lock<std::shared_mutex> rg(gate);
        if (closing)
            return -2; // kIOReturnNotOpen
        std::lock_guard<std::mutex> lg(lock);
        for (uint32_t i = 0u; i < kMaxBos; ++i) {
            if (!bos[i].inUse) {
                bos[i].inUse = true;
                bos[i].pendingFree = false;
                bos[i].pinCount = 0u;
                bos[i].handle = nextHandle++;
                bos[i].token = nextToken++;
                bos[i].md = new FakeMd();
                outHandle = bos[i].handle;
                outToken = bos[i].token;
                return 0;
            }
        }
        return -3;
    }

    int boPin(uint64_t handle)
    {
        std::shared_lock<std::shared_mutex> rg(gate);
        if (closing)
            return -2;
        std::lock_guard<std::mutex> lg(lock);
        for (uint32_t i = 0u; i < kMaxBos; ++i) {
            if (bos[i].inUse && !bos[i].pendingFree && bos[i].handle == handle) {
                ++bos[i].pinCount;
                return 0;
            }
        }
        return -4;
    }

    int boUnpin(uint64_t handle)
    {
        std::shared_lock<std::shared_mutex> rg(gate);
        FakeMd *drop = nullptr;
        {
            std::lock_guard<std::mutex> lg(lock);
            for (uint32_t i = 0u; i < kMaxBos; ++i) {
                if (bos[i].inUse && (bos[i].handle == handle || (bos[i].pendingFree && bos[i].pinCount > 0u))) {
                    if (--bos[i].pinCount == 0u && bos[i].pendingFree) {
                        drop = bos[i].md;
                        bos[i] = Bo{};
                    }
                    break;
                }
            }
        }
        if (drop) {
            drop->complete();
            drop->release();
        }
        return 0;
    }

    int boFree(uint64_t handle)
    {
        std::shared_lock<std::shared_mutex> rg(gate);
        if (closing)
            return -2;
        FakeMd *drop = nullptr;
        {
            std::lock_guard<std::mutex> lg(lock);
            for (uint32_t i = 0u; i < kMaxBos; ++i) {
                if (bos[i].inUse && !bos[i].pendingFree && bos[i].handle == handle) {
                    bos[i].handle = 0ULL;
                    bos[i].pendingFree = true;
                    if (bos[i].pinCount == 0u) {
                        drop = bos[i].md;
                        bos[i] = Bo{};
                    }
                    break;
                }
            }
        }
        if (drop) {
            drop->complete();
            drop->release();
        }
        return 0;
    }

    int clientMemoryForType(uint32_t token, FakeMd **outMd)
    {
        *outMd = nullptr;
        std::shared_lock<std::shared_mutex> rg(gate);
        if (closing || !bos)
            return -2;
        std::lock_guard<std::mutex> lg(lock);
        for (uint32_t i = 0u; i < kMaxBos; ++i) {
            if (bos[i].inUse && !bos[i].pendingFree && bos[i].token == token && bos[i].md) {
                bos[i].md->retain();
                *outMd = bos[i].md;
                mapsSucceeded.fetch_add(1ULL, std::memory_order_relaxed);
                return 0;
            }
        }
        return -4;
    }

    int submit(uint32_t ring, uint64_t waitPrevFence, uint32_t waitMs, uint64_t &outFence)
    {
        std::shared_lock<std::shared_mutex> rg(gate);
        if (closing)
            return -2;
        if (waitPrevFence != 0ULL) {
            rg.unlock();
            int wr = waitFence(ring, waitPrevFence, waitMs);
            rg.lock();
            if (wr != 0)
                return wr;
            if (closing)
                return -2;
        }
        const uint64_t f = ringSeq[ring & 1u].fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
        fenceTracker.recordSubmitOnRing(ring & 1u, f);
        outFence = f;
        return 0;
    }

    void beginClosing()
    {
        std::unique_lock<std::shared_mutex> wg(gate);
        closing = true;
    }

    void drainFencesOnce()
    {
        std::unique_lock<std::mutex> ul(lock, std::defer_lock);
        closeDrain.runOnce(
            [&]() { ul.lock(); },
            [&]() { ul.unlock(); },
            [&](void *) { cv.wait(ul); },
            [&](void *) { cv.notify_all(); },
            [&]() {
                drainRuns.fetch_add(1u, std::memory_order_relaxed);
                for (uint32_t r = 0u; r < 2u; ++r) {
                    const uint64_t f = fenceTracker.fenceToDrainOnRing(
                        r, shouldDrainOnClose(), false, false, false);
                    if (!f)
                        continue;
                    int ret = -1;
                    for (uint32_t slice = 0u; slice < 8u && ret != 0; ++slice) {
                        if (!shouldDrainOnClose())
                            break;
                        ret = waitFence(r, f, 20u);
                    }
                }
                drainFinished.store(true, std::memory_order_release);
            });
    }

    void cleanupAllBos()
    {
        cleanupRuns.fetch_add(1u, std::memory_order_relaxed);
        if (!drainFinished.load(std::memory_order_acquire))
            unmapBeforeDrain.fetch_add(1u, std::memory_order_relaxed);
        for (;;) {
            std::vector<std::pair<uint32_t, FakeMd *>> batch;
            {
                std::lock_guard<std::mutex> lg(lock);
                for (uint32_t i = 0u; i < kMaxBos && batch.size() < 8u; ++i) {
                    if (!bos[i].inUse)
                        continue;
                    if (bos[i].md)
                        batch.emplace_back(i, bos[i].md);
                    bos[i] = Bo{};
                }
            }
            for (auto &item : batch) {
                if (finalizeDelayUs > 0u)
                    std::this_thread::sleep_for(std::chrono::microseconds(finalizeDelayUs));
                if (pteLock && pteOwner) {
                    std::lock_guard<std::mutex> pl(*pteLock);
                    if (pteOwner[item.first] != 0ULL && pteOwner[item.first] != clientId)
                        crossClientUnmaps->fetch_add(1u, std::memory_order_relaxed);
                    pteOwner[item.first] = 0ULL;
                }
                item.second->complete();
                item.second->release();
            }
            if (batch.empty())
                break;
        }
    }

    void cleanupAllBosOnce()
    {
        std::unique_lock<std::mutex> ul(lock, std::defer_lock);
        bosCleaned.runOnce(
            [&]() { ul.lock(); },
            [&]() { ul.unlock(); },
            [&](void *) { cv.wait(ul); },
            [&](void *) { cv.notify_all(); },
            [&]() { cleanupAllBos(); });
    }

    void clientClose()
    {
        beginClosing();
        drainFencesOnce();
        cleanupAllBosOnce();
    }

    void stop()
    {
        beginClosing();
        drainFencesOnce();
        cleanupAllBosOnce();
        if (!drainFinished.load(std::memory_order_acquire))
            sliceReleaseBeforeDrain.fetch_add(1u, std::memory_order_relaxed);
        sliceReleased.store(true, std::memory_order_release);
        if (sliceBusy)
            sliceBusy->store(0u, std::memory_order_release);
    }
};

static void testPr219WaitFenceDoesNotBlockMapMemory()
{
    ModelUserClient uc;
    uint64_t h = 0ULL;
    uint32_t tok = 0u;
    assert(uc.boAlloc(h, tok) == 0);

    // 4 threads sleeping 40 ms in WaitFence on an unretired fence.
    std::atomic<uint32_t> inWait{0u};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 4; ++i) {
        waiters.emplace_back([&]() {
            inWait.fetch_add(1u, std::memory_order_release);
            (void)uc.waitFence(0u, 9999ULL, 40u);
        });
    }
    while (inWait.load(std::memory_order_acquire) < 4u)
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    // Measure 200 clientMemoryForType calls while 4 threads sleep in WaitFence.
    std::vector<uint64_t> us;
    us.reserve(200);
    for (int i = 0; i < 200; ++i) {
        auto t0 = SteadyClock::now();
        FakeMd *md = nullptr;
        assert(uc.clientMemoryForType(tok, &md) == 0);
        assert(md != nullptr);
        auto dt = std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now() - t0).count();
        us.push_back(static_cast<uint64_t>(dt));
        md->release();
    }
    for (auto &t : waiters)
        t.join();

    std::sort(us.begin(), us.end());
    const uint64_t medianUs = us[us.size() / 2];
    const uint64_t maxUs = us.back();
    assert(medianUs < 500ULL);
    assert(maxUs < 15000ULL);

    uc.ringDone[0].store(9999ULL, std::memory_order_release);
    uc.clientClose();
    uc.stop();
}

static void testPr219PendingFreeTokenRejected()
{
    ModelUserClient uc;
    uint64_t h = 0ULL;
    uint32_t tok = 0u;
    assert(uc.boAlloc(h, tok) == 0);
    assert(uc.boPin(h) == 0);
    // Free while pinned: BO stays in slot with pendingFree=true until unpinned.
    assert(uc.boFree(h) == 0);

    FakeMd *md = nullptr;
    assert(uc.clientMemoryForType(tok, &md) == -4);
    assert(md == nullptr);

    assert(uc.boUnpin(h) == 0);
    uc.clientClose();
    uc.stop();
}

static void testPr219PreSubmitWaitDoesNotBlockClose()
{
    ModelUserClient uc;
    std::atomic<int> submitRc{0};
    std::thread submitter([&]() {
        uint64_t f = 0ULL;
        submitRc.store(uc.submit(0u, 100ULL, 40u, f), std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto t0 = SteadyClock::now();
    uc.clientClose();
    auto closeMs = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t0).count();
    // clientClose() MUST NOT wait 40 ms for the pre-submit WaitFence!
    assert(closeMs < 20);

    // Retire fence so submitter wakes early and observes fClosing == true -> -2 (kIOReturnNotOpen).
    uc.ringDone[0].store(100ULL, std::memory_order_release);
    submitter.join();
    assert(submitRc.load(std::memory_order_acquire) == -2);
    uc.stop();
}

static void testPr219ConcurrentCloseStopAndDualRingDrain()
{
    for (int round = 0; round < 30; ++round) {
        ModelUserClient uc;
        std::atomic<bool> stopWorkers{false};
        std::atomic<bool> retireNow{false};

        // Background GPU retirement thread: Ring 0 retires fast, Ring 1 retires slightly slower.
        std::thread gpu([&]() {
            while (!retireNow.load(std::memory_order_acquire)) {
                uc.ringDone[0].store(uc.ringSeq[0].load(std::memory_order_acquire), std::memory_order_release);
                uint64_t r1 = uc.ringSeq[1].load(std::memory_order_acquire);
                if (r1 > 2ULL)
                    uc.ringDone[1].store(r1 - 2ULL, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            uc.ringDone[0].store(uc.ringSeq[0].load(std::memory_order_acquire), std::memory_order_release);
            uc.ringDone[1].store(uc.ringSeq[1].load(std::memory_order_acquire), std::memory_order_release);
        });

        std::vector<std::thread> workers;
        for (int w = 0; w < 6; ++w) {
            workers.emplace_back([&, w]() {
                while (!stopWorkers.load(std::memory_order_acquire)) {
                    if (w % 3 == 0) {
                        uint64_t h = 0ULL;
                        uint32_t tok = 0u;
                        if (uc.boAlloc(h, tok) == 0) {
                            FakeMd *md = nullptr;
                            if (uc.clientMemoryForType(tok, &md) == 0 && md)
                                md->release();
                            (void)uc.boFree(h);
                        }
                    } else if (w % 3 == 1) {
                        uint64_t f = 0ULL;
                        (void)uc.submit(static_cast<uint32_t>(w & 1), 0ULL, 0u, f);
                    } else {
                        uint64_t cur = uc.ringSeq[w & 1].load(std::memory_order_acquire);
                        if (cur)
                            (void)uc.waitFence(static_cast<uint32_t>(w & 1), cur, 5u);
                    }
                }
            });
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        // Race clientClose() AND stop() simultaneously while all 6 workers are hammering!
        std::thread closer([&]() { uc.clientClose(); });
        std::thread stopper([&]() { uc.stop(); });
        retireNow.store(true, std::memory_order_release);
        closer.join();
        stopper.join();

        stopWorkers.store(true, std::memory_order_release);
        for (auto &t : workers)
            t.join();
        gpu.join();

        assert(uc.drainRuns.load(std::memory_order_acquire) == 1u);
        assert(uc.cleanupRuns.load(std::memory_order_acquire) == 1u);
        assert(uc.drainFinished.load(std::memory_order_acquire));
        assert(uc.unmapBeforeDrain.load(std::memory_order_acquire) == 0u);
        assert(uc.sliceReleaseBeforeDrain.load(std::memory_order_acquire) == 0u);
        assert(uc.sliceReleased.load(std::memory_order_acquire));
        // Both rings MUST be fully retired before teardown returned!
        assert(uc.ringDone[0].load(std::memory_order_acquire) >= uc.ringSeq[0].load(std::memory_order_acquire));
        assert(uc.ringDone[1].load(std::memory_order_acquire) >= uc.ringSeq[1].load(std::memory_order_acquire));
    }
}

// P1-1 regression: concurrent clientClose() + stop() MUST serialize cleanupAllBosOnce()
// so stop() NEVER calls releaseVaSlice() before all detached BOs finish unmapping their
// SMMU PTEs (zero cross-client PTE corruption on recycled VA slice).
static void testP1_1ConcurrentCloseStopNoCrossClientPteCorruption()
{
    std::atomic<uint32_t> crossClientUnmaps{0u};
    for (int round = 0; round < 40; ++round) {
        std::mutex pteLock;
        uint64_t pteOwner[ModelUserClient::kMaxBos]{};
        std::atomic<uint32_t> sliceBusy{1u};

        ModelUserClient c1;
        c1.clientId = 1ULL;
        c1.pteLock = &pteLock;
        c1.pteOwner = pteOwner;
        c1.crossClientUnmaps = &crossClientUnmaps;
        c1.sliceBusy = &sliceBusy;
        c1.finalizeDelayUs = 400u;

        for (int i = 0; i < 12; ++i) {
            uint64_t h = 0ULL;
            uint32_t tok = 0u;
            assert(c1.boAlloc(h, tok) == 0);
            std::lock_guard<std::mutex> pl(pteLock);
            pteOwner[i] = c1.clientId;
        }

        // Client 2 waits until VA slice 1 is released, immediately claims it, and maps live PTEs.
        std::thread c2([&]() {
            while (sliceBusy.load(std::memory_order_acquire) != 0u)
                std::this_thread::yield();
            std::lock_guard<std::mutex> pl(pteLock);
            for (int i = 0; i < 12; ++i)
                pteOwner[i] = 2ULL; // new client owns these IOVAs now!
        });

        // Race clientClose() and stop() simultaneously!
        std::thread tClose([&]() { c1.clientClose(); });
        std::thread tStop([&]() { c1.stop(); });
        tClose.join();
        tStop.join();
        c2.join();

        assert(c1.drainRuns.load(std::memory_order_acquire) == 1u);
        assert(c1.cleanupRuns.load(std::memory_order_acquire) == 1u);
        // Verify Client 2's PTEs are 100% intact!
        std::lock_guard<std::mutex> pl(pteLock);
        for (int i = 0; i < 12; ++i)
            assert(pteOwner[i] == 2ULL);
    }
    assert(crossClientUnmaps.load(std::memory_order_acquire) == 0u);
}

static void testPr219DualRingFenceTrackerAndSlumberBypass()
{
    x1e_gpu::ClientFenceTracker tr{};
    // Slow compute submit on Ring 1 (fence 100), followed by fast submit on Ring 0 (fence 101).
    tr.recordSubmitOnRing(1u, 100ULL);
    tr.recordSubmitOnRing(0u, 101ULL);
    // Out-of-order smaller fences must not regress either ring.
    tr.recordSubmitOnRing(1u, 80ULL);
    tr.recordSubmitOnRing(0u, 90ULL);

    assert(tr.fenceToDrainOnRing(0u, true, false, false, false) == 101ULL);
    assert(tr.fenceToDrainOnRing(1u, true, false, false, false) == 100ULL);
    assert(tr.fenceToDrain(true, false, false, false) == 101ULL);

    // 32-bit wrap-around monotonicity check
    tr.reset();
    tr.recordSubmitOnRing(0u, 0xFFFFFFFFULL);
    tr.recordSubmitOnRing(0u, 0x100000002ULL);
    assert(tr.fenceToDrainOnRing(0u, true, false, false, false) == 0x100000002ULL);

    // Unsafe GPU states MUST bypass fence draining on BOTH rings.
    for (uint32_t r = 0u; r < 2u; ++r) {
        assert(tr.fenceToDrainOnRing(r, false, false, false, false) == 0ULL); // !ready
        assert(tr.fenceToDrainOnRing(r, true,  true,  false, false) == 0ULL); // poisoned
        assert(tr.fenceToDrainOnRing(r, true,  false, true,  false) == 0ULL); // systemSleep
        assert(tr.fenceToDrainOnRing(r, true,  false, false, true)  == 0ULL); // slumbering
    }
}

// ---------------------------------------------------------------------------
// Part 2: PR #224 Bounded Background Memory Release + Sleep / Slumber / Stop
// ---------------------------------------------------------------------------

using TestQueue = x1e_gpu::DeferredReleaseQueue<32u>;
static_assert(sizeof(TestQueue::Node) <= 320u, "compact deferred release node keeps kernel stack frames small");

// Heap-allocated fake thread_call_t so ASan/TSan immediately detects any UAF on cancel_wait vs free!
struct FakeThreadCallHandle {
    std::atomic<uint32_t> magic{0xC0DEC0DEu};
    std::atomic<uint32_t> cancelCalls{0u};
};

struct HostReleaseEnv {
    std::mutex              mtx;
    std::condition_variable cvBusy;
    std::condition_variable cvEnters;

    // Models XNU THREAD_CALL_OPTIONS_ONCE worker + heap-allocated thread_call_t handle
    std::mutex              wkMtx;
    std::condition_variable wkCv;
    bool                    wkScheduled = false;
    bool                    wkRunning = false;
    bool                    wkExit = false;
    std::atomic<FakeThreadCallHandle *> wkHandle{nullptr};
    std::thread             wkThread;

    // Test hooks & instrumentation
    std::atomic<bool>       gateWorker{false};
    std::mutex              gateMtx;
    std::condition_variable gateCv;
    std::atomic<uint32_t>   releaseDelayMs{0u};
    std::atomic<uint32_t>   cancelDelayUs{0u};
    std::atomic<uint32_t>   boundedTimeoutMs{5000u};
    std::atomic<bool>       failAlloc{false};
    std::atomic<uint64_t>   allocCount{0ULL};
    std::atomic<uint64_t>   freeCount{0ULL};
    std::atomic<uint64_t>   workerReleases{0ULL};
    std::atomic<uint64_t>   callerReleases{0ULL};
    std::atomic<uint64_t>   smmuMmioTouchesByWorker{0ULL};

    std::mutex              orderMtx;
    std::vector<uint64_t>   completedOrder;

    TestQueue               queue{};

    static bool &isWorkerThread()
    {
        static thread_local bool flag = false;
        return flag;
    }

    void startWorker()
    {
        wkHandle.store(new FakeThreadCallHandle{}, std::memory_order_release);
        wkExit = false;
        wkThread = std::thread([this]() {
            isWorkerThread() = true;
            for (;;) {
                {
                    std::unique_lock<std::mutex> lk(wkMtx);
                    wkCv.wait(lk, [&]() { return wkScheduled || wkExit; });
                    if (wkExit && !wkScheduled)
                        break;
                    wkScheduled = false;
                    wkRunning = true;
                }
                queue.drain(/*wait=*/false, *this);
                {
                    std::lock_guard<std::mutex> lk(wkMtx);
                    wkRunning = false;
                }
                wkCv.notify_all();
            }
        });
    }

    ~HostReleaseEnv()
    {
        if (wkThread.joinable()) {
            {
                std::lock_guard<std::mutex> lk(wkMtx);
                wkExit = true;
            }
            wkCv.notify_all();
            wkThread.join();
        }
        if (FakeThreadCallHandle *h = wkHandle.exchange(nullptr, std::memory_order_acq_rel))
            delete h;
    }

    bool lockReady() const { return true; }
    bool workerReady() const { return wkHandle.load(std::memory_order_acquire) != nullptr; }
    void lock() { mtx.lock(); }
    void unlock() { mtx.unlock(); }

    TestQueue::Node *allocNode()
    {
        if (failAlloc.load(std::memory_order_acquire))
            return nullptr;
        allocCount.fetch_add(1ULL, std::memory_order_relaxed);
        return new TestQueue::Node{};
    }
    void freeNode(TestQueue::Node *n)
    {
        if (n) {
            freeCount.fetch_add(1ULL, std::memory_order_relaxed);
            delete n;
        }
    }

    void releaseRefs(const uintptr_t *refs, uint32_t n)
    {
        const bool onWorker = isWorkerThread();
        if (onWorker && gateWorker.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lk(gateMtx);
            gateCv.wait(lk, [&]() { return !gateWorker.load(std::memory_order_acquire); });
        }
        const uint32_t delay = releaseDelayMs.load(std::memory_order_acquire);
        if (onWorker && delay > 0u)
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));

        for (uint32_t i = 0u; i < n; ++i) {
            auto *md = reinterpret_cast<FakeMd *>(refs[i] & ~uintptr_t(1u));
            if (md) {
                const uint64_t tag = md->bytes;
                md->complete();
                md->release();
                if (onWorker) {
                    workerReleases.fetch_add(1ULL, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> ol(orderMtx);
                    completedOrder.push_back(tag);
                } else {
                    callerReleases.fetch_add(1ULL, std::memory_order_relaxed);
                }
            }
        }
    }

    void scheduleWorker()
    {
        FakeThreadCallHandle *h = wkHandle.load(std::memory_order_acquire);
        assert(h != nullptr && h->magic.load(std::memory_order_acquire) == 0xC0DEC0DEu &&
               "UAF: scheduleWorker after worker freed!");
        {
            std::lock_guard<std::mutex> lk(wkMtx);
            wkScheduled = true;
        }
        wkCv.notify_one();
    }

    void cancelWaitWorker(bool freeCall)
    {
        FakeThreadCallHandle *h = freeCall
            ? wkHandle.exchange(nullptr, std::memory_order_acq_rel)
            : wkHandle.load(std::memory_order_acquire);
        if (!h)
            return;
        if (!freeCall) {
            const uint32_t cd = cancelDelayUs.load(std::memory_order_acquire);
            if (cd > 0u)
                std::this_thread::sleep_for(std::chrono::microseconds(cd));
        }
        // Dereference heap-allocated handle: ASan/TSan immediately traps any UAF vs delete!
        assert(h->magic.load(std::memory_order_acquire) == 0xC0DEC0DEu);
        h->cancelCalls.fetch_add(1u, std::memory_order_relaxed);
        {
            std::unique_lock<std::mutex> lk(wkMtx);
            wkScheduled = false;
            wkCv.wait(lk, [&]() { return !wkRunning; });
            if (freeCall) {
                wkExit = true;
                lk.unlock();
                wkCv.notify_all();
                if (wkThread.joinable())
                    wkThread.join();
            }
        }
        if (freeCall) {
            h->magic.store(0xDEADDEADu, std::memory_order_release);
            delete h;
        }
    }

    uint64_t makeBoundedDeadline() const
    {
        const auto nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            SteadyClock::now().time_since_epoch()).count();
        const uint64_t tmoNs = static_cast<uint64_t>(boundedTimeoutMs.load(std::memory_order_acquire)) * 1000000ULL;
        return static_cast<uint64_t>(nowNs) + tmoNs;
    }

    bool sleepBusy(bool bounded, uint64_t deadlineNs)
    {
        std::unique_lock<std::mutex> lk(mtx, std::adopt_lock);
        bool ok = true;
        if (!bounded) {
            cvBusy.wait(lk);
        } else {
            const auto dlTp = SteadyClock::time_point(std::chrono::nanoseconds(deadlineNs));
            if (SteadyClock::now() >= dlTp) {
                ok = false;
            } else {
                ok = (cvBusy.wait_until(lk, dlTp) != std::cv_status::timeout);
            }
        }
        lk.release();
        return ok;
    }
    void wakeupBusy() { cvBusy.notify_all(); }

    void sleepEnters()
    {
        std::unique_lock<std::mutex> lk(mtx, std::adopt_lock);
        cvEnters.wait(lk);
        lk.release();
    }
    void wakeupEnters() { cvEnters.notify_all(); }
};

static uintptr_t makeRef(uint64_t bytesTag, bool ro = false)
{
    auto *md = new FakeMd();
    md->bytes = bytesTag;
    return reinterpret_cast<uintptr_t>(md) | (ro ? uintptr_t(1u) : uintptr_t(0u));
}

static void testPr224ThresholdFifoAnd128MiBBackpressure()
{
    HostReleaseEnv env;
    env.startWorker();

    // 1. Small batch (< 1 MiB) MUST run synchronously on caller thread.
    {
        uintptr_t ref = makeRef(512ULL << 10, false);
        env.queue.submit(&ref, 1u, 512ULL << 10, env);
        assert(env.callerReleases.load() == 1ULL);
        assert(env.workerReleases.load() == 0ULL);
        auto st = env.queue.snapshotStats(env);
        assert(st.syncSmallFallbacks == 1ULL);
    }

    // 2. Large batches (>= 1 MiB) run asynchronously on worker in FIFO order.
    env.gateWorker.store(true, std::memory_order_release);
    for (uint64_t i = 1ULL; i <= 4ULL; ++i) {
        uintptr_t ref = makeRef(i, (i & 1ULL) != 0ULL);
        env.queue.submit(&ref, 1u, 32ULL << 20, env); // 4 * 32 MiB = 128 MiB exact cap!
    }
    {
        auto st = env.queue.snapshotStats(env);
        assert(st.queuedBytes == (128ULL << 20));
        assert(st.peakQueuedBytes == (128ULL << 20));
        assert(st.enqueuedNodes == 4ULL);
    }

    // 3. Backpressure overflow (> 128 MiB) MUST fall back synchronously to caller!
    {
        uintptr_t ref = makeRef(999ULL, false);
        env.queue.submit(&ref, 1u, 1ULL << 20, env);
        assert(env.callerReleases.load() == 2ULL);
        auto st = env.queue.snapshotStats(env);
        assert(st.syncCapFallbacks == 1ULL);
        assert(st.queuedBytes == (128ULL << 20));
    }

    // 4. Overflow-safe arithmetic: UINT64_MAX - 1024 must NOT wrap around <= 128 MiB!
    {
        uintptr_t ref = makeRef(1000ULL, false);
        env.queue.submit(&ref, 1u, UINT64_MAX - 1024ULL, env);
        assert(env.callerReleases.load() == 3ULL);
        auto st = env.queue.snapshotStats(env);
        assert(st.syncCapFallbacks == 2ULL);
    }

    // 5. Release worker gate and let background worker finish all 4 nodes in strict FIFO order.
    {
        std::lock_guard<std::mutex> lk(env.gateMtx);
        env.gateWorker.store(false, std::memory_order_release);
    }
    env.gateCv.notify_all();
    {
        auto dl = SteadyClock::now() + std::chrono::seconds(2);
        while (env.workerReleases.load(std::memory_order_acquire) < 4ULL && SteadyClock::now() < dl)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    env.queue.drain(/*wait=*/true, env);

    auto st = env.queue.snapshotStats(env);
    assert(st.queuedBytes == 0ULL && st.busy == 0u && st.completedNodes == 4ULL);
    assert(env.workerReleases.load() == 4ULL);
    {
        std::lock_guard<std::mutex> ol(env.orderMtx);
        assert(env.completedOrder.size() == 4u);
        assert(env.completedOrder[0] == 1ULL && env.completedOrder[1] == 2ULL &&
               env.completedOrder[2] == 3ULL && env.completedOrder[3] == 4ULL);
    }
    assert(env.allocCount.load() == env.freeCount.load());
    env.queue.pauseAndDrain(/*isShutdown=*/true, env);
}

static void testPr224SleepPauseOver100msAndResume()
{
    HostReleaseEnv env;
    env.startWorker();
    // Simulate a slow 160 ms unwire (exceeds upstream PR #224's broken 100 ms timeout!).
    env.releaseDelayMs.store(160u, std::memory_order_release);

    uintptr_t ref = makeRef(42ULL);
    env.queue.submit(&ref, 1u, 16ULL << 20, env);
    // Give worker a moment to pick up the node and start sleeping 160 ms.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Concurrently hammer producers while system sleep pauses & drains.
    std::atomic<bool> stopProd{false};
    std::vector<std::thread> prods;
    for (int p = 0; p < 4; ++p) {
        prods.emplace_back([&]() {
            while (!stopProd.load(std::memory_order_acquire)) {
                uintptr_t r = makeRef(77ULL);
                env.queue.submit(&r, 1u, 4ULL << 20, env);
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
        });
    }

    auto t0 = SteadyClock::now();
    env.queue.pauseAndDrain(/*isShutdown=*/false, env);
    auto dtMs = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t0).count();
    // MUST wait the full >100 ms until worker finishes, never returning early!
    assert(dtMs >= 110);

    // While paused, worker must be 100% idle and queue 100% empty even while producers keep firing!
    {
        auto st = env.queue.snapshotStats(env);
        assert(st.paused && !st.shutdown);
        assert(st.queuedBytes == 0ULL && st.busy == 0u);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    {
        std::lock_guard<std::mutex> lk(env.wkMtx);
        assert(!env.wkRunning && !env.wkScheduled);
    }
    stopProd.store(true, std::memory_order_release);
    for (auto &t : prods)
        t.join();

    // Resume and verify async offload works again!
    env.releaseDelayMs.store(0u, std::memory_order_release);
    env.queue.resume(env);
    const uint64_t beforeWk = env.workerReleases.load(std::memory_order_acquire);
    uintptr_t afterRef = makeRef(88ULL);
    env.queue.submit(&afterRef, 1u, 8ULL << 20, env);
    {
        auto dl = SteadyClock::now() + std::chrono::seconds(2);
        while (env.workerReleases.load(std::memory_order_acquire) < beforeWk + 1ULL && SteadyClock::now() < dl)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    env.queue.drain(/*wait=*/true, env);
    assert(env.workerReleases.load(std::memory_order_acquire) == beforeWk + 1ULL);
    assert(env.allocCount.load() == env.freeCount.load());
    env.queue.pauseAndDrain(/*isShutdown=*/true, env);
}

static void testPr224PostTlbiWorkerZeroMmioAndLockFree()
{
    HostReleaseEnv env;
    env.startWorker();

    std::mutex ptLock;
    x1e_gpu::TlbBatchQueue<FakeMd> tlbBatch{};
    x1e_gpu::TlbBatchQueue<FakeMd>::Entry scratch[32]{};
    uint64_t tlbiSyncCount = 0ULL;

    for (uint32_t i = 0u; i < 4u; ++i) {
        auto *md = new FakeMd();
        md->bytes = 4ULL << 20;
        uintptr_t drained[32]{};
        uint32_t drainedN = 0u;
        uint64_t drainedBytes = 0ULL;
        {
            std::lock_guard<std::mutex> lk(ptLock);
            assert(tlbBatch.push(0x40000000ULL + (uint64_t(i) << 22), 4ULL << 20, md, (i & 1u) != 0u));
            drainedN = tlbBatch.drain(scratch, 32u, nullptr);
            ++tlbiSyncCount; // SMMU CB0 TLBI completes strictly BEFORE handing refs to DeferredReleaseQueue
            for (uint32_t k = 0u; k < drainedN; ++k) {
                if (scratch[k].md)
                    drainedBytes += scratch[k].bytes;
                drained[k] = reinterpret_cast<uintptr_t>(scratch[k].md) |
                             (scratch[k].readOnly ? uintptr_t(1u) : uintptr_t(0u));
                scratch[k] = x1e_gpu::TlbBatchQueue<FakeMd>::Entry{};
            }
        }
        assert(drainedN == 1u && drainedBytes == (4ULL << 20));
        env.queue.submit(drained, drainedN, drainedBytes, env);
    }

    env.queue.drain(/*wait=*/true, env);
    assert(tlbiSyncCount == 4ULL);
    assert(env.smmuMmioTouchesByWorker.load() == 0ULL);
    assert(env.workerReleases.load() + env.callerReleases.load() == 4ULL);
    assert(env.allocCount.load() == env.freeCount.load());
    env.queue.pauseAndDrain(/*isShutdown=*/true, env);
}

static void testPr224ConcurrentChurnDrainAndStopShutdown()
{
    HostReleaseEnv env;
    env.startWorker();

    std::atomic<bool> stopProds{false};
    std::atomic<uint64_t> totalSubmitted{0ULL};
    std::vector<std::thread> prods;
    for (int p = 0; p < 8; ++p) {
        prods.emplace_back([&, p]() {
            uint64_t seq = 0ULL;
            while (!stopProds.load(std::memory_order_acquire)) {
                const uint64_t sz = ((seq++ + static_cast<uint64_t>(p)) % 3ULL == 0ULL)
                                        ? (256ULL << 10)
                                        : (2ULL << 20);
                uintptr_t r = makeRef(sz);
                totalSubmitted.fetch_add(1ULL, std::memory_order_relaxed);
                env.queue.submit(&r, 1u, sz, env);
            }
        });
    }

    // Concurrent clientClose() drain(true) calls must complete without livelock!
    for (int c = 0; c < 10; ++c) {
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        env.queue.drain(/*wait=*/true, env);
    }

    // Race driver stop() shutdown() right while all 8 producers are hammering!
    env.queue.pauseAndDrain(/*isShutdown=*/true, env);
    stopProds.store(true, std::memory_order_release);
    for (auto &t : prods)
        t.join();

    auto st = env.queue.snapshotStats(env);
    assert(st.paused && st.shutdown);
    assert(st.queuedBytes == 0ULL && st.busy == 0u);
    assert(env.allocCount.load() == env.freeCount.load());
    // Every single FakeMd submitted MUST have been released exactly once!
    const uint64_t totalReleased = env.workerReleases.load() + env.callerReleases.load();
    assert(totalReleased == totalSubmitted.load());
}

// P0-1 regression: concurrent S2Idle pauseAndDrain(false) vs teardown pauseAndDrain(true)
// MUST NEVER UAF gReleaseCall even with wide cancelWait latency.
static void testP0_1PauseVsShutdownNoUaf()
{
    for (int round = 0; round < 30; ++round) {
        HostReleaseEnv env;
        env.startWorker();
        env.cancelDelayUs.store(1500u, std::memory_order_release);

        std::atomic<bool> stopProds{false};
        std::atomic<uint64_t> submitted{0ULL};
        std::thread prod([&]() {
            while (!stopProds.load(std::memory_order_acquire)) {
                uintptr_t r = makeRef(2ULL << 20);
                submitted.fetch_add(1ULL, std::memory_order_relaxed);
                env.queue.submit(&r, 1u, 2ULL << 20, env);
            }
        });

        std::this_thread::sleep_for(std::chrono::microseconds(300));
        // Race S2Idle sleep pause against driver stop() shutdown!
        std::thread tPause([&]() { env.queue.pauseAndDrain(/*isShutdown=*/false, env); });
        std::thread tShutdown([&]() {
            if (round & 1)
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            env.queue.pauseAndDrain(/*isShutdown=*/true, env);
        });
        tPause.join();
        tShutdown.join();

        stopProds.store(true, std::memory_order_release);
        prod.join();

        auto st = env.queue.snapshotStats(env);
        assert(st.paused && st.shutdown && st.queuedBytes == 0ULL && st.busy == 0u);
        assert(env.allocCount.load() == env.freeCount.load());
        assert(env.workerReleases.load() + env.callerReleases.load() == submitted.load());
    }
}

// P1-2 regression: drain(wait=true) under continuous cross-client churn with realistic 6 ms
// unwire latency MUST exit immediately once targetSeq completes (zero livelock), and
// absolute bounded deadline MUST NOT reset on unrelated wakeups.
static void testP1_2DrainNoLivelockUnderContinuousCrossClientChurn()
{
    // Part A: Continuous cross-client churn (6 ms per node) — Client A's drain(true) must exit
    // right after its snapshot seq finishes (~12 ms), NOT livelock past 150 ms!
    {
        HostReleaseEnv env;
        env.startWorker();
        env.releaseDelayMs.store(6u, std::memory_order_release);
        env.boundedTimeoutMs.store(200u, std::memory_order_release);

        // Client A submits 2 batches of 4 MiB each.
        uintptr_t a1 = makeRef(1ULL);
        uintptr_t a2 = makeRef(2ULL);
        env.queue.submit(&a1, 1u, 4ULL << 20, env);
        env.queue.submit(&a2, 1u, 4ULL << 20, env);

        // Client B continuously churns 4 MiB batches every 2 ms so head is NEVER empty.
        std::atomic<bool> stopChurn{false};
        std::atomic<uint64_t> totalSub{2ULL};
        std::thread churner([&]() {
            while (!stopChurn.load(std::memory_order_acquire)) {
                uintptr_t b = makeRef(99ULL);
                totalSub.fetch_add(1ULL, std::memory_order_relaxed);
                env.queue.submit(&b, 1u, 4ULL << 20, env);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });

        auto t0 = SteadyClock::now();
        env.queue.drain(/*wait=*/true, env);
        auto dtMs = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t0).count();

        // Must finish promptly after seq <= 2 completes (well below 120 ms, never livelocking!).
        assert(dtMs < 120);
        {
            std::lock_guard<std::mutex> lk(env.mtx);
            assert(!env.queue.hasActiveAtOrBefore(2ULL));
        }

        stopChurn.store(true, std::memory_order_release);
        churner.join();
        env.queue.pauseAndDrain(/*isShutdown=*/true, env);
        assert(env.allocCount.load() == env.freeCount.load());
        assert(env.workerReleases.load() + env.callerReleases.load() == totalSub.load());
    }

    // Part B: Absolute deadline MUST NOT reset when unrelated cvBusy wakeups fire every 20 ms.
    {
        HostReleaseEnv env;
        env.startWorker();
        env.releaseDelayMs.store(260u, std::memory_order_release);
        env.boundedTimeoutMs.store(120u, std::memory_order_release);

        uintptr_t slow = makeRef(55ULL);
        env.queue.submit(&slow, 1u, 8ULL << 20, env);
        // Wait until worker has popped the node and started its 260 ms release.
        {
            auto dl = SteadyClock::now() + std::chrono::seconds(1);
            while (env.queue.snapshotStats(env).busy == 0u && SteadyClock::now() < dl)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        std::atomic<bool> stopWaker{false};
        std::thread spuriousWaker([&]() {
            while (!stopWaker.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                env.wakeupBusy();
            }
        });

        auto t0 = SteadyClock::now();
        env.queue.drain(/*wait=*/true, env);
        auto dtMs = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t0).count();
        // Should time out near the 120 ms absolute deadline, well before the 260 ms stall ends!
        assert(dtMs >= 100 && dtMs < 220);

        stopWaker.store(true, std::memory_order_release);
        spuriousWaker.join();
        env.queue.pauseAndDrain(/*isShutdown=*/true, env);
        assert(env.allocCount.load() == env.freeCount.load());
    }
}

static void testSourceLevelHardeningContracts()
{
    const std::string svcSrc   = readSiblingFile("X1EAdrenoService.cpp");
    const std::string cpSrc    = readSiblingFile("X1EAdrenoCp.cpp");
    const std::string cpHdr    = readSiblingFile("X1EAdrenoCp.h");
    const std::string probeSrc = readSiblingFile("X1EAdrenoProbe.cpp");

    // PR #219 contracts:
    // 1. Default user-client locking disabled in start()
    assert(svcSrc.find("kIOUserClientDefaultLockingKey, kOSBooleanFalse") != std::string::npos);
    assert(svcSrc.find("kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanFalse") != std::string::npos);
    assert(svcSrc.find("kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanFalse") != std::string::npos);

    // 2. clientMemoryForType MUST be protected by IORWLockRead(fGate) + fClosing check (fixes upstream UAF!)
    const size_t cmtPos = svcSrc.find("IOReturn NativeAdrenoUserClient::clientMemoryForType(");
    const size_t cmtEnd = svcSrc.find("IOReturn NativeAdrenoUserClient::externalMethod(", cmtPos);
    assert(cmtPos != std::string::npos && cmtEnd != std::string::npos);
    const std::string cmtBody = svcSrc.substr(cmtPos, cmtEnd - cmtPos);
    assert(cmtBody.find("IORWLockRead(fGate);") != std::string::npos);
    assert(cmtBody.find("if (fClosing)") != std::string::npos);
    assert(cmtBody.find("IORWLockUnlock(fGate);") != std::string::npos);

    // 3. findBoByTokenLocked MUST reject pendingFree BOs
    const size_t fbtPos = svcSrc.find("NativeAdrenoUserClient::findBoByTokenLocked(");
    assert(fbtPos != std::string::npos && fbtPos < cmtPos);
    const std::string fbtBody = svcSrc.substr(fbtPos, cmtPos - fbtPos);
    assert(fbtBody.find("!fBos[i].pendingFree") != std::string::npos);

    // 4. NativeAdrenoUserClient::stop() MUST serialize both drainFencesOnce() and cleanupAllBosOnce()
    //    before releaseVaSlice(), and MUST NOT free fBos/fLock (deferred to free()).
    const size_t stopPos = svcSrc.find("void NativeAdrenoUserClient::stop(");
    const size_t relPos  = svcSrc.find("void NativeAdrenoUserClient::releaseClientStorage(", stopPos);
    assert(stopPos != std::string::npos && relPos != std::string::npos);
    const std::string stopBody = svcSrc.substr(stopPos, relPos - stopPos);
    assert(stopBody.find("beginClosing();") != std::string::npos);
    assert(stopBody.find("drainFencesOnce();") != std::string::npos);
    assert(stopBody.find("cleanupAllBosOnce();") != std::string::npos);
    assert(stopBody.find("cleanupAllBosOnce();") < stopBody.find("releaseVaSlice();"));
    assert(stopBody.find("releaseClientStorage();") == std::string::npos);

    // 5. NativeAdrenoUserClient::free() MUST free fGate and call releaseClientStorage()
    const size_t freePos = svcSrc.find("void NativeAdrenoUserClient::free()");
    const size_t nucPos  = svcSrc.find("NativeAdrenoGpuPublished::newUserClient(", freePos);
    assert(freePos != std::string::npos && nucPos != std::string::npos);
    const std::string freeBody = svcSrc.substr(freePos, nucPos - freePos);
    assert(freeBody.find("releaseClientStorage();") != std::string::npos);
    assert(freeBody.find("IORWLockFree(fGate);") != std::string::npos);

    // 6. WaitFence bypasses fGate; Submit drops fGate across pre-submit waitFence and records per-ring fence
    assert(svcSrc.find("if (selector == NativeAdrenoMethodWaitFence)") != std::string::npos);
    assert(svcSrc.find("fFenceTracker.recordSubmitOnRing(ringIdx, fence);") != std::string::npos);
    const size_t wfPos = svcSrc.find("if (waitFence) {");
    assert(wfPos != std::string::npos);
    const std::string wfWin = svcSrc.substr(wfPos, 450);
    assert(wfWin.find("IORWLockUnlock(fGate);") != std::string::npos);
    assert(wfWin.find("IORWLockRead(fGate);") != std::string::npos);
    assert(wfWin.find("if (fClosing)") != std::string::npos);

    // PR #224 contracts:
    // 7. Flush signature supports async (now=false) and sync (now=true), plus shutdown & drain hooks
    assert(cpHdr.find("x1eGpuFlushPendingTlb(bool now = true);") != std::string::npos);
    assert(cpHdr.find("x1eGpuShutdownReleaseQueue();") != std::string::npos);
    assert(cpHdr.find("x1eGpuShouldDrainOnClientClose();") != std::string::npos);
    assert(svcSrc.find("x1eGpuFlushPendingTlb(false);") != std::string::npos);
    assert(svcSrc.find("x1eGpuFlushPendingTlb(true);") != std::string::npos);
    assert(svcSrc.find("x1eGpuShutdownReleaseQueue();") != std::string::npos);
    assert(probeSrc.find("void X1EAdrenoProbe::stop(") != std::string::npos);
    assert(probeSrc.find("x1eGpuShutdownReleaseQueue();") != std::string::npos);

    // 8. System sleep MUST pause & drain release queue before GX collapse, and resume on wake
    const size_t prepPos = cpSrc.find("void x1eGpuPrepareForSystemSleep()");
    const size_t resPos  = cpSrc.find("void x1eGpuResumeFromSystemSleep()", prepPos);
    assert(prepPos != std::string::npos && resPos != std::string::npos);
    const std::string prepBody = cpSrc.substr(prepPos, resPos - prepPos);
    const std::string resBody  = cpSrc.substr(resPos);
    assert(prepBody.find("pauseReleaseQueue(/*isShutdown=*/false);") != std::string::npos);
    assert(prepBody.find("x1eGpuFlushPendingTlb(true);") != std::string::npos);
    assert(resBody.find("resumeReleaseQueue();") != std::string::npos);

    // 9. waitFenceImpl timeout diagnostics & recovery MUST guard against Slumber / SystemSleep / GX-power-off under gCp.lock
    const size_t wfiPos = cpSrc.find("static IOReturn waitFenceImpl(");
    const size_t lsfPos = cpSrc.find("uint64_t x1eGpuLastSubmittedFence()", wfiPos);
    assert(wfiPos != std::string::npos && lsfPos != std::string::npos);
    const std::string wfiBody = cpSrc.substr(wfiPos, lsfPos - wfiPos);
    size_t g1 = wfiBody.find("x1eGmuIsGxPowered()");
    assert(g1 != std::string::npos);
    size_t g2 = wfiBody.find("x1eGmuIsGxPowered()", g1 + 10u);
    assert(g2 != std::string::npos);
    size_t g3 = wfiBody.find("x1eGmuIsGxPowered()", g2 + 10u);
    assert(g3 != std::string::npos);
    size_t g4 = wfiBody.find("x1eGmuIsGxPowered()", g3 + 10u);
    assert(g4 != std::string::npos && "both diagnostic logs and recovery blocks must guard GX power under gCp.lock!");
}

} // namespace

int main()
{
    testPr219WaitFenceDoesNotBlockMapMemory();
    testPr219PendingFreeTokenRejected();
    testPr219PreSubmitWaitDoesNotBlockClose();
    testPr219ConcurrentCloseStopAndDualRingDrain();
    testP1_1ConcurrentCloseStopNoCrossClientPteCorruption();
    testPr219DualRingFenceTrackerAndSlumberBypass();

    testPr224ThresholdFifoAnd128MiBBackpressure();
    testPr224SleepPauseOver100msAndResume();
    testPr224PostTlbiWorkerZeroMmioAndLockFree();
    testPr224ConcurrentChurnDrainAndStopShutdown();
    testP0_1PauseVsShutdownNoUaf();
    testP1_2DrainNoLivelockUnderContinuousCrossClientChurn();

    testSourceLevelHardeningContracts();

    std::printf("test_gpu_pr219_224: ALL PASSED\n");
    return 0;
}
