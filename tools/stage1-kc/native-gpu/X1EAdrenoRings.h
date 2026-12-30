/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAdrenoRings.h: Qualcomm X1E80100 Adreno X1-85 (A740/0x43050c01) 4-ring
 * GpuRings implementation with PM4 Type7 submission, Level-1 preemption state
 * machine, and per-ring GPU time accounting.
 *
 * Designed to compile identically in XNU kernel (Snapdragon-Hackintosh) and in
 * TurnipMetal-X1E host tests (GPU_HOST_TEST) via X1ERingsOps hardware callbacks.
 */
#ifndef X1E_ADRENO_RINGS_H
#define X1E_ADRENO_RINGS_H

#include "GpuHardware.h"
#include <stdint.h>
#include <string.h>

namespace x1e_turnip {

static constexpr uint32_t kRingBytes              = 0x8000u;    /* 32 KiB per ring */
static constexpr uint32_t kRingDwords             = kRingBytes / 4u;
static constexpr uint32_t kRingCntl               = 0x020Cu;    /* 32 KiB, block=32 */
static constexpr uint32_t kPreemptRecordBytes     = 0x418000u;  /* 4192 KiB L1 record */
static constexpr uint32_t kPreemptRecordMagic     = 0xAE399D6Eu;
static constexpr uint32_t kSmmuInfoMagic          = 0x241350D5u;
static constexpr uint32_t kYieldReserveDwords     = 16u;

static constexpr uint64_t kFairAheadNs            = 4000000ULL; /* 4 ms fair time slice */
static constexpr uint32_t kPreemptNudge1Us        = 10000u;     /* 10 ms */
static constexpr uint32_t kPreemptNudge2Us        = 50000u;     /* 50 ms */
static constexpr uint32_t kPreemptSwitchTimeoutUs = 1000000u;   /* 1 s */

static inline uint32_t oddParity(uint32_t x)
{
    uint32_t p = 1u;
    while (x) {
        p ^= 1u;
        x &= x - 1u;
    }
    return p;
}

static inline uint32_t pm4Type7(uint32_t opcode, uint32_t count)
{
    return 0x70000000u | (count & 0x3FFFu) | (oddParity(count) << 15) |
           ((opcode & 0x7Fu) << 16) | (oddParity(opcode) << 23);
}

static inline void putLe32(uint8_t *at, uint32_t v)
{
    at[0] = static_cast<uint8_t>(v);
    at[1] = static_cast<uint8_t>(v >> 8);
    at[2] = static_cast<uint8_t>(v >> 16);
    at[3] = static_cast<uint8_t>(v >> 24);
}

static inline void putLe64(uint8_t *at, uint64_t v)
{
    putLe32(at, static_cast<uint32_t>(v));
    putLe32(at + 4, static_cast<uint32_t>(v >> 32));
}

static inline void writePreemptRecord(uint8_t *record, uint64_t rbase, uint64_t rptrAddr,
                                      uint64_t bvRptrAddr, uint32_t cntl, uint32_t wptr)
{
    if (!record)
        return;
    putLe32(record + 0, kPreemptRecordMagic);
    putLe32(record + 4, 0u);          /* info (written by CP) */
    putLe32(record + 8, 0u);          /* errno (written by CP) */
    putLe32(record + 12, 0u);         /* data (written by CP) */
    putLe32(record + 16, cntl);       /* CP_RB_CNTL */
    putLe32(record + 20, 0u);         /* rptr (written by CP) */
    putLe32(record + 24, wptr);       /* wptr */
    putLe32(record + 28, 0u);         /* pad */
    putLe64(record + 32, rptrAddr);   /* rptr_addr */
    putLe64(record + 40, rbase);      /* rbase */
    putLe64(record + 48, 0ULL);       /* counter (disabled on A7xx) */
    putLe64(record + 56, bvRptrAddr); /* bv_rptr_addr */
}

static inline void writeSmmuInfo(uint8_t *page, uint64_t ttbr0, uint32_t asid,
                                 uint32_t contextIdr = 0u, uint32_t contextBank = 0u)
{
    if (!page)
        return;
    putLe32(page + 0, kSmmuInfoMagic);
    putLe32(page + 4, 0u);
    putLe64(page + 8, ttbr0);
    putLe32(page + 16, asid);
    putLe32(page + 20, contextIdr);
    putLe32(page + 24, contextBank);
}

/* Per-ring DMA memory view (all mapped in SMMU CB0 TTBR1 kernPt on hardware). */
struct X1ERingMem {
    volatile uint32_t *ringCpu;       /* kRingBytes (8192 dwords) */
    uint64_t           ringIova;
    volatile uint32_t *memptrsCpu;    /* +0 rptr, +4 BR fence, +8 BV rptr, +12 BV fence, +64 postamble */
    uint64_t           memptrsIova;
    uint8_t           *preemptRecCpu; /* kPreemptRecordBytes L1 record */
    uint64_t           preemptRecIova;
    uint8_t           *smmuInfoCpu;   /* 4 KiB SMMU_INFO page */
    uint64_t           smmuInfoIova;
};

/* Hardware MMIO / barrier callbacks injected by either X1ETurnipHw or host test Machine. */
struct X1ERingsOps {
    void *context;
    void (*writeWptr)(void *ctx, uint32_t wptr);
    uint32_t (*readSwitchCntl)(void *ctx);
    bool (*startSwitch)(void *ctx, unsigned targetRing, uint32_t targetWptr, bool usesGmem);
    void (*endSwitch)(void *ctx, unsigned targetRing);
    bool (*isIdleAtWptr)(void *ctx, uint32_t *outHwWptr);
    bool (*irqEnabled)(void *ctx);
    void (*barrier)(void *ctx);
    void (*onSwitchTimeout)(void *ctx, unsigned targetRing);
};

class X1EAdrenoRings final : public GpuRings {
public:
    bool init(const X1ERingMem mem[Count], const X1ERingsOps &ops, bool preemptEnabled)
    {
        if (!lock_.init())
            return false;
        GpuHeld held(lock_);
        ops_ = ops;
        preemptEnabled_ = preemptEnabled;
        for (unsigned r = 0; r < Count; ++r) {
            mem_[r] = mem[r];
            rings_[r].wptr = 0u;
            rings_[r].lastSeq = ~0u - 2u; /* exercises 32-bit wrap early */
            rings_[r].used = 0ULL;
            rings_[r].restoreWptr = false;
            if (mem_[r].memptrsCpu) {
                mem_[r].memptrsCpu[0] = 0u;
                mem_[r].memptrsCpu[1] = rings_[r].lastSeq;
                mem_[r].memptrsCpu[2] = 0u;
                mem_[r].memptrsCpu[3] = rings_[r].lastSeq;
            }
        }
        current_ = Desktop;
        targetRing_ = Desktop;
        armed_ = false;
        stopped_ = false;
        working_ = false;
        nudgeCount_ = 0u;
        since_ = GpuNow();
        switchStart_ = 0ULL;
        return true;
    }

