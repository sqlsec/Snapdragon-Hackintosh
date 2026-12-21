// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure low-power (macOS Low Power Mode) ceiling policy for YOGA 83ED.
// The kernel keeps its TSENS thermal ceiling; low-power mode can only lower the
// effective CPU/GPU caps, never raise them above the thermal values. Default off.
#pragma once

#include <stdint.h>

namespace x1e_lowpower {

// Existing YOGA OPP table: level 8 = 2515.2 MHz (the soft thermal cap) and
// GPU OPP 2 = 390 MHz (the critical thermal cap). Reusing validated ceilings
// avoids inventing frequency points before the device power/frequency survey.
static constexpr uint32_t kCpuMaxLevel = 8u;
static constexpr int32_t kGpuMaxOpp = 2;

static inline uint32_t clampCpu(uint32_t thermalMaxLevel, bool lowPower)
{
    if (thermalMaxLevel > 12u)
        thermalMaxLevel = 12u;
    if (lowPower && thermalMaxLevel > kCpuMaxLevel)
        return kCpuMaxLevel;
    return thermalMaxLevel;
}

static inline int32_t clampGpu(int32_t thermalMaxOpp, bool lowPower)
{
    if (thermalMaxOpp < 0)
        return thermalMaxOpp;
    if (lowPower && thermalMaxOpp > kGpuMaxOpp)
        return kGpuMaxOpp;
    return thermalMaxOpp;
}

struct Limits {
    uint32_t cpuMaxLevel;
    int32_t gpuMaxOpp;
};

static inline Limits apply(uint32_t thermalMaxLevel, int32_t thermalMaxOpp, bool lowPower)
{
    Limits out;
    out.cpuMaxLevel = clampCpu(thermalMaxLevel, lowPower);
    out.gpuMaxOpp = clampGpu(thermalMaxOpp, lowPower);
    return out;
}

} // namespace x1e_lowpower
