// SPDX-License-Identifier: MIT
// Clean-room Qualcomm TSENS v2 thermal sensor telemetry for Snapdragon X Elite (X1E80100).
// Hardware addresses and channel assignments verified from X1E80100 Device Tree:
//   tsens0: TM=0x0c271000, SROT=0x0c222000 (CPU cluster 0: ch 1..8 cores, ch 9..10 cpuss0, ch 11 mem, ch 12 video)
//   tsens1: TM=0x0c272000, SROT=0x0c223000 (CPU cluster 1: ch 1..8 cores, ch 9..10 cpuss1)
//   tsens2: TM=0x0c273000, SROT=0x0c224000 (CPU cluster 2: ch 1..8 cores, ch 9..10 cpuss2)
//   tsens3: TM=0x0c274000, SROT=0x0c225000 (NSP ch 1..4, GPUSS ch 5..12)
// TSENS v2 TM register layout:
//   +0x00e4: TM_TRDY (bit 0 = TRDY_FIRST_ROUND_COMPLETE)
//   +0x00a0 + 4*ch: TM_SN_STATUS(ch): bit 21 = VALID, bits [11:0] = signed 12-bit temp in 0.1 degC (100 mC)
#pragma once

#include <stdint.h>

namespace x1e_tsens {

static constexpr uint32_t kNumControllers = 4u;
static constexpr uint64_t kTmPhys[kNumControllers] = {
    0x0c271000ULL, 0x0c272000ULL, 0x0c273000ULL, 0x0c274000ULL
};
static constexpr uint64_t kTmSize = 0x1000ULL;

static constexpr uint32_t kTmSnStatusBase = 0x00a0u;
static constexpr uint32_t kTmTrdyOff      = 0x00e4u;
static constexpr uint32_t kSnValidBit     = (1u << 21);
static constexpr uint32_t kSnTempMask     = 0x0fffu;

struct Snapshot {
    bool valid;
    int32_t clusterMaxMc[3]; // milli-Celsius across per-cluster core sensors ch 1..8
    int32_t cpussMaxMc[3];   // milli-Celsius across shared cpussN sensors ch 9..10
    int32_t gpuMaxMc;        // milli-Celsius across GPUSS ch 5..12 (tsens3)
    int32_t nspMaxMc;        // milli-Celsius across NSP ch 1..4 (tsens3)
    int32_t overallMaxMc;    // max across every sampled channel (core+cpuss+gpu+nsp)
};

static inline int32_t decodeSnStatusMc(uint32_t regVal, bool *outOk)
{
    if ((regVal & kSnValidBit) == 0u) {
        if (outOk) *outOk = false;
        return 0;
    }
    int32_t raw = static_cast<int32_t>(regVal & kSnTempMask);
    if (raw & 0x0800) {
        raw |= static_cast<int32_t>(0xFFFFF000u);
    }
    if (outOk) *outOk = true;
    return raw * 100; // 0.1 C -> milli-Celsius
}

static inline bool readChannelMc(volatile uint8_t *tmBase, uint32_t ch, int32_t *outMc)
{
    if (!tmBase || ch >= 16u)
        return false;
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(tmBase + kTmSnStatusBase + ch * 4u);
    bool ok = false;
    int32_t mc = decodeSnStatusMc(v, &ok);
    // Sanity bounds for real SoC silicon (-30 C .. +140 C)
    if (!ok || mc < -30000 || mc > 140000)
        return false;
    if (outMc) *outMc = mc;
    return true;
}

static inline Snapshot sampleAll(volatile uint8_t *const tmBases[kNumControllers])
{
    Snapshot snap = {};
    for (uint32_t c = 0; c < 3u; ++c) {
        snap.clusterMaxMc[c] = -100000;
        snap.cpussMaxMc[c] = -100000;
    }
    snap.gpuMaxMc = -100000;
    snap.nspMaxMc = -100000;
    snap.overallMaxMc = -100000;

    bool any = false;
    for (uint32_t c = 0; c < 3u; ++c) {
        if (!tmBases[c]) continue;
        // Core sensors ch 1..8 belong exclusively to CPU cluster c. Keep them
        // separate from the shared cpussN die sensors ch 9..10 so a cpuss
        // hotspot does not falsely mark an idle cluster as "hot" for DVFS.
        for (uint32_t ch = 1u; ch <= 8u; ++ch) {
            int32_t mc = 0;
            if (readChannelMc(tmBases[c], ch, &mc)) {
                any = true;
                if (mc > snap.clusterMaxMc[c]) snap.clusterMaxMc[c] = mc;
                if (mc > snap.overallMaxMc) snap.overallMaxMc = mc;
            }
        }
        for (uint32_t ch = 9u; ch <= 10u; ++ch) {
            int32_t mc = 0;
            if (readChannelMc(tmBases[c], ch, &mc)) {
                any = true;
                if (mc > snap.cpussMaxMc[c]) snap.cpussMaxMc[c] = mc;
                if (mc > snap.overallMaxMc) snap.overallMaxMc = mc;
            }
        }
    }
    if (tmBases[3]) {
        for (uint32_t ch = 1u; ch <= 4u; ++ch) {
            int32_t mc = 0;
            if (readChannelMc(tmBases[3], ch, &mc)) {
                any = true;
                if (mc > snap.nspMaxMc) snap.nspMaxMc = mc;
                if (mc > snap.overallMaxMc) snap.overallMaxMc = mc;
            }
        }
        for (uint32_t ch = 5u; ch <= 12u; ++ch) {
            int32_t mc = 0;
            if (readChannelMc(tmBases[3], ch, &mc)) {
                any = true;
                if (mc > snap.gpuMaxMc) snap.gpuMaxMc = mc;
                if (mc > snap.overallMaxMc) snap.overallMaxMc = mc;
            }
        }
    }
    snap.valid = any;
    return snap;
}

// ============================================================================
// Pure-integer per-cluster CPU + independent GPU thermal ceiling policy.
// Design invariants:
//   1. Below limitC (default 95 C), all CPU clusters keep uncapped OPP 12 (3.42 GHz).
//   2. Per-cluster smooth stepped throttling (OPP 12 -> 11 -> 10 -> 9 -> 8 -> 7 -> 6 -> 4 -> 2 -> 1)
//      trims ONLY the hot cluster gently as its own core sensors cross
//      95 / 96.5 / 98 / 99.5 / 101 / 102.5 / 104 / 105.5 / 107 C. Cool clusters stay
//      uncapped at 3.42 GHz.
//   3. GPU thermal ceiling follows GPUSS die temp (snap.gpuMaxMc) with a smooth
//      ladder beginning at 78 C; a CPU hotspot cannot throttle a cool GPU.
//   4. A die-wide emergency cap exists only at hardware-imminent extremes
//      (overall >=115 C -> OPP 2, >=118 C -> OPP 1).
// ============================================================================
struct ThermalPolicyDecision {
    int32_t  overallState      = 0;                 // 0=normal, 1=mild trim, 2=critical
    uint32_t clusterMaxLvl[3]  = { 12u, 12u, 12u }; // per-cluster OPP ceiling (0..12)
    uint32_t globalMaxLvl      = 12u;               // min across clusters (for legacy gov=1/2)
    int32_t  gpuMaxOpp         = 13;                // GPU OPP ceiling (2..13)
};

struct ThermalPolicyState {
    uint32_t clusterMaxLvl[3] = { 12u, 12u, 12u };
    int32_t  overallState     = 0;
    int32_t  gpuMaxOpp        = 13;

