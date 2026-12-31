// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGpuDeferredRelease.h: Clean-room bounded asynchronous memory release queue
// (PR #224 hardened for bare-metal X1E S2Idle / Slumber / teardown),
// per-client close-drain coordinator (PR #219 hardened for concurrent clientClose/stop),
// and lock-free per-ring client fence tracker.
// Compiles cleanly in both XNU kernel kexts (-mkernel -mgeneral-regs-only) and
// host C++17 ASan/UBSan/TSan unit tests.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace x1e_gpu {

// Bounded FIFO background release queue for post-TLBI IOMemoryDescriptor unwiring.
// Invariant: callers MUST complete SMMU CB0 TLB invalidation BEFORE handing descriptor refs
// to this queue. The background worker NEVER touches SMMU/GPU MMIO and NEVER acquires
// gCp.lock or gCp.ptLock.
template <uint32_t kMaxBatchEntries>
struct DeferredReleaseQueue {
    static constexpr uint64_t kMinAsyncBytes  = 1ULL << 20;   // 1 MiB threshold
    static constexpr uint64_t kMaxQueuedBytes = 128ULL << 20; // 128 MiB backpressure cap

    struct Node {
        Node     *next = nullptr;
        uint64_t  seq = 0ULL;
        uint64_t  bytes = 0ULL;
        uint32_t  count = 0u;
        uintptr_t refs[kMaxBatchEntries]{};
    };

    struct Stats {
        uint64_t queuedBytes = 0ULL;
        uint64_t peakQueuedBytes = 0ULL;
        uint64_t enqueuedNodes = 0ULL;
        uint64_t enqueuedBytes = 0ULL;
        uint64_t completedNodes = 0ULL;
        uint64_t syncSmallFallbacks = 0ULL;
        uint64_t syncCapFallbacks = 0ULL;
        uint64_t syncPausedFallbacks = 0ULL;
        uint64_t syncAllocFallbacks = 0ULL;
        uint32_t busy = 0u;
        bool     paused = false;
        bool     shutdown = false;
    };

    struct InFlight {
        uint64_t  seq = 0ULL;
        InFlight *next = nullptr;
    };

    Node             *head = nullptr;
    Node             *tail = nullptr;
    InFlight         *inFlightHead = nullptr;
    uint64_t          queuedBytes = 0ULL;
    uint64_t          peakQueuedBytes = 0ULL;
    uint64_t          nextSeq = 0ULL;
    uint64_t          enqueuedNodes = 0ULL;
    uint64_t          enqueuedBytes = 0ULL;
    uint64_t          completedNodes = 0ULL;
    volatile uint64_t syncSmallFallbacks = 0ULL;
    volatile uint64_t syncCapFallbacks = 0ULL;
    volatile uint64_t syncPausedFallbacks = 0ULL;
    volatile uint64_t syncAllocFallbacks = 0ULL;
    uint32_t          busy = 0u;
    uint32_t          waiters = 0u;
    uint32_t          entersInFlight = 0u;
    uint32_t          cancelsInFlight = 0u;
    bool              paused = false;
    bool              shutdown = false;
    volatile uint32_t pausedFast = 0u;

    bool hasActiveAtOrBefore(uint64_t targetSeq) const
    {
        for (const InFlight *cur = inFlightHead; cur != nullptr; cur = cur->next) {
            if (cur->seq <= targetSeq)
                return true;
        }
        return false;
    }

    void unlinkInFlight(InFlight *entry)
    {
        InFlight **pp = &inFlightHead;
        while (*pp) {
            if (*pp == entry) {
                *pp = entry->next;
                entry->next = nullptr;
                return;
            }
            pp = &(*pp)->next;
        }
    }

