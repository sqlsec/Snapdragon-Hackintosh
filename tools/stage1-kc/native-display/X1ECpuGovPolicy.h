// SPDX-License-Identifier: MIT
// Clean-room battery-aware CPU cluster DVFS policy & lockless residency observability
// for X1E80100 / X1P-64-100 Oryon clusters (host-tested without IOKit).
#pragma once

#include <stdint.h>
#include "X1EPowerState.h"

namespace x1e_cpugov {

static constexpr uint32_t kNumClusters      = 3u;
static constexpr uint32_t kNumLevels        = 13u; // levels 0..12
static constexpr uint32_t kMaxLevel         = 12u;
static constexpr uint32_t kEClusterIdx      = 2u;  // ADT marks trailing cores (cluster 2) as 'E' for sched_amp
static constexpr uint32_t kTraceRingSize    = 64u;

static constexpr uint32_t kOppKhz[kNumLevels] = {
     710400u,  806400u,  998400u, 1190400u, 1420800u, 1670400u, 1920000u,
    2188800u, 2515200u, 2745600u, 2976000u, 3206400u, 3417600u
};

enum BoostReason : uint32_t {
    kReasonLoad        = 0u,
    kReasonInputBoost  = 1u,
    kReasonAnimBoost   = 2u,
    kReasonIoBoost     = 3u,
    kReasonUiActive    = 4u,
    kReasonThermalCap  = 5u,
    kReasonEClusterCap = 6u,
    kReasonCount       = 7u,
};

static inline const char *reasonName(uint32_t r)
{
    switch (r) {
        case kReasonLoad:        return "load";
        case kReasonInputBoost:  return "input";
        case kReasonAnimBoost:   return "anim";
        case kReasonIoBoost:     return "io";
        case kReasonUiActive:    return "ui";
        case kReasonThermalCap:  return "therm";
        case kReasonEClusterCap: return "ecap";
        default:                 return "?";
    }
}

struct GovInputs {
    uint32_t maxU[kNumClusters] = {};
    uint32_t sumU[kNumClusters] = {};
    uint32_t totalBusyPct       = 0u;
    uint32_t busiestCluster     = 0u;
    uint32_t top1Cluster        = 0u;
    uint32_t top2Cluster        = 1u;
    bool     uiActive           = false;
    bool     inputBoost         = false;
    bool     animBoost          = false;
    bool     ioBoost            = false;
    uint32_t ioBoostLvl         = 12u;
    uint32_t thermalMaxLvl      = kMaxLevel;
    x1e_power::EffectiveMode mode = x1e_power::kModePerformance;
};

struct ClusterDecision {
    uint32_t targetLvl = 0u;
    uint32_t reason    = kReasonLoad;
};

static inline ClusterDecision decideClusterTarget(uint32_t d, const GovInputs &in)
{
    ClusterDecision out{};
    if (d >= kNumClusters)
        return out;

    const uint32_t mU = in.maxU[d];
    const uint32_t sU = in.sumU[d];
    const bool uiBoost = in.inputBoost || in.animBoost;
    uint32_t lvl = 0u;
    uint32_t reason = kReasonLoad;

    if (in.mode == x1e_power::kModePerformance) {
        // AC / Performance profile: exact mainline behavior (zero AC benchmark regression).
        const uint32_t fullThr = uiBoost ? 25u : 40u;
        if (mU >= fullThr || sU >= 75u || (in.totalBusyPct >= 75u && d == in.busiestCluster)) {
            lvl = 12u; // 3417600 kHz
        } else if (mU >= 45u) {
            lvl = 10u; // 2976000 kHz
        } else if (mU >= 35u) {
            lvl = 8u;  // 2515200 kHz
        } else if (mU >= 25u) {
            lvl = 6u;  // 1920000 kHz
        } else if (mU >= 18u) {
            lvl = 5u;  // 1670400 kHz
        } else if (mU >= 12u) {
            lvl = 3u;  // 1190400 kHz
        } else if (mU >= 6u) {
            lvl = 2u;  // 998400 kHz
        } else if (mU >= 3u) {
            lvl = 1u;  // 806400 kHz
        }
        if (uiBoost) {
            const uint32_t uiReason = in.inputBoost ? kReasonInputBoost : kReasonAnimBoost;
            const uint32_t busyThr = in.inputBoost ? 60u : 50u;
            if (in.totalBusyPct >= busyThr) {
                if ((d == in.top1Cluster || d == in.top2Cluster) && lvl < 12u) {
                    lvl = 12u;
                    reason = uiReason;
                } else if (lvl < 10u) {
                    lvl = 10u;
                    reason = uiReason;
                }
            } else if ((d == in.top1Cluster || d == in.top2Cluster) && lvl < 10u) {
                lvl = 10u;
                reason = uiReason;
            } else if (lvl < 5u) {
                lvl = 5u;
                reason = uiReason;
            }
        } else if (in.uiActive && d == in.busiestCluster && lvl < 5u) {
            lvl = 5u;
            reason = kReasonUiActive;
        }
        if (in.ioBoost && mU >= 5u && lvl < in.ioBoostLvl) {
            lvl = in.ioBoostLvl;
            reason = kReasonIoBoost;
        }
    } else if (in.mode == x1e_power::kModeEfficiency) {
        // Battery / Efficiency profile: smooth progressive curve with 12-core aware
        // thresholds so light browsing/video stays in 0.71-1.92 GHz while genuine
        // sustained or chip-wide multi-core workloads still unlock full 3.42 GHz.
        if (mU >= 88u || sU >= 220u || (in.totalBusyPct >= 450u && d == in.busiestCluster)) {
            lvl = 12u; // 3417600 kHz
        } else if (mU >= 70u || sU >= 165u) {
            lvl = 10u; // 2976000 kHz
        } else if (mU >= 56u) {
            lvl = 8u;  // 2515200 kHz
        } else if (mU >= 42u) {
            lvl = 6u;  // 1920000 kHz
        } else if (mU >= 28u) {
            lvl = 5u;  // 1670400 kHz
        } else if (mU >= 18u) {
            lvl = 3u;  // 1190400 kHz
        } else if (mU >= 9u) {
            lvl = 2u;  // 998400 kHz
        } else if (mU >= 4u) {
            lvl = 1u;  // 806400 kHz
        }

        // Single-cluster UI floor on top1Cluster only (keeps idle sibling clusters at 710 MHz).
        if (uiBoost && d == in.top1Cluster) {
            const uint32_t uiReason = in.inputBoost ? kReasonInputBoost : kReasonAnimBoost;
            const uint32_t uiFloor = (in.totalBusyPct >= 80u) ? 6u : 5u; // 1.92 or 1.67 GHz
            if (lvl < uiFloor) {
                lvl = uiFloor;
                reason = uiReason;
            }
        } else if (in.uiActive && d == in.busiestCluster && lvl < 3u) {
            lvl = 3u; // 1.19 GHz gentle UI floor
            reason = kReasonUiActive;
        }

        // Moderate storage I/O floor (max 1.67 GHz on battery instead of 3.42 GHz).
        if (in.ioBoost && mU >= 5u) {
            const uint32_t effIo = (in.ioBoostLvl < 5u) ? in.ioBoostLvl : 5u;
            if (lvl < effIo) {
                lvl = effIo;
                reason = kReasonIoBoost;
            }
        }

        // Topology-aware E-cluster cap: keep macOS UTILITY/BACKGROUND work (cluster 2)
        // in Oryon's efficiency band (<= 1.67 GHz) unless genuine multi-core load spans the SoC.
        if (d == kEClusterIdx && in.totalBusyPct < 450u && sU < 260u && lvl > 5u) {
            lvl = 5u;
            reason = kReasonEClusterCap;
        }
    } else {
        // Low-Power profile: strong battery conservation while staying responsive.
        if (mU >= 90u || sU >= 240u) {
            lvl = 10u; // 2976000 kHz
        } else if (mU >= 72u || sU >= 170u) {
            lvl = 8u;  // 2515200 kHz
        } else if (mU >= 52u) {
            lvl = 6u;  // 1920000 kHz
        } else if (mU >= 34u) {
            lvl = 4u;  // 1420800 kHz
        } else if (mU >= 18u) {
            lvl = 3u;  // 1190400 kHz
        } else if (mU >= 9u) {
            lvl = 2u;  // 998400 kHz
        } else if (mU >= 4u) {
            lvl = 1u;  // 806400 kHz
        }

        if (uiBoost && d == in.top1Cluster && lvl < 3u) {
            lvl = 3u; // 1.19 GHz
            reason = in.inputBoost ? kReasonInputBoost : kReasonAnimBoost;
        }
        if (in.ioBoost && mU >= 5u) {
            const uint32_t lpIo = (in.ioBoostLvl < 3u) ? in.ioBoostLvl : 3u;
            if (lvl < lpIo) {
                lvl = lpIo;
                reason = kReasonIoBoost;
            }
        }
        if (d == kEClusterIdx && in.totalBusyPct < 480u && sU < 280u && lvl > 3u) {
            lvl = 3u; // 1.19 GHz cap for background cluster
            reason = kReasonEClusterCap;
        }
    }

    if (lvl > kMaxLevel)
        lvl = kMaxLevel;
    const uint32_t thermCap = (in.thermalMaxLvl > kMaxLevel) ? kMaxLevel : in.thermalMaxLvl;
    if (lvl > thermCap) {
        lvl = thermCap;
        reason = kReasonThermalCap;
    }

    out.targetLvl = lvl;
    out.reason = reason;
    return out;
}

static inline uint32_t pollIntervalMs(x1e_power::EffectiveMode mode,
                                      bool boosted,
                                      bool active,
                                      bool deepIdle = false)
{
    if (mode == x1e_power::kModePerformance)
        return boosted ? 8u : 16u;
    if (mode == x1e_power::kModeEfficiency)
        return boosted ? 16u : (active ? 24u : (deepIdle ? 150u : 40u));
    return boosted ? 24u : (active ? 40u : (deepIdle ? 200u : 50u));
}

static inline uint32_t lidPollIntervalMs(bool steady)
{
    return steady ? 150u : 50u;
}

static inline uint32_t holdTicksForRaise(x1e_power::EffectiveMode mode, bool uiBoost)
{
    if (mode == x1e_power::kModePerformance)
        return uiBoost ? 16u : 6u;
    if (mode == x1e_power::kModeEfficiency)
        return uiBoost ? 4u : 2u;
    return uiBoost ? 2u : 1u;
}

// Anti-oscillation load smoother & sustained-demand turbo gate for Battery / Low-Power.
// On AC (Performance), acts as a zero-latency transparent passthrough.
struct ClusterSmoother {
    static constexpr uint32_t kNonTurboCapLvl  = 7u; // 2188800 kHz
    static constexpr uint32_t kInstantUiCapLvl = 6u; // 1920000 kHz (instant UI responsiveness)