    void reset() { *this = ThermalPolicyState{}; }

    static uint32_t ceilingForTemp(int32_t tempMc, int32_t limitMc)
    {
        if (tempMc <= -90000)
            return 12u;
        const int32_t d = tempMc - limitMc;
        if (d >= 12000) return 1u;
        if (d >= 10500) return 2u;
        if (d >= 9000)  return 4u;
        if (d >= 7500)  return 6u;
        if (d >= 6000)  return 7u;
        if (d >= 4500)  return 8u;
        if (d >= 3000)  return 9u;
        if (d >= 1500)  return 10u;
        if (d >= 0)     return 11u;
        return 12u;
    }

    static uint32_t nextHigherClusterLvl(uint32_t lvl)
    {
        switch (lvl) {
        case 1u:  return 2u;
        case 2u:  return 4u;
        case 4u:  return 6u;
        case 6u:  return 7u;
        case 7u:  return 8u;
        case 8u:  return 9u;
        case 9u:  return 10u;
        case 10u: return 11u;
        case 11u: return 12u;
        default:  return 12u;
        }
    }

    static int32_t recoveryMaxMcForLvl(uint32_t lvl, int32_t limitMc)
    {
        // 1.5-3 C hysteresis below each trip threshold before stepping back up.
        switch (lvl) {
        case 12u: return limitMc - 3000;
        case 11u: return limitMc - 1000;
        case 10u: return limitMc + 500;
        case 9u:  return limitMc + 2000;
        case 8u:  return limitMc + 3500;
        case 7u:  return limitMc + 4500;
        case 6u:  return limitMc + 6000;
        case 4u:  return limitMc + 7500;
        case 2u:  return limitMc + 9000;
        default:  return limitMc + 11000;
        }
    }

