/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ETurnipHw.h: TurnipMetal gpu_abi.h v2 kernel integration layer for
 * Qualcomm X1E80100 Adreno X1-85 (0x43050c01) on Yoga Slim 7x.
 *
 * Bridges TurnipMetal's GpuDevice/GpuSpace/GpuUserClient core with
 * X1EAdrenoCp (A740/X1-85 hw_init, SQE, ZAP, SMMU CB0, GIC SPI 300 IRQ)
 * and X1EAdrenoGmu (DCVS, Slumber, System Sleep).
 */
#ifndef X1E_TURNIP_HW_H
#define X1E_TURNIP_HW_H

#include <IOKit/IOReturn.h>
#include <IOKit/IOTypes.h>
#include <stdint.h>

class IOService;
class IOUserClient;
class OSDictionary;

namespace x1e_turnip {
struct X1ERingMem;
struct X1ERingsOps;
}

/* Packed callPlatformFunction payload for X1EGpuNewTurnipUserClient */
struct X1ETurnipNewUcArgs {
    uint32_t       magic;      /* kX1ETurnipNewUcMagic ('TMUC') */
    uint32_t       type;       /* GpuOpenType (0x41330002) or GpuWindowOpenType (0x20) */
    IOService     *provider;   /* IOAccelerator ("sgx") */
    task_t         task;
    void          *securityID;
    OSDictionary  *properties;
    IOUserClient **handler;
};
static constexpr uint32_t kX1ETurnipNewUcMagic = 0x544D5543u; /* 'TMUC' */

/* Phase 1 (called from setupGpuSmmuCb0 when x1e-native-metal=2): prepare 39-bit TTBR0 root. */
bool x1eTurnipPrepareSpace(uint32_t outputBits, uint64_t *outRootPhys);

/* Phase 2 (called from x1eAdrenoCpBringup after hw_init + IRQ + 4-ring prime): wire hardware. */
bool x1eTurnipInitHardware(const x1e_turnip::X1ERingMem mem[4],
                           const x1e_turnip::X1ERingsOps &ops,
                           bool preemptReady,
                           uint32_t outputBits,
                           uint64_t ttbr0WithAsid,
                           uint32_t asid,
                           uint32_t ring0Wptr);

/* Called under gCp.lock immediately after wakeFromSlumberLocked() restores Ring 0. */
void x1eTurnipResetRingsOnWake(uint32_t ring0Wptr);

/* True when any TurnipMetal ring has pending jobs or a preemption switch in progress. */
bool x1eTurnipHasActiveWork();

/* Phase 3 (idempotent handshake from XnuCpuMetalAccelerator or X1EAdrenoServicePublish): GpuStart(). */
IOReturn x1eTurnipBindAccelerator(IOService *accelerator);

/* User client entry for GpuOpenType (0x41330002) and GpuWindowOpenType (0x20). */
IOReturn x1eTurnipNewUserClient(IOService *provider,
                                task_t task,
                                void *securityID,
                                uint32_t type,
                                OSDictionary *properties,
                                IOUserClient **handler);

/* Hardware event callbacks from X1EAdrenoCp (hard-IRQ safe). */
void x1eTurnipOnIrq(uint32_t rbbmStatus);
void x1eTurnipOnHangIrq();
void x1eTurnipOnFault(uint64_t far);
void x1eTurnipOnSwitchTimeout(unsigned targetRing);
void x1eTurnipSyncClock(uint64_t gpuTicks, uint64_t cpuAbs);

/* Power / recovery / telemetry queries for X1EAdrenoCp & X1EAdrenoService. */
bool     x1eTurnipIsReady();
bool     x1eTurnipIsRecovering();
uint64_t x1eTurnipLiveAllocBytes();
IOReturn x1eTurnipWaitSurface(const void *surface, uint64_t deadline, uint64_t *outEndAbs);
size_t   x1eTurnipDescribe(char *out, size_t size);

#endif /* X1E_TURNIP_HW_H */