    /* Reset ring pointers and preemption records after cold boot, recovery, or slumber wake.
     * ring0Wptr is the live hardware Ring 0 pointer after boot/wake self-test & YIELD;
     * Ring 0 continues from ring0Wptr without rewriting CP_RB_RPTR or zeroing active Ring 0 memory. */
    void reset(bool preemptEnabled, uint64_t ttbr0 = 0ULL, uint32_t asid = 2u, uint32_t ring0Wptr = 0u)
    {
        GpuHeld held(lock_);
        preemptEnabled_ = preemptEnabled;
        ring0Wptr &= (kRingDwords - 1u);
        for (unsigned r = 0; r < Count; ++r) {
            const uint32_t startWptr = (r == Desktop) ? ring0Wptr : 0u;
            rings_[r].wptr = startWptr;
            rings_[r].restoreWptr = false;
            if (r != Desktop && mem_[r].ringCpu) {
                for (uint32_t i = 0; i < kRingDwords; ++i)
                    mem_[r].ringCpu[i] = 0u;
            }
            if (mem_[r].memptrsCpu) {
                mem_[r].memptrsCpu[0] = startWptr;
                __atomic_store_n(&mem_[r].memptrsCpu[1], rings_[r].lastSeq, __ATOMIC_RELEASE);
                mem_[r].memptrsCpu[2] = startWptr;
                mem_[r].memptrsCpu[3] = rings_[r].lastSeq;
            }
            if (mem_[r].preemptRecCpu) {
                writePreemptRecord(mem_[r].preemptRecCpu,
                                   mem_[r].ringIova,
                                   mem_[r].memptrsIova,
                                   mem_[r].memptrsIova + 8u,
                                   kRingCntl,
                                   startWptr);
            }
            if (mem_[r].smmuInfoCpu && ttbr0) {
                writeSmmuInfo(mem_[r].smmuInfoCpu, ttbr0, asid, 0u, 0u);
            }
        }
        current_ = Desktop;
        targetRing_ = Desktop;
        armed_ = false;
        stopped_ = false;
        working_ = false;
        nudgeCount_ = 0u;
        since_ = GpuNow();
        switchStart_ = 0ULL;
        if (ops_.barrier)
            ops_.barrier(ops_.context);
    }