    static uint32_t stepClusterLimit(uint32_t curLvl, int32_t tempMc, int32_t limitMc)
    {
        if (curLvl > 12u) curLvl = 12u;
        if (tempMc <= -90000)
            return 12u;
        const uint32_t ceilLvl = ceilingForTemp(tempMc, limitMc);
        if (ceilLvl < curLvl)
            return ceilLvl;
        if (curLvl >= 12u)
            return 12u;
        const uint32_t candidate = nextHigherClusterLvl(curLvl);
        if (candidate > ceilLvl)
            return curLvl;
        if (tempMc <= recoveryMaxMcForLvl(candidate, limitMc))
            return candidate;
        return curLvl;
    }

    static int32_t gpuCeilingForTemp(int32_t gpuMc)
    {
        if (gpuMc <= -90000) return 13;
        if (gpuMc >= 101000) return 2;  // 390 MHz
        if (gpuMc >= 98000)  return 4;  // 687 MHz
        if (gpuMc >= 94000)  return 7;  // 925 MHz
        if (gpuMc >= 90000)  return 9;  // 1100 MHz
        if (gpuMc >= 86000)  return 10; // 1175 MHz
        if (gpuMc >= 82000)  return 11; // 1250 MHz
        if (gpuMc >= 78000)  return 12; // 1375 MHz
        return 13;
    }

    static int32_t nextHigherGpuOpp(int32_t opp)
    {
        switch (opp) {
        case 2:  return 4;
        case 4:  return 7;
        case 7:  return 9;
        case 9:  return 10;
        case 10: return 11;
        case 11: return 12;
        case 12: return 13;
        default: return 13;
        }
    }

    static int32_t gpuRecoveryMaxMc(int32_t opp)
    {
        if (opp >= 13) return 74000;
        if (opp == 12) return 76000;
        if (opp == 11) return 80000;
        if (opp == 10) return 84000;
        if (opp == 9)  return 88000;
        if (opp == 7)  return 92000;
        if (opp == 4)  return 96000;
        return 100000;
    }

    static int32_t stepGpuLimit(int32_t curOpp, int32_t gpuMc, int32_t overallMc, int32_t limitMc)
    {
        if (curOpp < 2) curOpp = 2;
        if (curOpp > 13) curOpp = 13;

        int32_t ceilOpp = gpuCeilingForTemp(gpuMc);
        if (gpuMc >= 88000 && overallMc >= limitMc + 9000 && ceilOpp > 9)
            ceilOpp = 9;
        if (ceilOpp < curOpp)
            return ceilOpp;

        if (curOpp >= 13)
            return 13;
        const int32_t candidate = nextHigherGpuOpp(curOpp);
        if (candidate > ceilOpp)
            return curOpp;
        if (gpuMc <= gpuRecoveryMaxMc(candidate))
            return candidate;
        return curOpp;
    }

