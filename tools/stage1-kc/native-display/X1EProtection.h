// SPDX-License-Identifier: BSD-2-Clause-Patent
// YOGA 83ED (X1E-78-100) TSENS thermal protection state machine and final-demand
// enforcement. Protection precedes policy: invalid/stale sensors never relax an
// existing ceiling and never enable a new boost; sustained sensor failure enters
// the pre-verified conservative gear, alerts and stops the experiment.
//
// Pure header: no I/O, no allocation, no locks. The kext calls these helpers from
// its single TSENS sampler and from its serialized CPU/GPU send contexts.
#pragma once

#include <stdint.h>
#include "X1ELowPower.h"

namespace x1e_protect {

static constexpr int32_t kLimitMinC = 70;
static constexpr int32_t kLimitMaxC = 105;
static constexpr int32_t kLimitDefaultC = 95;
static constexpr uint64_t kDefaultStaleAfterNs = 1500000000ULL; // 1.5 s without a valid sample
static constexpr uint32_t kInvalidStreakForFailed = 3u;
static constexpr uint32_t kExpectedSensorMask = 0x0Fu; // clusters 0..2 + GPU
static constexpr uint32_t kSensorDomainCount = 5u;     // clusters 0..2, GPU, NSP

enum class ThermalState : uint32_t {
    Normal = 0u,
    Soft = 1u,
    Critical = 2u,
};

enum class SensorState : uint32_t {
    Valid = 0u,
    Partial = 1u,
    Stale = 2u,
    Failed = 3u,
};

static inline const char *sensorStateName(SensorState s)
{
    switch (s) {
        case SensorState::Valid: return "valid";
        case SensorState::Partial: return "partial";
        case SensorState::Stale: return "stale";
        case SensorState::Failed: return "failed";
    }
    return "unknown";
}

static inline int32_t clampLimitC(int32_t limitC)
{
    if (limitC < kLimitMinC) return kLimitMinC;
    if (limitC > kLimitMaxC) return kLimitMaxC;
    return limitC;
}

// Existing YOGA 95 C hysteresis, preserved exactly:
//   >= limit+5 -> Critical, >= limit -> Soft, <= limit-5 -> Normal,
//   between limit-5 and limit -> Critical drops to Soft (hysteresis), else keep.
static inline ThermalState stepThermalState(ThermalState prev, int32_t overallMc, int32_t limitC)
{
    limitC = clampLimitC(limitC);
    if (overallMc >= (limitC + 5) * 1000)
        return ThermalState::Critical;
    if (overallMc >= limitC * 1000)
        return ThermalState::Soft;
    if (overallMc <= (limitC - 5) * 1000)
        return ThermalState::Normal;
    if (prev == ThermalState::Critical)
        return ThermalState::Soft;
    return prev;
}

static inline uint32_t cpuCapForThermal(ThermalState s)
{
    if (s == ThermalState::Critical) return 1u; // 806.4 MHz
    if (s == ThermalState::Soft) return 8u;     // 2515.2 MHz
    return 12u;                                 // 3417.6 MHz
}

// Existing GPU thermal ceiling with hysteresis:
//   Critical -> OPP 2 (390 MHz), Soft -> OPP 9 (1100 MHz),
//   >=86 C -> 11, >=80 C -> 11/12, >=76 C -> 12/13, else 13.
static inline int32_t gpuThermalOppStep(int32_t prevOpp, ThermalState s, int32_t overallMc)
{
    if (s == ThermalState::Critical) return 2;
    if (s == ThermalState::Soft) return 9;
    if (overallMc >= 86000) return 11;
    if (overallMc >= 80000) return (prevOpp <= 11) ? 11 : 12;
    if (overallMc >= 76000) return (prevOpp < 12) ? 12 : prevOpp;
    return 13;
}

// Per-domain timeout: a missing expected domain is Partial while its last valid
// sample is still fresh, but a sustained partial loss past staleAfterNs escalates
// to Failed (conservative gear, alert, experiment stopped).
static inline SensorState classifySensor(bool anyValid, uint32_t validMask,
                                         uint32_t expectedMask, uint64_t nowNs,
                                         uint64_t lastAnyValidNs,
                                         const uint64_t lastValidNs[kSensorDomainCount],
                                         uint64_t stateSinceNs, uint64_t staleAfterNs,
                                         uint32_t invalidStreak)
{
    if (anyValid) {
        bool allFresh = true;
        bool timedOut = false;
        for (uint32_t d = 0; d < kSensorDomainCount; ++d) {
            const uint32_t bit = 1u << d;
            if ((expectedMask & bit) == 0u)
                continue;
            if (validMask & bit)
                continue;
            const uint64_t ref = lastValidNs[d] ? lastValidNs[d] : stateSinceNs;
            if (nowNs >= ref && (nowNs - ref) > staleAfterNs)
                timedOut = true;
            else
                allFresh = false;
        }
        if (timedOut)
            return SensorState::Failed;
        if (allFresh)
            return SensorState::Valid;
        return SensorState::Partial;
    }
    if (invalidStreak >= kInvalidStreakForFailed)
        return SensorState::Failed;
    if (lastAnyValidNs != 0u && nowNs >= lastAnyValidNs &&
        (nowNs - lastAnyValidNs) <= staleAfterNs)
        return SensorState::Stale;
    return SensorState::Failed;
}

struct SensorSample {
    bool anyValid;
    uint32_t validMask;      // bit0..2 CPU clusters, bit3 GPU, bit4 NSP
    int32_t overallMc;       // maximum across valid channels
    int32_t clusterMaxMc[3];
    int32_t gpuMaxMc;
    int32_t nspMaxMc;
};

struct ProtectionState {
    ThermalState thermal = ThermalState::Normal;
    int32_t gpuOpp = 13;          // thermal GPU ceiling before LPM
    uint32_t thermalCpuCap = 12;  // thermal CPU ceiling before LPM
    int32_t thermalGpuCap = 13;
    uint32_t finalCpuCap = 12;
    int32_t finalGpuCap = 13;
    SensorState sensor = SensorState::Valid;
    uint32_t validMask = 0;
    uint64_t lastValidNs[kSensorDomainCount] = {};
    uint64_t lastAnyValidNs = 0;
    uint64_t stateSinceNs = 0; // first observation / new generation base for never-valid domains
    uint64_t lastNowNs = 0;
    uint32_t invalidStreak = 0;
    int32_t lastLimitC = kLimitDefaultC;
    uint32_t generation = 0;
    bool sleeping = false;
    bool boostAllowed = true;
    bool alertLatched = false;
    bool experimentStopped = false;
};

struct ProtectionUpdate {
    ThermalState thermal = ThermalState::Normal;
    SensorState sensor = SensorState::Valid;
    uint32_t thermalCpuCap = 12;
    int32_t thermalGpuCap = 13;
    uint32_t finalCpuCap = 12;
    int32_t finalGpuCap = 13;
    bool capTightened = false;
    bool capRelaxed = false;
    bool wakeExecutor = false;
    bool skipHold = false;
    bool boostAllowed = true;
    bool alert = false;          // entered the alert state on this update
    bool experimentStopped = false;
    bool generationChanged = false;
    uint32_t generation = 0;
};

static inline void beginSleep(ProtectionState &st)
{
    st.sleeping = true;
    st.boostAllowed = false;
}

static inline void endSleep(ProtectionState &st)
{
    // Wake must resample and obtain a fully valid sample before boost is re-enabled.
    st.sleeping = false;
    st.boostAllowed = false;
}

static inline ProtectionUpdate updateProtection(ProtectionState &st, const SensorSample &s,
                                                 uint64_t nowNs, int32_t limitC,
                                                 bool lowPower, uint32_t generation = 0)
{
    ProtectionUpdate u = {};
    limitC = clampLimitC(limitC);
    const uint32_t prevFinalCpu = st.finalCpuCap;
    const int32_t prevFinalGpu = st.finalGpuCap;

    if (generation != 0u && generation != st.generation) {
        u.generationChanged = true;
        st.generation = generation;
        // A new boot generation invalidates the previous first-valid reference.
        st.lastAnyValidNs = 0;
        st.invalidStreak = 0;
        for (uint32_t d = 0; d < kSensorDomainCount; ++d)
            st.lastValidNs[d] = 0;
        st.stateSinceNs = nowNs;
        st.boostAllowed = false;
    }
    if (st.lastNowNs != 0u && nowNs < st.lastNowNs) {
        // Monotonic time must not go backwards; treat as a new observation base.
        st.lastAnyValidNs = 0;
        for (uint32_t d = 0; d < kSensorDomainCount; ++d)
            st.lastValidNs[d] = 0;
        st.stateSinceNs = nowNs;
    }
    if (st.stateSinceNs == 0u)
        st.stateSinceNs = nowNs;
    st.lastNowNs = nowNs;
    st.lastLimitC = limitC;

    if (s.anyValid) {
        st.lastAnyValidNs = nowNs;
        st.invalidStreak = 0;
        for (uint32_t d = 0; d < kSensorDomainCount; ++d) {
            if (s.validMask & (1u << d))
                st.lastValidNs[d] = nowNs;
        }
    } else if (!st.sleeping) {
        if (st.invalidStreak < 0xFFFFFFFFu)
            st.invalidStreak++;
    }
    st.validMask = s.validMask;
    st.sensor = classifySensor(s.anyValid, s.validMask, kExpectedSensorMask, nowNs,
                               st.lastAnyValidNs, st.lastValidNs, st.stateSinceNs,
                               kDefaultStaleAfterNs, st.invalidStreak);

    // Compute the sample-derived ceiling without ever letting an unhealthy sensor relax it.
    ThermalState trialThr = st.thermal;
    uint32_t trialCpu = st.thermalCpuCap;
    int32_t trialGpu = st.gpuOpp;
    if (s.anyValid) {
        trialThr = stepThermalState(st.thermal, s.overallMc, limitC);
        trialCpu = cpuCapForThermal(trialThr);
        trialGpu = gpuThermalOppStep(st.gpuOpp, trialThr, s.overallMc);
    }

    bool alertNow = false;
    switch (st.sensor) {
        case SensorState::Valid:
            st.thermal = trialThr;
            st.thermalCpuCap = trialCpu;
            st.gpuOpp = trialGpu;
            st.boostAllowed = !st.sleeping && !st.experimentStopped;
            break;
        case SensorState::Partial:
            // Preserve the stricter of the previous ceiling and this partial sample.
            st.thermal = (static_cast<uint32_t>(trialThr) > static_cast<uint32_t>(st.thermal))
                             ? trialThr : st.thermal;
            st.thermalCpuCap = (trialCpu < st.thermalCpuCap) ? trialCpu : st.thermalCpuCap;
            st.gpuOpp = (trialGpu < st.gpuOpp) ? trialGpu : st.gpuOpp;
            st.boostAllowed = false;
            break;
        case SensorState::Stale:
            // Never relax an existing cap; no new boost while stale.
            st.boostAllowed = false;
            break;
        case SensorState::Failed:
            // Pre-verified conservative gear + visible alert + stop experiment.
            st.thermal = ThermalState::Critical;
            st.thermalCpuCap = (cpuCapForThermal(ThermalState::Critical) < st.thermalCpuCap)
                                   ? cpuCapForThermal(ThermalState::Critical) : st.thermalCpuCap;
            st.gpuOpp = (2 < st.gpuOpp) ? 2 : st.gpuOpp;
            st.boostAllowed = false;
            st.experimentStopped = true;
            if (!st.alertLatched) {
                st.alertLatched = true;
                alertNow = true;
            }
            break;
    }

    st.thermalGpuCap = st.gpuOpp;
    st.finalCpuCap = x1e_lowpower::clampCpu(st.thermalCpuCap, lowPower);
    st.finalGpuCap = x1e_lowpower::clampGpu(st.thermalGpuCap, lowPower);

    u.thermal = st.thermal;
    u.sensor = st.sensor;
    u.thermalCpuCap = st.thermalCpuCap;
    u.thermalGpuCap = st.thermalGpuCap;
    u.finalCpuCap = st.finalCpuCap;
    u.finalGpuCap = st.finalGpuCap;
    u.capTightened = (st.finalCpuCap < prevFinalCpu) || (st.finalGpuCap < prevFinalGpu);
    u.capRelaxed = (st.finalCpuCap > prevFinalCpu) || (st.finalGpuCap > prevFinalGpu);
    u.skipHold = u.capTightened;
    u.wakeExecutor = u.capTightened || alertNow || u.generationChanged;
    u.boostAllowed = st.boostAllowed;
    u.alert = alertNow;
    u.experimentStopped = st.experimentStopped;
    u.generation = st.generation;
    return u;
}

// Apply a low-power-mode change using the already classified protection state
// and caps. No TSENS sampling, no I/O: callers must not trigger an extra sensor
// read just to reflect the LPM ceiling.
static inline ProtectionUpdate applyLowPowerCap(ProtectionState &st, bool lowPower)
{
    ProtectionUpdate u = {};
    const uint32_t prevFinalCpu = st.finalCpuCap;
    const int32_t prevFinalGpu = st.finalGpuCap;
    st.finalCpuCap = x1e_lowpower::clampCpu(st.thermalCpuCap, lowPower);
    st.finalGpuCap = x1e_lowpower::clampGpu(st.thermalGpuCap, lowPower);
    u.thermal = st.thermal;
    u.sensor = st.sensor;
    u.thermalCpuCap = st.thermalCpuCap;
    u.thermalGpuCap = st.thermalGpuCap;
    u.finalCpuCap = st.finalCpuCap;
    u.finalGpuCap = st.finalGpuCap;
    u.capTightened = (st.finalCpuCap < prevFinalCpu) || (st.finalGpuCap < prevFinalGpu);
    u.capRelaxed = (st.finalCpuCap > prevFinalCpu) || (st.finalGpuCap > prevFinalGpu);
    u.skipHold = u.capTightened;
    u.wakeExecutor = u.capTightened;
    u.boostAllowed = st.boostAllowed && !st.sleeping && !st.experimentStopped;
    u.experimentStopped = st.experimentStopped;
    u.generation = st.generation;
    u.generationChanged = false;
    u.alert = false;
    return u;
}

// Final send-time enforcement: in the serialized sender context, re-read the cap
// and apply min(max(raw, floor), hardwareMax, thermal/LPM cap). A tightening cap
// skips any hold; a generation change forces immediate recomputation.
struct FinalDemandInput {
    uint32_t raw[3];
    uint32_t floor[3];
    uint32_t hwMaxLvl;
    uint32_t thermalCapLvl;
    bool lowPower;
    uint32_t generation;
    uint32_t expectedGeneration;
    uint32_t prevCapLvl;
    uint32_t newCapLvl;
};

struct FinalDemand {
    uint32_t lvl[3];
    uint32_t effectiveCap;
    bool skipHold;
    bool recompute;
    bool capDropped;
};

static inline uint32_t effectiveCpuCap(uint32_t hwMaxLvl, uint32_t thermalCapLvl, bool lowPower)
{
    if (hwMaxLvl > 12u) hwMaxLvl = 12u;
    uint32_t cap = x1e_lowpower::clampCpu(thermalCapLvl, lowPower);
    if (cap > hwMaxLvl) cap = hwMaxLvl;
    return cap;
}

static inline FinalDemand enforceFinalDemand(const FinalDemandInput &in)
{
    FinalDemand out = {};
    out.effectiveCap = effectiveCpuCap(in.hwMaxLvl, in.thermalCapLvl, in.lowPower);
    out.capDropped = (in.newCapLvl < in.prevCapLvl);
    out.skipHold = out.capDropped;
    out.recompute = out.capDropped || (in.generation != in.expectedGeneration);
    for (uint32_t d = 0; d < 3u; ++d) {
        uint32_t want = in.raw[d];
        if (in.floor[d] > want) want = in.floor[d];
        if (want > out.effectiveCap) want = out.effectiveCap;
        out.lvl[d] = want;
    }
    return out;
}

static inline int32_t effectiveGpuCap(int32_t hwMaxOpp, int32_t thermalCapOpp, bool lowPower)
{
    if (hwMaxOpp < 0) hwMaxOpp = 0;
    int32_t cap = x1e_lowpower::clampGpu(thermalCapOpp, lowPower);
    if (cap < 0) cap = 0;
    if (cap > hwMaxOpp) cap = hwMaxOpp;
    return cap;
}

static inline int32_t clampGpuDemand(int32_t rawDemand, int32_t floorDemand, int32_t hwMaxOpp,
                                     int32_t thermalCapOpp, bool lowPower, bool *outCapDropped = nullptr,
                                     int32_t prevCapOpp = -1)
{
    const int32_t cap = effectiveGpuCap(hwMaxOpp, thermalCapOpp, lowPower);
    if (outCapDropped)
        *outCapDropped = (prevCapOpp >= 0 && cap < prevCapOpp);
    int32_t want = rawDemand;
    if (want < 0) want = 0;
    if (floorDemand > want) want = floorDemand;
    if (want > cap) want = cap;
    if (want < 0) want = 0;
    return want;
}

// Post-send audit for the serialized CPU send paths. A cap/LPM tightening or a
// protection generation change observed during the per-domain writes can leave
// previously written domains above the new ceiling. Callers must reschedule
// the governor executor asynchronously outside the frequency lock (never wait
// in the lock and never spin inside the sender).
struct FinalSendAudit {
    uint32_t startEffectiveCap;
    uint32_t endEffectiveCap;
    uint32_t startGeneration;
    uint32_t endGeneration;
    bool capTightenedDuring;
    bool generationChangedDuring;
    uint32_t appliedLvl[3];
};

static inline bool finalSendNeedsReschedule(const FinalSendAudit &a)
{
    if (a.capTightenedDuring || a.generationChangedDuring)
        return true;
    if (a.endEffectiveCap < a.startEffectiveCap)
        return true;
    if (a.endGeneration != a.startGeneration)
        return true;
    for (uint32_t d = 0; d < 3u; ++d) {
        if (a.appliedLvl[d] > a.endEffectiveCap)
            return true;
    }
    return false;
}

} // namespace x1e_protect