    IOReturn submit(unsigned ring, uint32_t context, const GpuIb *ibs, unsigned count, uint32_t *seq) override
    {
        (void)context;
        if (ring >= Count || !seq)
            return kIOReturnBadArgument;

        GpuHeld held(lock_);
        if (stopped_)
            return kIOReturnNotReady;
        if (!mem_[ring].ringCpu || !mem_[ring].memptrsCpu)
            return kIOReturnNotReady;

        const bool usePreempt = preemptEnabled_ && mem_[ring].preemptRecCpu != nullptr;
        uint32_t yieldBeforeIb = 0u;
        if (usePreempt && ibs) {
            for (unsigned i = 0; i < count; ++i) {
                if (ibs[i].flags & GpuIbBegins)
                    ++yieldBeforeIb;
            }
        }
        const uint32_t prologueDwords = usePreempt ? 28u : 11u;
        const uint32_t epilogueDwords = usePreempt ? 34u : 10u;
        const uint32_t needed = prologueDwords + count * 4u + yieldBeforeIb * 5u + epilogueDwords;

        const uint32_t rptr = __atomic_load_n(&mem_[ring].memptrsCpu[0], __ATOMIC_ACQUIRE) & (kRingDwords - 1u);
        const uint32_t usedDw = (rings_[ring].wptr - rptr) & (kRingDwords - 1u);
        const uint32_t freeDw = (kRingDwords - 1u) - usedDw;
        if (freeDw < needed + kYieldReserveDwords)
            return kIOReturnBusy;

        const uint32_t nextSeq = ++rings_[ring].lastSeq;
        *seq = nextSeq;

        const uint64_t mIova = mem_[ring].memptrsIova;
        const uint64_t recIova = mem_[ring].preemptRecIova;

        /* Prologue: BR sync + UCHE flush/invalidate + WFI (+ preemption pseudo-regs & amble) + BOTH + IFPC off */
        const uint32_t prologue[11] = {
            pm4Type7(0x17u, 1u), (1u << 31) | 1u, /* CP_THREAD_CONTROL SYNC|BR */
            pm4Type7(0x46u, 1u), 0x32u,           /* CP_EVENT_WRITE7 CACHE_FLUSH7 */
            pm4Type7(0x46u, 1u), 0x33u,           /* CP_EVENT_WRITE7 CACHE_INVALIDATE7 */
            pm4Type7(0x26u, 0u),                  /* CP_WAIT_FOR_IDLE */
            pm4Type7(0x17u, 1u), 3u,              /* CP_THREAD_CONTROL BOTH */
            pm4Type7(0x65u, 1u), 0x101u,          /* CP_SET_MARKER IFPC off */
        };

        if (usePreempt) {
            emitLocked(ring, prologue, 7u);
            const uint64_t postIova = mIova + 64u;
            const uint32_t preemptPrologue[17] = {
                pm4Type7(0x56u, 12u),
                0u, 0u, 0u,
                1u, static_cast<uint32_t>(recIova), static_cast<uint32_t>(recIova >> 32),
                3u, 0u, 0u,
                4u, 0u, 0u,
                pm4Type7(0x55u, 3u),
                static_cast<uint32_t>(postIova), static_cast<uint32_t>(postIova >> 32), 11u | (3u << 20),
            };
            emitLocked(ring, preemptPrologue, 17u);
            emitLocked(ring, prologue + 7u, 4u);
        } else {
            emitLocked(ring, prologue, 11u);
        }

        /* User IB1s; insert CP_CONTEXT_SWITCH_YIELD before every GpuIbBegins boundary. */
        const uint32_t yieldPkt[5] = { pm4Type7(0x6Bu, 4u), 0u, 0u, 1u, 0u };
        for (unsigned i = 0; i < count; ++i) {
            if (usePreempt && (ibs[i].flags & GpuIbBegins))
                emitLocked(ring, yieldPkt, 5u);
            const uint32_t ibPkt[4] = {
                pm4Type7(0x3Fu, 3u),
                static_cast<uint32_t>(ibs[i].iova),
                static_cast<uint32_t>(ibs[i].iova >> 32),
                ibs[i].dwords,
            };
            emitLocked(ring, ibPkt, 4u);
        }

        /* Epilogue: BR/BV sync + CACHE_CLEAN fence write (+ IRQ) + IFPC on (+ yield) */
        const bool wantIrq = ops_.irqEnabled ? ops_.irqEnabled(ops_.context) : true;
        const uint32_t fenceCtrl = 0x31u | (1u << 27) | (wantIrq ? (1u << 31) : 0u);
        const uint64_t fAddr = mIova + 4u;

        if (usePreempt) {
            const uint64_t bvAddr = mIova + 12u;
            const uint32_t epilogue[34] = {
                pm4Type7(0x17u, 1u), 1u,              /* CP_THREAD_CONTROL BR */
                pm4Type7(0x46u, 1u), 0x18u,           /* CCU_INVALIDATE_DEPTH */
                pm4Type7(0x46u, 1u), 0x19u,           /* CCU_INVALIDATE_COLOR */
                pm4Type7(0x17u, 1u), 2u,              /* CP_THREAD_CONTROL BV */
                pm4Type7(0x46u, 4u), 0x31u | (1u << 27),
                static_cast<uint32_t>(bvAddr), static_cast<uint32_t>(bvAddr >> 32), nextSeq,
                pm4Type7(0x17u, 1u), 1u,              /* CP_THREAD_CONTROL BR */
                pm4Type7(0x14u, 4u), 0u,              /* CP_WAIT_TIMESTAMP */
                static_cast<uint32_t>(bvAddr), static_cast<uint32_t>(bvAddr >> 32), nextSeq,
                pm4Type7(0x46u, 4u), fenceCtrl,
                static_cast<uint32_t>(fAddr), static_cast<uint32_t>(fAddr >> 32), nextSeq,
                pm4Type7(0x17u, 1u), 3u,              /* CP_THREAD_CONTROL BOTH */
                pm4Type7(0x65u, 1u), 0x100u,          /* CP_SET_MARKER IFPC on */
                pm4Type7(0x6Bu, 4u), 0u, 0u, 1u, 0u,  /* CP_CONTEXT_SWITCH_YIELD */
            };
            emitLocked(ring, epilogue, 34u);
        } else {
            const uint32_t epilogue[10] = {
                pm4Type7(0x17u, 1u), (1u << 31) | 1u, /* CP_THREAD_CONTROL SYNC|BR */
                pm4Type7(0x46u, 4u), fenceCtrl,
                static_cast<uint32_t>(fAddr), static_cast<uint32_t>(fAddr >> 32), nextSeq,
                pm4Type7(0x12u, 0u),                  /* CP_WAIT_MEM_WRITES */
                pm4Type7(0x65u, 1u), 0x100u,          /* CP_SET_MARKER IFPC on */
            };
            emitLocked(ring, epilogue, 10u);
        }

        if (ops_.barrier)
            ops_.barrier(ops_.context);

        if (ring == current_ && !armed_) {
            if (ops_.writeWptr)
                ops_.writeWptr(ops_.context, rings_[ring].wptr);
            rings_[ring].restoreWptr = false;
        } else {
            rings_[ring].restoreWptr = true;
        }

        return kIOReturnSuccess;
    }