    ThermalPolicyDecision evaluate(const Snapshot &snap, int32_t limitC)
    {
        ThermalPolicyDecision out{};
        if (limitC < 70) limitC = 70;
        if (limitC > 105) limitC = 105;
        const int32_t limitMc = limitC * 1000;

        if (!snap.valid) {
            out.overallState = overallState;
            out.gpuMaxOpp = gpuMaxOpp;
            out.globalMaxLvl = 12u;
            for (uint32_t d = 0; d < 3u; ++d) {
                out.clusterMaxLvl[d] = clusterMaxLvl[d];
                if (clusterMaxLvl[d] < out.globalMaxLvl)
                    out.globalMaxLvl = clusterMaxLvl[d];
            }
            return out;
        }

        uint32_t minLvl = 12u;
        for (uint32_t d = 0; d < 3u; ++d) {
            int32_t effTempMc = snap.clusterMaxMc[d];
            // Include shared cpussN die sensors (ch 9..10) with a 3 C headroom margin so
            // cool cores stay uncapped at 3.42 GHz when cpuss is 95-97.9 C, while cpuss >= 98 C
            // smoothly engages per-cluster stepped throttling instead of running unprotected.
            if (snap.cpussMaxMc[d] > -90000) {
                const int32_t cpussAdjMc = snap.cpussMaxMc[d] - 3000;
                if (cpussAdjMc > effTempMc)
                    effTempMc = cpussAdjMc;
            }
            clusterMaxLvl[d] = stepClusterLimit(clusterMaxLvl[d], effTempMc, limitMc);
            if (snap.overallMaxMc >= 118000 && clusterMaxLvl[d] > 1u)
                clusterMaxLvl[d] = 1u;
            else if (snap.overallMaxMc >= 115000 && clusterMaxLvl[d] > 2u)
                clusterMaxLvl[d] = 2u;
            out.clusterMaxLvl[d] = clusterMaxLvl[d];
            if (clusterMaxLvl[d] < minLvl)
                minLvl = clusterMaxLvl[d];
        }
        out.globalMaxLvl = minLvl;

        const bool hot = (snap.overallMaxMc >= limitMc) || (minLvl < 12u);
        if (minLvl <= 4u)       overallState = 2;
        else if (hot)           overallState = 1;
        else                    overallState = 0;
        out.overallState = overallState;

        gpuMaxOpp = stepGpuLimit(gpuMaxOpp, snap.gpuMaxMc, snap.overallMaxMc, limitMc);
        out.gpuMaxOpp = gpuMaxOpp;
        return out;
    }
};

static constexpr bool isValidTempMc(int32_t tempMc)
{
    return tempMc > -90000;
}

static inline int32_t maxCpuClusterMc(const Snapshot &snap)
{
    int32_t maxMc = -100000;
    for (uint32_t c = 0u; c < 3u; ++c) {
        if (isValidTempMc(snap.clusterMaxMc[c]) && snap.clusterMaxMc[c] > maxMc)
            maxMc = snap.clusterMaxMc[c];
    }
    return maxMc;
}

static constexpr uint32_t cpuSpeedLimitPercent(uint32_t globalMaxLvl)
{
    switch (globalMaxLvl) {
        case 0u:  return 21u;
        case 1u:  return 24u;
        case 2u:  return 29u;
        case 3u:  return 35u;
        case 4u:  return 42u;
        case 5u:  return 49u;
        case 6u:  return 56u;
        case 7u:  return 65u;
        case 8u:  return 74u;
        case 9u:  return 79u;
        case 10u: return 87u;
        case 11u: return 93u;
        default:  return 100u;
    }
}

static constexpr uint32_t gpuPerformanceLimitPercent(int32_t gpuMaxOpp)
{
    if (gpuMaxOpp >= 11) return 100u;
    switch (gpuMaxOpp) {
        case 10: return 94u;
        case 9:  return 88u;
        case 8:  return 80u;
        case 7:  return 74u;
        case 6:  return 64u;
        case 5:  return 60u;
        case 4:  return 55u;
        case 3:  return 44u;
        default: return 31u;
    }
}

} // namespace x1e_tsens
