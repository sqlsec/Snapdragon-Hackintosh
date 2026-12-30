/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ETurnipHw.cpp: TurnipMetal kernel core hardware adapter for Adreno X1-85
 * (Qualcomm X1E80100, chip_id 0x43050c01) on Yoga Slim 7x.
 *
 * Implements:
 *   - X1ESmmuWalker (GpuWalker over GPU_SMMU CB0 TTBR0 + TLBIVA/TLBIALL)
 *   - X1EGmuPower   (GpuPower over X1EAdrenoGmu Slumber / DCVS / Watchdog)
 *   - X1EAdrenoRings (4-ring PM4 Type7 + L1 preemption)
 *   - IRQ -> completed()/retired(), 1s tick(), CB0 faulted(), 6-step recovery
 */
#include "X1ETurnipHw.h"
#include "X1EAdrenoCp.h"
#include "X1EAdrenoGmu.h"
#include "X1EAdrenoRings.h"

#include "turnip-kernel/kernel/GpuDevice.h"
#include "turnip-kernel/kernel/GpuUserClient.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <mach/vm_param.h>
#include <string.h>

namespace {

static constexpr uint64_t kTickIntervalNs = 1000000000ULL; /* 1 s */

struct TurnipHwState {
    GpuSpace                 space;
    GpuDevice                device;
    x1e_turnip::X1EAdrenoRings rings;

    IOLock                  *bindLock = nullptr;
    GpuCall                 *retiredCall = nullptr;
    GpuCall                 *tickCall = nullptr;
    GpuCall                 *recoveryCall = nullptr;
    GpuCall                 *faultCall = nullptr;