    uint32_t ewmaMaxU[kNumClusters]    = {};
    uint32_t ewmaSumU[kNumClusters]    = {};
    uint8_t  turboStreak[kNumClusters] = {};
    bool     initialized               = false;

    void reset() {
        initialized = false;
        for (uint32_t d = 0; d < kNumClusters; ++d) {
            ewmaMaxU[d] = 0u;
            ewmaSumU[d] = 0u;
            turboStreak[d] = 0u;
        }
    }

    void filter(x1e_power::EffectiveMode mode,
                const uint32_t rawMaxU[kNumClusters],
                const uint32_t rawSumU[kNumClusters],
                uint32_t outMaxU[kNumClusters],
                uint32_t outSumU[kNumClusters]) {
        if (mode == x1e_power::kModePerformance || !initialized) {
            for (uint32_t d = 0; d < kNumClusters; ++d) {
                ewmaMaxU[d] = rawMaxU[d];
                ewmaSumU[d] = rawSumU[d];
                outMaxU[d]  = rawMaxU[d];
                outSumU[d]  = rawSumU[d];
                if (mode == x1e_power::kModePerformance)
                    turboStreak[d] = 0u;
            }
            initialized = true;
            return;
        }
        // 50/50 EWMA damps isolated 1-tick (24 ms) timer spikes while converging
        // to sustained load within 3 ticks (~60-72 ms).
        for (uint32_t d = 0; d < kNumClusters; ++d) {
            ewmaMaxU[d] = (ewmaMaxU[d] + rawMaxU[d] + 1u) >> 1;
            ewmaSumU[d] = (ewmaSumU[d] + rawSumU[d] + 1u) >> 1;
            outMaxU[d]  = ewmaMaxU[d];
            outSumU[d]  = ewmaSumU[d];
        }
    }