    template <typename Ops>
    void submit(const uintptr_t *refs, uint32_t count, uint64_t bytes, Ops &ops)
    {
        if (!refs || count == 0u)
            return;
        if (count > kMaxBatchEntries) {
            ops.releaseRefs(refs, count);
            return;
        }
        if (bytes < kMinAsyncBytes) {
            __atomic_add_fetch(&syncSmallFallbacks, 1ULL, __ATOMIC_RELAXED);
            ops.releaseRefs(refs, count);
            return;
        }
        if (!ops.workerReady() || __atomic_load_n(&pausedFast, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_add_fetch(&syncPausedFallbacks, 1ULL, __ATOMIC_RELAXED);
            ops.releaseRefs(refs, count);
            return;
        }
        if (bytes > kMaxQueuedBytes) {
            __atomic_add_fetch(&syncCapFallbacks, 1ULL, __ATOMIC_RELAXED);
            ops.releaseRefs(refs, count);
            return;
        }

        Node *node = ops.allocNode();
        if (!node) {
            __atomic_add_fetch(&syncAllocFallbacks, 1ULL, __ATOMIC_RELAXED);
            ops.releaseRefs(refs, count);
            return;
        }
        node->next  = nullptr;
        node->seq   = 0ULL;
        node->bytes = bytes;
        node->count = count;
        for (uint32_t i = 0u; i < count; ++i)
            node->refs[i] = refs[i];

        bool queued = false;
        bool wasPaused = false;
        ops.lock();
        if (paused || shutdown || !ops.workerReady()) {
            wasPaused = true;
        } else if (queuedBytes <= kMaxQueuedBytes - bytes) {
            node->seq = ++nextSeq;
            if (tail)
                tail->next = node;
            else
                head = node;
            tail = node;
            queuedBytes += bytes;
            if (queuedBytes > peakQueuedBytes)
                peakQueuedBytes = queuedBytes;
            ++enqueuedNodes;
            enqueuedBytes += bytes;
            ++entersInFlight;
            queued = true;
        }
        ops.unlock();

        if (queued) {
            ops.scheduleWorker();
            ops.lock();
            if (--entersInFlight == 0u)
                ops.wakeupEnters();
            ops.unlock();
            return;
        }

        ops.freeNode(node);
        if (wasPaused)
            __atomic_add_fetch(&syncPausedFallbacks, 1ULL, __ATOMIC_RELAXED);
        else
            __atomic_add_fetch(&syncCapFallbacks, 1ULL, __ATOMIC_RELAXED);
        ops.releaseRefs(refs, count);
    }

    // Drains queued batches. When wait == true:
    //   - Under pause/shutdown (drainAll), empties the entire queue and waits unconditionally
    //     for busy == 0 so sleep/teardown never proceeds while unwiring is still in flight.
    //   - Under normal runtime (e.g. clientClose), drains FIFO nodes up to the entry snapshot
    //     sequence and waits ONLY for in-flight nodes with seq <= targetSeq (never livelocking
    //     on newer cross-client churn) with a single absolute bounded deadline.
    template <typename Ops>
    void drain(bool wait, Ops &ops)
    {
        if (!ops.lockReady())
            return;
        const uint64_t boundedDeadline = wait ? ops.makeBoundedDeadline() : 0ULL;
        ops.lock();
        const uint64_t targetSeq = nextSeq;
        for (;;) {
            const bool drainAll = paused || shutdown;
            while (head && (drainAll || !wait || head->seq <= targetSeq)) {
                Node *node = head;
                head = node->next;
                if (!head)
                    tail = nullptr;
                InFlight active{ node->seq, inFlightHead };
                inFlightHead = &active;
                ++busy;
                ops.unlock();

                const uint64_t b = node->bytes;
                ops.releaseRefs(node->refs, node->count);
                ops.freeNode(node);

                ops.lock();
                unlinkInFlight(&active);
                queuedBytes = (queuedBytes >= b) ? (queuedBytes - b) : 0ULL;
                ++completedNodes;
                const bool wake = (--busy == 0u) || (waiters > 0u);
                if (wake)
                    ops.wakeupBusy();
            }
            if (!wait)
                break;
            const bool needWait = (paused || shutdown)
                ? (busy > 0u)
                : hasActiveAtOrBefore(targetSeq);
            if (!needWait)
                break;
            ++waiters;
            const bool ok = ops.sleepBusy(/*bounded=*/!(paused || shutdown), boundedDeadline);
            --waiters;
            if (!ok)
                break;
        }
        ops.unlock();
    }

    // Pauses new async enqueues, waits for any in-flight scheduleWorker() (and on shutdown,
    // any in-flight cancelWaitWorker(false)) to finish, synchronously drains all queued and
    // in-flight batches, and cancels/joins the worker without UAF.
    template <typename Ops>
    void pauseAndDrain(bool isShutdown, Ops &ops)
    {
        if (!ops.lockReady())
            return;
        ops.lock();
        paused = true;
        if (isShutdown)
            shutdown = true;
        __atomic_store_n(&pausedFast, 1u, __ATOMIC_RELEASE);
        while (entersInFlight > 0u || (isShutdown && cancelsInFlight > 0u))
            ops.sleepEnters();
        ops.unlock();

        drain(/*wait=*/true, ops);

        if (!isShutdown) {
            ops.lock();
            if (shutdown) {
                ops.unlock();
                return;
            }
            ++cancelsInFlight;
            ops.unlock();
            ops.cancelWaitWorker(/*freeCall=*/false);
            ops.lock();
            if (--cancelsInFlight == 0u)
                ops.wakeupEnters();
            ops.unlock();
            return;
        }

        ops.cancelWaitWorker(/*freeCall=*/true);
    }

    template <typename Ops>
    void resume(Ops &ops)
    {
        if (!ops.lockReady())
            return;
        ops.lock();
        if (!shutdown) {
            paused = false;
            __atomic_store_n(&pausedFast, 0u, __ATOMIC_RELEASE);
        }
        ops.unlock();
    }

    template <typename Ops>
    Stats snapshotStats(Ops &ops)
    {
        Stats s{};
        if (!ops.lockReady())
            return s;
        ops.lock();
        s.queuedBytes     = queuedBytes;
        s.peakQueuedBytes = peakQueuedBytes;
        s.enqueuedNodes   = enqueuedNodes;
        s.enqueuedBytes   = enqueuedBytes;
        s.completedNodes  = completedNodes;
        s.busy            = busy;
        s.paused          = paused;
        s.shutdown        = shutdown;
        ops.unlock();
        s.syncSmallFallbacks  = __atomic_load_n(&syncSmallFallbacks, __ATOMIC_RELAXED);
        s.syncCapFallbacks    = __atomic_load_n(&syncCapFallbacks, __ATOMIC_RELAXED);
        s.syncPausedFallbacks = __atomic_load_n(&syncPausedFallbacks, __ATOMIC_RELAXED);
        s.syncAllocFallbacks  = __atomic_load_n(&syncAllocFallbacks, __ATOMIC_RELAXED);
        return s;
    }
};

// Coordinates one-shot fence draining and BO cleanup across concurrent clientClose() and stop()
// without holding the user-client RW gate across GPU waits.
struct ClientCloseDrainState {
    static constexpr uint32_t kOpen     = 0u;
    static constexpr uint32_t kDraining = 1u;
    static constexpr uint32_t kDrained  = 2u;