    uint32_t completed(unsigned ring) const override
    {
        if (ring >= Count || !mem_[ring].memptrsCpu)
            return 0u;
        return __atomic_load_n(&mem_[ring].memptrsCpu[1], __ATOMIC_ACQUIRE);
    }

    void look() override
    {
        bool timedOut = false;
        unsigned timedOutTarget = Desktop;
        {
            GpuHeld held(lock_);
            const uint64_t now = GpuNow();
            if (working_ && !stopped_)
                rings_[current_].used += GpuAbsToNs(now - since_);
            since_ = now;

            if (stopped_) {
                working_ = false;
                return;
            }

            if (armed_) {
                const uint32_t cntl = ops_.readSwitchCntl ? ops_.readSwitchCntl(ops_.context) : 0u;
                if ((cntl & 1u) == 0u) {
                    const uint32_t elapsedUs = static_cast<uint32_t>(GpuAbsToNs(now - switchStart_) / 1000ULL);
                    switches_.add(elapsedUs);
                    current_ = targetRing_;
                    armed_ = false;
                    nudgeCount_ = 0u;
                    if (rings_[current_].restoreWptr) {
                        if (ops_.barrier)
                            ops_.barrier(ops_.context);
                        if (ops_.writeWptr)
                            ops_.writeWptr(ops_.context, rings_[current_].wptr);
                        rings_[current_].restoreWptr = false;
                    }
                    if (ops_.endSwitch)
                        ops_.endSwitch(ops_.context, current_);
                } else {
                    const uint64_t elapsedUs = GpuAbsToNs(now - switchStart_) / 1000ULL;
                    if (elapsedUs >= kPreemptSwitchTimeoutUs) {
                        armed_ = false;
                        timedOut = true;
                        timedOutTarget = targetRing_;
                    } else if (ops_.isIdleAtWptr) {
                        const uint32_t thresholdUs = (nudgeCount_ == 0u) ? kPreemptNudge1Us : kPreemptNudge2Us;
                        uint32_t hwWptr = 0u;
                        if (nudgeCount_ < 2u && elapsedUs >= thresholdUs &&
                            ops_.isIdleAtWptr(ops_.context, &hwWptr)) {
                            nudgeYieldLocked(hwWptr);
                            ++nudgeCount_;
                        }
                    }
                }
            }

            if (!armed_ && !timedOut && preemptEnabled_) {
                const unsigned next = turnLocked();
                if (next != current_) {
                    if (mem_[next].preemptRecCpu)
                        putLe32(mem_[next].preemptRecCpu + 24u, rings_[next].wptr);
                    if (ops_.barrier)
                        ops_.barrier(ops_.context);
                    if (ops_.startSwitch && ops_.startSwitch(ops_.context, next, rings_[next].wptr, true)) {
                        armed_ = true;
                        targetRing_ = next;
                        switchStart_ = now;
                        nudgeCount_ = 0u;
                        /* If hardware/model completed switch synchronously, finalize immediately. */
                        if (ops_.readSwitchCntl && (ops_.readSwitchCntl(ops_.context) & 1u) == 0u) {
                            switches_.add(0u);
                            current_ = targetRing_;
                            armed_ = false;
                            if (rings_[current_].restoreWptr) {
                                if (ops_.barrier)
                                    ops_.barrier(ops_.context);
                                if (ops_.writeWptr)
                                    ops_.writeWptr(ops_.context, rings_[current_].wptr);
                                rings_[current_].restoreWptr = false;
                            }
                            if (ops_.endSwitch)
                                ops_.endSwitch(ops_.context, current_);
                        }
                    }
                }
            }

            working_ = busyLocked(current_);
        }

        if (timedOut && ops_.onSwitchTimeout)
            ops_.onSwitchTimeout(ops_.context, timedOutTarget);
    }