    uint32_t stepUp(uint32_t d, x1e_power::EffectiveMode mode, uint32_t curLvl, uint32_t wantLvl) {
        if (d >= kNumClusters || mode == x1e_power::kModePerformance)
            return wantLvl;
        // Require >= 5 consecutive high-demand ticks (~120 ms) before crossing 2.19 GHz into
        // Oryon's high-voltage turbo cliff, damping short foreground/telemetry bursts on battery.
        if (wantLvl > kNonTurboCapLvl) {
            if (turboStreak[d] < 255u)
                ++turboStreak[d];
            if (turboStreak[d] < 5u)
                wantLvl = kNonTurboCapLvl;
        } else {
            turboStreak[d] = 0u;
        }
        if (wantLvl <= curLvl)
            return wantLvl;
        // Instant jump up to 1.92 GHz for crisp UI; smooth +2 OPP/tick ramp above 1.92 GHz.
        if (wantLvl <= kInstantUiCapLvl)
            return wantLvl;
        const uint32_t floorStep = (curLvl + 2u > kInstantUiCapLvl) ? (curLvl + 2u) : kInstantUiCapLvl;
        return (wantLvl > floorStep) ? floorStep : wantLvl;
    }
};

// Lockless per-cluster residency & flight-recorder transition telemetry.
struct TransitionEvent {
    uint32_t uptimeMs;
    uint8_t  cluster;
    uint8_t  fromLvl;
    uint8_t  toLvl;
    uint8_t  reason;
    uint8_t  maxU;
    uint8_t  mode;
    uint16_t reserved;
};

struct Telemetry {
    uint64_t oppTimeNs[kNumClusters][kNumLevels] = {};
    uint64_t modeTimeNs[x1e_power::kModeCount]   = {};
    uint64_t reasonCounts[kReasonCount]          = {};
    uint64_t govTicks                            = 0ULL;
    uint64_t freqChanges                         = 0ULL;
    uint64_t lastSampleNs                        = 0ULL;
    TransitionEvent trace[kTraceRingSize]        = {};
    uint32_t traceHead                           = 0u;
    uint32_t traceCount                          = 0u;
    ClusterSmoother smoother                     = {};