    uint32_t phase = kOpen;

    // Calls drainFn() exactly once; any concurrent caller sleeps until drainFn() completes.
    template <typename LockFn, typename UnlockFn, typename SleepFn, typename WakeFn, typename DrainFn>
    void runOnce(LockFn lockFn, UnlockFn unlockFn, SleepFn sleepFn, WakeFn wakeFn, DrainFn drainFn)
    {
        lockFn();
        if (phase == kDrained) {
            unlockFn();
            return;
        }
        if (phase == kDraining) {
            while (phase != kDrained)
                sleepFn(&phase);
            unlockFn();
            return;
        }
        phase = kDraining;
        unlockFn();

        drainFn();

        lockFn();
        phase = kDrained;
        wakeFn(&phase);
        unlockFn();
    }
};

// Lock-free per-client highest submitted fence tracker (per-ring) for safe clientClose() drain.
struct ClientFenceTracker {
    volatile uint64_t lastSubmitted = 0ULL;
    volatile uint64_t lastSubmittedRing[2] = { 0ULL, 0ULL };

    void reset()
    {
        __atomic_store_n(&lastSubmitted, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&lastSubmittedRing[0], 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&lastSubmittedRing[1], 0ULL, __ATOMIC_RELEASE);
    }

    static inline void updateMax(volatile uint64_t *slot, uint64_t fence)
    {
        if (!fence)
            return;
        uint64_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
        while ((!cur ||
                static_cast<int32_t>(static_cast<uint32_t>(fence) - static_cast<uint32_t>(cur)) > 0) &&
               !__atomic_compare_exchange_n(slot, &cur, fence, true,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        }
    }

    void recordSubmitOnRing(uint32_t ring, uint64_t fence)
    {
        if (!fence)
            return;
        updateMax(&lastSubmittedRing[ring ? 1u : 0u], fence);
        updateMax(&lastSubmitted, fence);
    }

    void recordSubmit(uint64_t fence)
    {
        recordSubmitOnRing(0u, fence);
    }

    uint64_t fenceToDrainOnRing(uint32_t ring, bool gpuReady, bool poisoned,
                                bool systemSleepBlocked, bool slumbering) const
    {
        if (!gpuReady || poisoned || systemSleepBlocked || slumbering)
            return 0ULL;
        return __atomic_load_n(&lastSubmittedRing[ring ? 1u : 0u], __ATOMIC_ACQUIRE);
    }

    uint64_t fenceToDrain(bool gpuReady, bool poisoned,
                          bool systemSleepBlocked, bool slumbering) const
    {
        if (!gpuReady || poisoned || systemSleepBlocked || slumbering)
            return 0ULL;
        return __atomic_load_n(&lastSubmitted, __ATOMIC_ACQUIRE);
    }
};

} // namespace x1e_gpu