    unsigned current() const override
    {
        GpuHeld held(lock_);
        return current_;
    }

    void enter(unsigned ring, uint64_t used) override
    {
        if (ring >= Count)
            return;
        GpuHeld held(lock_);
        rings_[ring].used = used;
    }

    uint64_t used(unsigned ring) const override
    {
        if (ring >= Count)
            return 0ULL;
        GpuHeld held(lock_);
        return rings_[ring].used;
    }

    void stop() override
    {
        GpuHeld held(lock_);
        stopped_ = true;
        armed_ = false;
        working_ = false;
    }

    GpuTimes &switches() override { return switches_; }

    /* Diagnostic / test helpers */
    uint32_t pending(unsigned ring) const
    {
        if (ring >= Count)
            return 0u;
        GpuHeld held(lock_);
        return rings_[ring].lastSeq - completed(ring);
    }

    uint32_t wptr(unsigned ring) const
    {
        if (ring >= Count)
            return 0u;
        GpuHeld held(lock_);
        return rings_[ring].wptr;
    }

    bool armed() const
    {
        GpuHeld held(lock_);
        return armed_;
    }

    unsigned targetRing() const
    {
        GpuHeld held(lock_);
        return targetRing_;
    }

    /* True if any of the 4 rings still has in-flight work or a preemption switch is armed. */
    bool anyBusy() const
    {
        GpuHeld held(lock_);
        if (stopped_)
            return false;
        if (armed_ || working_)
            return true;
        for (unsigned r = 0; r < Count; ++r) {
            if (rings_[r].lastSeq != completed(r))
                return true;
        }
        return false;
    }

private:
    struct RingState {
        uint32_t wptr = 0u;
        uint32_t lastSeq = ~0u - 2u;
        uint64_t used = 0ULL;
        bool     restoreWptr = false;
    };

