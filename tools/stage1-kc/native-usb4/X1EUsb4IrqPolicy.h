// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EUsb4IrqPolicy.h: Pure-integer GICv3 SPI affinity offload policy for
// Qualcomm X1E80100 USB4/TB4 NHI ports (0 -> INTID 504 -> CPU 7,
// 1 -> INTID 637 -> CPU 10, 2 -> INTID 461 -> CPU 11).
// Zero IOKit/XNU dependencies, 0 FP/SIMD; shared by X1EUsb4R1Kernel.h and host unit tests.
#pragma once

#include <stdint.h>

namespace x1e_usb4_irq {

static constexpr uint32_t kNhiSpiPort0        = 472u; // INTID 504
static constexpr uint32_t kNhiSpiPort1        = 605u; // INTID 637
static constexpr uint32_t kNhiSpiPort2        = 429u; // INTID 461

static constexpr uint32_t kDefaultIrqCpuPort0 = 7u;   // Cluster 1 core 3
static constexpr uint32_t kDefaultIrqCpuPort1 = 10u;  // Cluster 2 core 2
static constexpr uint32_t kDefaultIrqCpuPort2 = 11u;  // Cluster 2 core 3
static constexpr uint32_t kMaxSmpSlots        = 16u;  // Matches ARMCPU_SMP_SLOTS

static inline uint32_t ringSpiForPort(uint32_t port)
{
    return (port == 0u) ? kNhiSpiPort0 : ((port == 1u) ? kNhiSpiPort1 : kNhiSpiPort2);
}

static inline uint32_t intidForPort(uint32_t port)
{
    return 32u + ringSpiForPort(port);
}

static inline uint32_t preferredIrqCpuForPort(uint32_t port)
{
    return (port == 0u) ? kDefaultIrqCpuPort0
                        : ((port == 1u) ? kDefaultIrqCpuPort1 : kDefaultIrqCpuPort2);
}

static inline uint32_t onlineCpusFromSecondaryCount(uint32_t secondaryRunning)
{
    return (secondaryRunning < kMaxSmpSlots) ? (secondaryRunning + 1u) : kMaxSmpSlots;
}

static inline uint32_t selectIrqOffloadCpu(uint32_t preferredCpu, uint32_t onlineCpus)
{
    const uint32_t ncpus = (onlineCpus == 0u) ? 1u
                         : ((onlineCpus <= kMaxSmpSlots) ? onlineCpus : kMaxSmpSlots);
    if (ncpus <= 1u || preferredCpu == 0u)
        return 0u;
    if (preferredCpu < ncpus)
        return preferredCpu;
    if (ncpus > 4u) {
        const uint32_t pool = ncpus - 4u;
        return (ncpus - 1u) - ((preferredCpu - ncpus) % pool);
    }
    return 1u + ((preferredCpu - 1u) % (ncpus - 1u));
}

template <typename SetAffinityFn>
static inline int routeSpiOffload(uint32_t intid,
                                  uint32_t preferredCpu,
                                  uint32_t onlineCpus,
                                  SetAffinityFn &&setAffinityFn,
                                  uint32_t *appliedCpu,
                                  int successCode,
                                  int notReadyCode)
{
    if (appliedCpu)
        *appliedCpu = 0u;
    const uint32_t ncpus = (onlineCpus == 0u) ? 1u
                         : ((onlineCpus <= kMaxSmpSlots) ? onlineCpus : kMaxSmpSlots);
    const uint32_t primary = selectIrqOffloadCpu(preferredCpu, ncpus);
    if (primary == 0u)
        return successCode;
    int rc = setAffinityFn(intid, primary);
    if (rc == successCode) {
        if (appliedCpu)
            *appliedCpu = primary;
        return successCode;
    }
    if (rc != notReadyCode)
        return rc;
    for (uint32_t cand = ncpus - 1u; cand >= 1u; --cand) {
        if (cand == primary)
            continue;
        rc = setAffinityFn(intid, cand);
        if (rc == successCode) {
            if (appliedCpu)
                *appliedCpu = cand;
            return successCode;
        }
        if (rc != notReadyCode)
            return rc;
    }
    return rc;
}

} // namespace x1e_usb4_irq