    void recordSlice(const uint32_t curLvls[kNumClusters], x1e_power::EffectiveMode mode, uint64_t nowNs) {
        ++govTicks;
        if (lastSampleNs != 0ULL && nowNs > lastSampleNs) {
            uint64_t dt = nowNs - lastSampleNs;
            // Clamp huge sleep gaps so S2Idle suspend doesn't distort active residency.
            if (dt > 5000000000ULL)
                dt = 0ULL;
            if (dt > 0ULL) {
                const uint32_t m = static_cast<uint32_t>(mode);
                if (m < x1e_power::kModeCount)
                    modeTimeNs[m] += dt;
                for (uint32_t d = 0; d < kNumClusters; ++d) {
                    const uint32_t l = (curLvls[d] < kNumLevels) ? curLvls[d] : kMaxLevel;
                    oppTimeNs[d][l] += dt;
                }
            }
        }
        lastSampleNs = nowNs;
    }

    void recordTransition(uint32_t uptimeMs, uint32_t cluster, uint32_t fromLvl, uint32_t toLvl,
                          uint32_t reason, uint32_t maxU, x1e_power::EffectiveMode mode) {
        if (cluster >= kNumClusters)
            return;
        ++freqChanges;
        if (reason < kReasonCount)
            ++reasonCounts[reason];
        auto &ev = trace[traceHead % kTraceRingSize];
        ev.uptimeMs = uptimeMs;
        ev.cluster  = static_cast<uint8_t>(cluster);
        ev.fromLvl  = static_cast<uint8_t>(fromLvl);
        ev.toLvl    = static_cast<uint8_t>(toLvl);
        ev.reason   = static_cast<uint8_t>(reason);
        ev.maxU     = static_cast<uint8_t>(maxU > 255u ? 255u : maxU);
        ev.mode     = static_cast<uint8_t>(mode);
        ev.reserved = 0u;
        ++traceHead;
        if (traceCount < kTraceRingSize)
            ++traceCount;
    }

    uint32_t avgKhz(uint32_t cluster) const {
        if (cluster >= kNumClusters)
            return 0u;
        uint64_t totalNs = 0ULL;
        uint64_t weighted = 0ULL;
        for (uint32_t l = 0; l < kNumLevels; ++l) {
            const uint64_t ns = oppTimeNs[cluster][l];
            totalNs += ns;
            // Divide by 1000 before multiply to prevent overflow over multi-day uptimes.
            weighted += (ns / 1000ULL) * static_cast<uint64_t>(kOppKhz[l]);
        }
        if (totalNs < 1000ULL)
            return 0u;
        return static_cast<uint32_t>(weighted / (totalNs / 1000ULL));
    }
};

} // namespace x1e_cpugov