    void emitLocked(unsigned ring, const uint32_t *words, uint32_t count)
    {
        uint32_t w = rings_[ring].wptr;
        volatile uint32_t *buf = mem_[ring].ringCpu;
        for (uint32_t i = 0; i < count; ++i) {
            buf[w] = words[i];
            w = (w + 1u) & (kRingDwords - 1u);
        }
        rings_[ring].wptr = w;
    }

    void nudgeYieldLocked(uint32_t hwWptr)
    {
        if (hwWptr >= kRingDwords)
            return;
        const unsigned r = current_;
        if (rings_[r].wptr != hwWptr) {
            if (ops_.barrier)
                ops_.barrier(ops_.context);
            if (ops_.writeWptr)
                ops_.writeWptr(ops_.context, rings_[r].wptr);
            rings_[r].restoreWptr = false;
            return;
        }
        const uint32_t rptr = __atomic_load_n(&mem_[r].memptrsCpu[0], __ATOMIC_ACQUIRE) & (kRingDwords - 1u);
        const uint32_t usedDw = (rings_[r].wptr - rptr) & (kRingDwords - 1u);
        if ((kRingDwords - 1u) - usedDw < 8u)
            return;
        const uint32_t yieldPkt[5] = { pm4Type7(0x6Bu, 4u), 0u, 0u, 1u, 0u };
        emitLocked(r, yieldPkt, 5u);
        if (ops_.barrier)
            ops_.barrier(ops_.context);
        if (ops_.writeWptr)
            ops_.writeWptr(ops_.context, rings_[r].wptr);
        rings_[r].restoreWptr = false;
    }

    bool busyLocked(unsigned ring) const
    {
        return static_cast<int32_t>(completed(ring) - rings_[ring].lastSeq) < 0;
    }

    unsigned turnLocked() const
    {
        if (busyLocked(Desktop))
            return Desktop;
        unsigned best = current_;
        for (unsigned r = 1; r < Count; ++r) {
            if (busyLocked(r) &&
                (!busyLocked(best) || rings_[r].used + (best == current_ ? kFairAheadNs : 0ULL) <= rings_[best].used))
                best = r;
        }
        return best;
    }

    mutable GpuSpin lock_;
    X1ERingMem mem_[Count]{};
    X1ERingsOps ops_{};
    RingState rings_[Count]{};
    unsigned current_ = Desktop;
    unsigned targetRing_ = Desktop;
    bool preemptEnabled_ = false;
    bool armed_ = false;
    bool stopped_ = false;
    bool working_ = false;
    uint32_t nudgeCount_ = 0u;
    uint64_t since_ = 0ULL;
    uint64_t switchStart_ = 0ULL;
    GpuTimes switches_{};
};

} /* namespace x1e_turnip */

#endif /* X1E_ADRENO_RINGS_H */
