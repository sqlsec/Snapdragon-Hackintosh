// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EGpuSlumberPolicy.h: Clean-room GMU Slumber entry/wake policy & timestamp
// interpolation helpers for Adreno X1-85 (shared with host unit tests).

#ifndef X1E_GPU_SLUMBER_POLICY_H
#define X1E_GPU_SLUMBER_POLICY_H

#include <stdint.h>

namespace x1e_slumber {

struct X1EGpuSlumberConfig {
    uint32_t mode;            // 0 = disabled, 1 = auto runtime slumber
    uint32_t idleThresholdMs; // minimum GPU idle duration before runtime slumber
};

struct X1EGpuSlumberInput {
    bool     slumberEnabled;
    bool     currentlySlumbering;
    bool     systemSleeping;
    bool     displayOff;
    bool     ringBusy;
    bool     submitPending;
    bool     inputActive;
    bool     swapActive;
    bool     computeActive;
    int32_t  oppLock;             // >= 0 locks a fixed OPP (blocks runtime slumber)
    uint32_t ddrBwFloorIdx;       // >= 6 requests GMU DDR bandwidth vote, avoid slumber
    uint64_t idleDurationMs;
    uint32_t consecutiveFailures;
};

enum class X1EGpuSlumberAction : uint32_t {
    kNone  = 0u,
    kEnter = 1u,
    kWake  = 2u,
};

static constexpr uint32_t kDefaultIdleThresholdMs = 500u;
static constexpr uint32_t kMinIdleThresholdMs     = 100u;
static constexpr uint32_t kMaxIdleThresholdMs     = 10000u;
static constexpr uint32_t kMaxConsecutiveFailures = 3u;
static constexpr uint32_t kDdrBwFloorBlockIdx     = 6u;

static inline uint32_t sanitizeIdleThresholdMs(uint32_t ms)
{
    if (ms < kMinIdleThresholdMs)
        return kMinIdleThresholdMs;
    if (ms > kMaxIdleThresholdMs)
        return kMaxIdleThresholdMs;
    return ms;
}

static inline X1EGpuSlumberAction evaluateSlumberAction(const X1EGpuSlumberConfig &rawCfg,
                                                        const X1EGpuSlumberInput &in)
{
    const uint32_t thresholdMs = sanitizeIdleThresholdMs(rawCfg.idleThresholdMs);

    if (in.systemSleeping) {
        return in.currentlySlumbering ? X1EGpuSlumberAction::kNone
                                      : X1EGpuSlumberAction::kEnter;
    }

    const bool runtimeAllowed = in.slumberEnabled &&
                                (rawCfg.mode != 0u) &&
                                (in.oppLock < 0) &&
                                (in.consecutiveFailures < kMaxConsecutiveFailures);
    if (!runtimeAllowed) {
        return in.currentlySlumbering ? X1EGpuSlumberAction::kWake
                                      : X1EGpuSlumberAction::kNone;
    }

    const bool urgentWork = in.submitPending ||
                            in.inputActive ||
                            in.swapActive ||
                            in.computeActive ||
                            (in.ddrBwFloorIdx >= kDdrBwFloorBlockIdx);

    if (in.currentlySlumbering) {
        return urgentWork ? X1EGpuSlumberAction::kWake
                          : X1EGpuSlumberAction::kNone;
    }

    if (in.ringBusy || urgentWork)
        return X1EGpuSlumberAction::kNone;

    if (in.displayOff || in.idleDurationMs >= thresholdMs)
        return X1EGpuSlumberAction::kEnter;

    return X1EGpuSlumberAction::kNone;
}

// Adreno CP_ALWAYS_ON_COUNTER runs off the 19.2 MHz XO clock shared with ARM CNTVCT_EL0.
// When GX is power-collapsed in Slumber, interpolate monotonically without reading GX MMIO.
static inline uint64_t interpolateAlwaysOnCounter(uint64_t savedGpuTicks,
                                                  uint64_t enterCntvct,
                                                  uint64_t nowCntvct)
{
    const uint64_t delta = (nowCntvct > enterCntvct) ? (nowCntvct - enterCntvct) : 0ULL;
    return savedGpuTicks + delta;
}

// Overflow-safe tick delta conversion (avoids (delta * scale) uint64 wraparound).
static inline uint64_t ticksToScaled(uint64_t startTicks, uint64_t endTicks,
                                     uint64_t freqHz, uint64_t scale)
{
    if (endTicks <= startTicks || freqHz == 0ULL)
        return 0ULL;
    const uint64_t delta = endTicks - startTicks;
    return (delta / freqHz) * scale + (((delta % freqHz) * scale) / freqHz);
}

static inline uint64_t ticksToMs(uint64_t startTicks, uint64_t endTicks, uint64_t freqHz)
{
    return ticksToScaled(startTicks, endTicks, freqHz, 1000ULL);
}

static inline uint64_t ticksToUs(uint64_t startTicks, uint64_t endTicks, uint64_t freqHz)
{
    return ticksToScaled(startTicks, endTicks, freqHz, 1000000ULL);
}

} // namespace x1e_slumber

#endif // X1E_GPU_SLUMBER_POLICY_H