    uint64_t                 ttbr0Root = 0ULL;
    uint64_t                 ttbr0WithAsid = 0ULL;
    uint32_t                 asid = 2u;
    uint32_t                 outputBits = 36u;
    bool                     spacePrepared = false;
    bool                     hwReady = false;
    bool                     preemptReady = false;
    volatile bool            deviceStarted = false;
    volatile bool            recovering = false;
    volatile uint32_t        recoveryPending = 0u;
    volatile uint32_t        recoveryBlame = 0u;
    volatile uint64_t        recoveryCount = 0ULL;
    volatile uint64_t        faultCount = 0ULL;
    volatile uint64_t        pendingFaultFar = 0ULL;
    volatile uint32_t        faultPending = 0u;
};

static TurnipHwState gTurnip;

/* ---- GpuWalker (X1ESmmuWalker) ---- */

static IOReturn walkerFlush(void *, uint64_t iova, uint64_t bytes)
{
    if (__atomic_load_n(&gTurnip.recovering, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    return x1eGpuTurnipTlbFlush(iova, bytes);
}

static bool walkerStill(void *)
{
    return x1eGpuTurnipTlbStill();
}

static IOReturn walkerSettle(void *)
{
    return x1eGpuTurnipTlbSettle();
}

static void walkerFault(void *)
{
    x1eGpuTurnipSmmuFaultDisable();
}

static IOReturn walkerDiscard(void *, uint64_t physical)
{
    /* 配置 GPU_SMMU PRR（0x6008/0x600C + CB0 ACTLR bit 5），硬件丢弃未映射写并返回 residency=0 */
    return x1eGpuTurnipSetPrr(physical);
}

/* ---- GpuPower (X1EGmuPower) ---- */

static void scheduleRecovery(bool blame)
{
    if (blame)
        __atomic_store_n(&gTurnip.recoveryBlame, 1u, __ATOMIC_RELEASE);
    if (gTurnip.recoveryCall &&
        !__atomic_exchange_n(&gTurnip.recoveryPending, 1u, __ATOMIC_ACQ_REL)) {
        GpuCallEnter(gTurnip.recoveryCall);
    }
}

static IOReturn powerAcquire(void *)
{
    if (gTurnip.device.lost())
        return kIOReturnNotResponding;
    bool woke = false;
    uint64_t gpuTicks = 0ULL, cpuAbs = 0ULL;
    const IOReturn rc = x1eGpuTurnipPowerAcquire(&woke, &gpuTicks, &cpuAbs);
    if (rc != kIOReturnSuccess)
        return rc;
    /* Note: gTurnip.rings.reset(..., ring0Wptr) already ran synchronously under gCp.lock
     * via x1eTurnipResetRingsOnWake() before x1eGpuTurnipPowerAcquire released gCp.lock. */
    if (woke)
        gTurnip.device.setClock(gpuTicks, cpuAbs);
    return kIOReturnSuccess;
}

static void powerRelease(void *)
{
    x1eGpuTurnipPowerRelease();
}

static bool powerAwake(void *)
{
    if (__atomic_load_n(&gTurnip.recovering, __ATOMIC_ACQUIRE) || gTurnip.device.lost())
        return false;
    return x1eGpuTurnipPowerAwake();
}

static void powerPlaced(void *)
{
    x1eGmuNotifyActivity();
}

static bool powerPolled(void *)
{
    return !x1eGpuTurnipIrqEnabled();
}

static void powerRingFailed(void *)
{
    scheduleRecovery(true);
}

static void powerLog(const char *line)
{
    if (line)
        IOLog("[x1e-turnip] %s\n", line);
}

/* ---- Async background thread_calls ---- */

static void retiredThreadCall(void *, void *)
{
    if (__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        gTurnip.device.retired();
}

static void faultThreadCall(void *, void *)
{
    __atomic_store_n(&gTurnip.faultPending, 0u, __ATOMIC_RELEASE);
    const uint64_t far = __atomic_load_n(&gTurnip.pendingFaultFar, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        gTurnip.device.faulted(far);
}

static void tickThreadCall(void *, void *)
{
    if (!__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE) || gTurnip.device.lost())
        return;
    gTurnip.device.tick();
    if (!gTurnip.device.lost() && gTurnip.tickCall)
        GpuCallEnterDelayed(gTurnip.tickCall, GpuDeadlineAfterNs(kTickIntervalNs));
}

/*
 * 6-step recovery loop (docs/PORTING.zh-CN.md):
 *   halt(true) -> rings.stop() -> recoverHw -> rewind -> rings.reset -> setClock -> halt(false) -> retired()
 */
static void recoveryThreadCall(void *, void *)
{
    if (!__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE) || gTurnip.device.lost()) {
        __atomic_store_n(&gTurnip.recoveryPending, 0u, __ATOMIC_RELEASE);
        return;
    }

    const bool blame = (__atomic_exchange_n(&gTurnip.recoveryBlame, 0u, __ATOMIC_ACQ_REL) != 0u);
    __atomic_store_n(&gTurnip.recovering, true, __ATOMIC_RELEASE);
    const uint64_t recNum = __atomic_add_fetch(&gTurnip.recoveryCount, 1ULL, __ATOMIC_RELAXED);
    IOLog("[x1e-turnip] Recovery #%llu starting (blame=%u)\n",
          static_cast<unsigned long long>(recNum), blame ? 1u : 0u);

    gTurnip.device.halt(true);
    gTurnip.rings.stop();

    uint64_t gpuTicks = 0ULL, cpuAbs = 0ULL;
    uint32_t ring0Wptr = 0u;
    const bool ok = x1eGpuTurnipRecoverHw(blame ? "turnip-hang" : "turnip-recovery",
                                          &gpuTicks, &cpuAbs, &ring0Wptr);
    if (!ok) {
        IOLog("[x1e-turnip] Recovery #%llu FAILED -> marking GPU lost\n",
              static_cast<unsigned long long>(recNum));
        __atomic_store_n(&gTurnip.recovering, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gTurnip.recoveryPending, 0u, __ATOMIC_RELEASE);
        gTurnip.device.lose();
        return;
    }

    uint32_t replayed = 0u;
    const uint32_t guiltyPid = gTurnip.device.rewind(blame, &replayed);
    gTurnip.rings.reset(gTurnip.preemptReady, gTurnip.ttbr0WithAsid, gTurnip.asid, ring0Wptr);
    gTurnip.device.setClock(gpuTicks, cpuAbs);

    __atomic_store_n(&gTurnip.recovering, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gTurnip.recoveryPending, 0u, __ATOMIC_RELEASE);

    gTurnip.device.halt(false);
    gTurnip.device.retired();

    IOLog("[x1e-turnip] Recovery #%llu complete (guiltyPid=%u replayed=%u)\n",
          static_cast<unsigned long long>(recNum), guiltyPid, replayed);
}

static GpuDeviceConfig buildDeviceConfig()
{
    GpuDeviceConfig cfg{};
    cfg.rings = &gTurnip.rings;
    cfg.space = &gTurnip.space;
    cfg.output_bits = gTurnip.outputBits;

    const uint64_t totalMem = max_mem ? max_mem : (16ULL << 30);
    uint64_t budget = (totalMem / 3ULL) * 2ULL;
    if (budget < (2ULL << 30))
        budget = 2ULL << 30;
    uint64_t reserve = 512ULL << 20;
    if (reserve > budget / 4ULL)
        reserve = budget / 4ULL;
    cfg.render_reserve = reserve;

    /* Adreno X1-85 (0x43050c01) constants aligned with shader_abi.h & tu_knl_darwin.cc */
    cfg.info.chip_id          = 0x43050c01u;
    cfg.info.flags            = GpuInfoCached;
    cfg.info.gmem_base        = 0x01000000ULL;
    cfg.info.gmem_bytes       = 0x00300000u; /* 3 MiB GMEM */
    cfg.info.uche_trap_base   = 0x1FFFFFFFFF000ULL;
    cfg.info.highest_bank_bit = 16u;
    cfg.info.ubwc_swizzle     = 6u;
    cfg.info.ubwc_version     = 4u;
    cfg.info.macrotile_mode   = 1u;
    cfg.info.cores            = 6u;
    cfg.info.max_bo_bytes     = GpuMemoryMaxBytes;
    cfg.info.budget_bytes     = budget;

    cfg.power.context     = &gTurnip;
    cfg.power.acquire     = powerAcquire;
    cfg.power.release     = powerRelease;
    cfg.power.awake       = powerAwake;
    cfg.power.placed      = powerPlaced;
    cfg.power.polled      = powerPolled;
    cfg.power.ring_failed = powerRingFailed;
    cfg.power.log         = powerLog;
    return cfg;
}

} /* namespace */

bool x1eTurnipPrepareSpace(uint32_t outputBits, uint64_t *outRootPhys)
{
    if (!outRootPhys)
        return false;
    if (outputBits < 36u)
        outputBits = 36u;
    if (outputBits > 48u)
        outputBits = 48u;

    if (!gTurnip.bindLock) {
        gTurnip.bindLock = IOLockAlloc();
        if (!gTurnip.bindLock)
            return false;
    }

    if (gTurnip.spacePrepared) {
        *outRootPhys = gTurnip.ttbr0Root;
        return true;
    }

    const GpuSpaceConfig scfg = {
        39u,                     /* input_bits: 39-bit TTBR0 (T0SZ=25) */
        outputBits,              /* output_bits: SMMU IDR2 OAS */
        UINT64_C(1) << 39,       /* limit: 512 GiB VA */
        UINT64_C(1) << 29,       /* base: 512 MiB low guard */
        UINT64_C(1) << 39,       /* top: 512 GiB */
    };
    uint64_t root = 0ULL;
    const IOReturn rc = gTurnip.space.prepare(scfg, &root);
    if (rc != kIOReturnSuccess || !root) {
        IOLog("[x1e-turnip] GpuSpace::prepare failed: %#x\n", rc);
        return false;
    }

    gTurnip.outputBits = outputBits;
    gTurnip.ttbr0Root = root;
    gTurnip.spacePrepared = true;
    *outRootPhys = root;
    IOLog("[x1e-turnip] GpuSpace prepared: 39-bit TTBR0 root=%#llx (outputBits=%u)\n",
          static_cast<unsigned long long>(root), outputBits);
    return true;
}

bool x1eTurnipInitHardware(const x1e_turnip::X1ERingMem mem[4],
                           const x1e_turnip::X1ERingsOps &ops,
                           bool preemptReady,
                           uint32_t outputBits,
                           uint64_t ttbr0WithAsid,
                           uint32_t asid,
                           uint32_t ring0Wptr)
{
    if (!gTurnip.spacePrepared || !gTurnip.bindLock)
        return false;

    const GpuWalker walker = {
        &gTurnip,
        gTurnip.ttbr0Root,
        walkerFlush,
        walkerStill,
        walkerSettle,
        walkerFault,
        walkerDiscard,
    };
    const IOReturn arc = gTurnip.space.attach(walker);
    if (arc != kIOReturnSuccess) {
        IOLog("[x1e-turnip] GpuSpace::attach failed: %#x\n", arc);
        return false;
    }

    if (!gTurnip.rings.init(mem, ops, preemptReady)) {
        IOLog("[x1e-turnip] X1EAdrenoRings::init failed\n");
        return false;
    }

    gTurnip.retiredCall  = GpuCallAllocate(retiredThreadCall, &gTurnip);
    gTurnip.tickCall     = GpuCallAllocate(tickThreadCall, &gTurnip);
    gTurnip.recoveryCall = GpuCallAllocate(recoveryThreadCall, &gTurnip);
    gTurnip.faultCall    = GpuCallAllocate(faultThreadCall, &gTurnip);
    if (!gTurnip.retiredCall || !gTurnip.tickCall || !gTurnip.recoveryCall || !gTurnip.faultCall) {
        IOLog("[x1e-turnip] Failed to allocate background thread_calls\n");
        return false;
    }

    gTurnip.outputBits = outputBits;
    gTurnip.ttbr0WithAsid = ttbr0WithAsid;
    gTurnip.asid = asid;
    gTurnip.preemptReady = preemptReady;
    gTurnip.rings.reset(preemptReady, ttbr0WithAsid, asid, ring0Wptr);
    gTurnip.hwReady = true;

    IOLog("[x1e-turnip] Hardware wired: 4-ring X1EAdrenoRings (preempt=%d asid=%u ttbr0=%#llx r0wptr=%u)\n",
          preemptReady ? 1 : 0, asid, static_cast<unsigned long long>(ttbr0WithAsid), ring0Wptr);
    return true;
}

void x1eTurnipResetRingsOnWake(uint32_t ring0Wptr)
{
    if (gTurnip.hwReady)
        gTurnip.rings.reset(gTurnip.preemptReady, gTurnip.ttbr0WithAsid, gTurnip.asid, ring0Wptr);
}

bool x1eTurnipHasActiveWork()
{
    if (!gTurnip.hwReady)
        return false;
    return gTurnip.rings.anyBusy();
}

IOReturn x1eTurnipBindAccelerator(IOService *accelerator)
{
    if (!accelerator)
        return kIOReturnBadArgument;
    if (!gTurnip.hwReady || !gTurnip.bindLock)
        return kIOReturnNotReady;
    if (__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        return kIOReturnSuccess;

    IOLockLock(gTurnip.bindLock);
    if (__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gTurnip.bindLock);
        return kIOReturnSuccess;
    }

    const GpuDeviceConfig cfg = buildDeviceConfig();
    const IOReturn rc = GpuStart(&gTurnip.device, accelerator, cfg);
    if (rc != kIOReturnSuccess) {
        IOLockUnlock(gTurnip.bindLock);
        IOLog("[x1e-turnip] GpuStart failed: %#x\n", rc);
        return rc;
    }

    const uint64_t gpuTicks = x1eGpuReadAlwaysOnRaw();
    const uint64_t cpuAbs = mach_absolute_time();
    gTurnip.device.setClock(gpuTicks, cpuAbs);

    __atomic_store_n(&gTurnip.deviceStarted, true, __ATOMIC_RELEASE);
    IOLockUnlock(gTurnip.bindLock);

    if (gTurnip.tickCall)
        GpuCallEnterDelayed(gTurnip.tickCall, GpuDeadlineAfterNs(kTickIntervalNs));

    IOLog("[x1e-turnip] *** TurnipMetal GpuDevice started on %s (ABI v%u, chip=0x%08x, budget=%llu MiB, reserve=%llu MiB) ***\n",
          accelerator->getName(), GpuAbiVersion, cfg.info.chip_id,
          static_cast<unsigned long long>(cfg.info.budget_bytes >> 20),
          static_cast<unsigned long long>(cfg.render_reserve >> 20));
    return kIOReturnSuccess;
}

IOReturn x1eTurnipNewUserClient(IOService *provider,
                                task_t task,
                                void *securityID,
                                uint32_t type,
                                OSDictionary *properties,
                                IOUserClient **handler)
{
    if (!provider || !handler)
        return kIOReturnBadArgument;
    if (!__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE)) {
        const IOReturn rc = x1eTurnipBindAccelerator(provider);
        if (rc != kIOReturnSuccess)
            return rc;
    }
    return GpuNewUserClient(provider, task, securityID, type, properties, handler);
}

void x1eTurnipOnIrq(uint32_t)
{
    if (!__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        return;
    gTurnip.device.completed();
    if (gTurnip.retiredCall)
        GpuCallEnter(gTurnip.retiredCall);
}

void x1eTurnipOnHangIrq()
{
    if (!__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        return;
    scheduleRecovery(true);
}

void x1eTurnipOnFault(uint64_t far)
{
    /* Called from hard-IRQ context (gpuIrqHandler): NEVER take sleeping locks here! */
    __atomic_add_fetch(&gTurnip.faultCount, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&gTurnip.pendingFaultFar, far, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE) &&
        gTurnip.faultCall &&
        !__atomic_exchange_n(&gTurnip.faultPending, 1u, __ATOMIC_ACQ_REL)) {
        GpuCallEnter(gTurnip.faultCall);
    }
}

void x1eTurnipOnSwitchTimeout(unsigned targetRing)
{
    IOLog("[x1e-turnip] Preemption switch timeout targeting ring %u -> scheduling recovery\n", targetRing);
    scheduleRecovery(true);
}

void x1eTurnipSyncClock(uint64_t gpuTicks, uint64_t cpuAbs)
{
    if (__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        gTurnip.device.setClock(gpuTicks, cpuAbs);
}

bool x1eTurnipIsReady()
{
    return __atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE);
}

bool x1eTurnipIsRecovering()
{
    return __atomic_load_n(&gTurnip.recovering, __ATOMIC_ACQUIRE);
}

uint64_t x1eTurnipLiveAllocBytes()
{
    if (!__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        return 0ULL;
    return gTurnip.device.wiredBytes();
}

IOReturn x1eTurnipWaitSurface(const void *surface, uint64_t deadline, uint64_t *outEndAbs)
{
    if (!__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        return kIOReturnNotReady;
    GpuRun run{};
    const IOReturn rc = gTurnip.device.waitSurface(surface, deadline, &run);
    if (outEndAbs)
        *outEndAbs = run.done;
    return rc;
}

size_t x1eTurnipDescribe(char *out, size_t size)
{
    if (!out || !size || !__atomic_load_n(&gTurnip.deviceStarted, __ATOMIC_ACQUIRE))
        return 0;
    return gTurnip.device.describe(out, size);
}
