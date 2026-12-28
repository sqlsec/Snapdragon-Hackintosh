// SPDX-License-Identifier: BSD-2-Clause-Patent
// YOGA 83ED R0 DVFS telemetry: preallocated single-writer residency accounting,
// seqlock snapshots and pure decision-classification helpers shared by the
// production CPU governor and GPU DCVS thread.
//
// No allocation, no I/O, no locks, no logging in the hot path. Counters are
// fixed-size per producer; readers only copy a consistent snapshot.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace x1e_diag {

static constexpr uint32_t kSnapVersion = 1u;

struct SnapHeader {
    uint32_t version;
    uint32_t length;
    uint64_t seq;
    uint64_t timeNs;
    uint64_t dropped;
};

// Reader-counted double-buffer snapshot cell. The writer never blocks: it only
// writes the non-published slot when no reader is pinning it; otherwise it
// counts a dropped sample and skips. Readers pin the published slot before
// copying and revalidate the published index, so a non-atomic T is never read
// while the writer modifies the same slot and every snapshot is consistent.
template <typename T>
struct SnapshotSlot {
    volatile uint32_t readers;
    T data;
};

template <typename T>
struct SnapshotCell {
    SnapshotSlot<T> slots[2];
    // 0 = never published, 1 = slot 0 published, 2 = slot 1 published.
    // Encoding "not published" in the same atomic means a zero-initialised
    // cell can never report an uninitialised slot as a valid snapshot.
    volatile uint32_t published;
    volatile uint64_t seqCounter;
    volatile uint64_t dropped;

    void init()
    {
        __atomic_store_n(&published, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&seqCounter, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&dropped, 0ULL, __ATOMIC_RELEASE);
        for (uint32_t i = 0; i < 2u; ++i) {
            __atomic_store_n(&slots[i].readers, 0u, __ATOMIC_RELEASE);
            slots[i].data = T{};
        }
    }

    void noteDrop()
    {
        __atomic_fetch_add(&dropped, 1ULL, __ATOMIC_RELAXED);
    }

    bool publish(T &v, uint64_t timeNs)
    {
        // Writer owns the unpublished slot. ARM ordering: check the readers
        // count with acquire semantics (a reader's decrement is a release RMW),
        // write the slot, then a release fence + release store publishes it so
        // a reader's acquire load can only observe complete data.
        const uint32_t pub = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
        const uint32_t idx = (pub == 1u) ? 1u : 0u;
        if (__atomic_load_n(&slots[idx].readers, __ATOMIC_ACQUIRE) != 0u) {
            noteDrop();
            return false;
        }
        // Write directly into the owned slot (no extra stack copy in the timer
        // path), then stamp the header before publishing.
        slots[idx].data = v;
        slots[idx].data.header.version = kSnapVersion;
        slots[idx].data.header.length = static_cast<uint32_t>(sizeof(T));
        slots[idx].data.header.seq = __atomic_add_fetch(&seqCounter, 1ULL, __ATOMIC_RELAXED);
        slots[idx].data.header.timeNs = timeNs;
        slots[idx].data.header.dropped = __atomic_load_n(&dropped, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&published, idx + 1u, __ATOMIC_RELEASE);
        return true;
    }

    bool read(T *out, uint32_t retries = 8u) const
    {
        if (!out) return false;
        for (uint32_t i = 0; i < retries; ++i) {
            const uint32_t pub = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
            if (pub == 0u) return false; // not published yet: never report valid
            if (pub > 2u) continue;
            const uint32_t idx = pub - 1u;
            // Pin the slot before copying; the writer checks this count with
            // acquire semantics before reusing the slot.
            volatile uint32_t *rd = const_cast<volatile uint32_t *>(&slots[idx].readers);
            __atomic_fetch_add(rd, 1u, __ATOMIC_ACQ_REL);
            // Revalidate after pinning. If a writer published the other slot
            // meanwhile, retry. The pin + writer's reader check ensure the
            // slot cannot be overwritten while this reader copies it.
            if (__atomic_load_n(&published, __ATOMIC_ACQUIRE) != pub) {
                __atomic_fetch_sub(rd, 1u, __ATOMIC_RELEASE);
                continue;
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            *out = slots[idx].data;
            __atomic_thread_fence(__ATOMIC_RELEASE);
            __atomic_fetch_sub(rd, 1u, __ATOMIC_RELEASE);
            return true;
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// Residency ledger: one writer per producer, fixed slots per boot generation.
// Every interval is attributed to the PREVIOUS successful request. No-vote /
// no-send intervals never update the last successful levels; before the first
// success the interval is first-unknown, and after a failed request it is
// failure-unknown until the next success.
// ---------------------------------------------------------------------------
static constexpr uint32_t kMaxGenerations = 4u;
static constexpr uint32_t kResidencyCpuClusters = 3u;
static constexpr uint32_t kResidencyCpuLevels = 13u; // CPU OPP levels 0..12
static constexpr uint32_t kResidencyGpuOpps = 14u;   // GPU OPP 0..13
static constexpr uint32_t kResidencyGpuBwLevels = 9u; // BW indices 0..8

enum class ResidencyEvent : uint32_t {
    kNone = 0u,
    kSuccess = 1u,
    kFailure = 2u,
};

struct ResidencyLevels {
    bool cpuValid;
    uint32_t cpuLvl[kResidencyCpuClusters];
    bool gpuValid;
    uint32_t gpuOpp;
    uint32_t gpuBw;
};

struct GenResidency {
    bool active;
    uint32_t generation;
    uint64_t awakeNs;           // non-sleep observed time
    uint64_t sleepNs;           // separately accumulated sleep time
    uint64_t firstUnknownNs;    // before the first successful request in this generation
    uint64_t failureUnknownNs;  // after a failed request until the next success
    uint64_t residentNs;        // attributed to the previous successful request
    uint64_t lastTickNs;
    uint64_t lastSuccessNs;
    uint64_t successes;
    uint64_t failures;
    bool hasSuccess;
    bool lastFailed;
    bool hasCpuLevels;
    uint32_t lastCpuLvl[kResidencyCpuClusters];
    bool hasGpuLevels;
    uint32_t lastGpuOpp;
    uint32_t lastGpuBw;
    uint64_t cpuLvlNs[kResidencyCpuClusters][kResidencyCpuLevels];
    uint64_t gpuOppNs[kResidencyGpuOpps];
    uint64_t gpuBwNs[kResidencyGpuBwLevels];
};

struct ResidencyTracker {
    GenResidency gens[kMaxGenerations];
    uint32_t current;
    uint32_t droppedGenerations;
};

static inline void residencyInit(ResidencyTracker &t)
{
    t = {};
}

static inline int residencyBeginGeneration(ResidencyTracker &t, uint32_t generation, uint64_t nowNs)
{
    for (uint32_t i = 0; i < kMaxGenerations; ++i) {
        if (t.gens[i].active && t.gens[i].generation == generation) {
            t.current = i;
            return static_cast<int>(i);
        }
    }
    uint32_t slot = kMaxGenerations;
    for (uint32_t i = 0; i < kMaxGenerations; ++i) {
        if (!t.gens[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == kMaxGenerations) {
        slot = t.current % kMaxGenerations;
        t.droppedGenerations++;
    }
    GenResidency g = {};
    g.active = true;
    g.generation = generation;
    g.lastTickNs = nowNs;
    t.gens[slot] = g;
    t.current = slot;
    return static_cast<int>(slot);
}

static inline GenResidency &residencyCurrent(ResidencyTracker &t)
{
    return t.gens[t.current];
}

// Attribute one settled interval using the state before the current event.
static inline void residencyAttribute(GenResidency &g, uint64_t dtNs)
{
    if (dtNs == 0u) return;
    if (g.lastFailed) {
        // Includes a failure before the first success: the request failed, so
        // the following interval is failure-unknown (still no level buckets).
        g.failureUnknownNs += dtNs;
    } else if (!g.hasSuccess) {
        g.firstUnknownNs += dtNs;
    } else {
        g.residentNs += dtNs;
        if (g.hasCpuLevels) {
            for (uint32_t d = 0; d < kResidencyCpuClusters; ++d) {
                const uint32_t lvl = g.lastCpuLvl[d];
                if (lvl < kResidencyCpuLevels)
                    g.cpuLvlNs[d][lvl] += dtNs;
            }
        }
        if (g.hasGpuLevels) {
            if (g.lastGpuOpp < kResidencyGpuOpps)
                g.gpuOppNs[g.lastGpuOpp] += dtNs;
            if (g.lastGpuBw < kResidencyGpuBwLevels)
                g.gpuBwNs[g.lastGpuBw] += dtNs;
        }
    }
}

// Settle one interval. `awakeDeltaNs` excludes sleep; `sleepDeltaNs` is split out.
// The interval ending at this call is attributed to the previous state (previous
// successful request, failure-unknown or first-unknown) before `event` applies.
static inline void residencyTick(ResidencyTracker &t, uint64_t nowNs,
                                 uint64_t awakeDeltaNs, uint64_t sleepDeltaNs,
                                 ResidencyEvent event, const ResidencyLevels *levels)
{
    GenResidency &g = t.gens[t.current];
    if (!g.active) {
        residencyBeginGeneration(t, g.generation, nowNs);
        return;
    }
    g.sleepNs += sleepDeltaNs;
    g.awakeNs += awakeDeltaNs;
    residencyAttribute(g, awakeDeltaNs);

    if (event == ResidencyEvent::kSuccess) {
        g.hasSuccess = true;
        g.lastFailed = false;
        g.lastSuccessNs = nowNs;
        g.successes++;
        if (levels) {
            if (levels->cpuValid) {
                g.hasCpuLevels = true;
                for (uint32_t d = 0; d < kResidencyCpuClusters; ++d)
                    g.lastCpuLvl[d] = levels->cpuLvl[d];
            }
            if (levels->gpuValid) {
                g.hasGpuLevels = true;
                g.lastGpuOpp = levels->gpuOpp;
                g.lastGpuBw = levels->gpuBw;
            }
        }
    } else if (event == ResidencyEvent::kFailure) {
        g.failures++;
        g.lastFailed = true;
    }
    g.lastTickNs = nowNs;
}

// Read a consistent copy including the still-open awake interval (no mutation).
// The open interval is attributed with the same previous-success rules.
static inline bool residencyRead(const ResidencyTracker &t, uint32_t slot, uint64_t openAwakeNs,
                                 GenResidency *out)
{
    if (!out || slot >= kMaxGenerations || !t.gens[slot].active)
        return false;
    GenResidency g = t.gens[slot];
    g.awakeNs += openAwakeNs;
    residencyAttribute(g, openAwakeNs);
    *out = g;
    return true;
}

static inline bool residencyValid(const GenResidency &g)
{
    return g.residentNs + g.firstUnknownNs + g.failureUnknownNs == g.awakeNs;
}

// Accumulate sleep time without touching awake/residency buckets (sleep is
// reported separately and never inflates the awake denominator).
static inline void residencySleep(ResidencyTracker &t, uint64_t nowNs, uint64_t sleepDeltaNs)
{
    if (t.current >= kMaxGenerations || !t.gens[t.current].active)
        return;
    GenResidency &g = t.gens[t.current];
    g.sleepNs += sleepDeltaNs;
    g.lastTickNs = nowNs;
}

// ---------------------------------------------------------------------------
// CPU decision classification and record.
// ---------------------------------------------------------------------------
enum CpuDiagFlags : uint32_t {
    kCpuFlagConditionHit = 0x1u,      // a threshold / floor condition fired
    kCpuFlagTargetChanged = 0x2u,     // final request differs from last applied level
    kCpuFlagFinallyConstrained = 0x4u // cap/thermal clamped the post-floor demand down
};

static inline uint32_t classifyCpuDecision(uint32_t rawTarget, uint32_t floorTarget,
                                           uint32_t finalRequest, uint32_t prevApplied,
                                           bool conditionHit)
{
    uint32_t flags = 0;
    const uint32_t desired = (floorTarget > rawTarget) ? floorTarget : rawTarget;
    if (conditionHit) flags |= kCpuFlagConditionHit;
    if (finalRequest != prevApplied) flags |= kCpuFlagTargetChanged;
    if (finalRequest < desired) flags |= kCpuFlagFinallyConstrained;
    return flags;
}

// CPU target reasons recorded per cluster (diagnostic only; never alters policy).
enum CpuTargetReasonBits : uint32_t {
    kCpuReasonBaseFull      = 1u << 0,  // maxU >= 40
    kCpuReasonBaseSum75     = 1u << 1,  // cluster sum >= 75
    kCpuReasonBaseTotal75   = 1u << 2,  // global sum >= 75 on busiest cluster
    kCpuReasonBaseMax35     = 1u << 3,
    kCpuReasonBaseMax25     = 1u << 4,
    kCpuReasonBaseMax18     = 1u << 5,
    kCpuReasonBaseMax12     = 1u << 6,
    kCpuReasonBaseMax6      = 1u << 7,
    kCpuReasonBaseMax3      = 1u << 8,
    kCpuReasonUiMax25       = 1u << 9,  // UI boost lowers base full threshold to 25
    kCpuReasonUiBusyTop     = 1u << 10,
    kCpuReasonUiBusyOther   = 1u << 11,
    kCpuReasonUiTopFloor    = 1u << 12,
    kCpuReasonUiOtherFloor  = 1u << 13,
    kCpuReasonUiActiveFloor = 1u << 14,
    kCpuReasonIoFloor       = 1u << 15,
};

struct CpuTargetInput {
    uint32_t maxU;
    uint32_t sumU;
    uint32_t activeCount;
    uint32_t totalBusyPct;
    bool uiActive;
    bool inputBoost;
    bool animBoost;
    bool isBusiest;
    bool isTop1;
    bool isTop2;
    bool ioBoost;
    uint32_t ioBoostLvl;
};

struct CpuTargetSplit {
    uint32_t baseTarget;  // load-only base demand, before UI/input and I/O floors
    uint32_t uiFloor;     // UI/input floor (threshold + busy/top floors)
    uint32_t uiTarget;    // max(baseTarget, uiFloor)
    uint32_t ioFloor;     // storage I/O floor (0 if inactive)
    uint32_t floorTarget; // max(uiTarget, ioFloor), before cap
    uint32_t reasonMask;
};

// Decomposes the existing governor target into base demand, UI/input floor and
// I/O floor without changing the resulting `floorTarget`.
static inline CpuTargetSplit evaluateCpuTarget(const CpuTargetInput &in)
{
    CpuTargetSplit out = {};
    const bool uiBoost = in.inputBoost || in.animBoost;
    uint32_t base = 0u;
    uint32_t reasons = 0u;
    if (in.maxU >= 40u || in.sumU >= 75u ||
        (in.totalBusyPct >= 75u && in.isBusiest)) {
        base = 12u;
        if (in.maxU >= 40u) reasons |= kCpuReasonBaseFull;
        if (in.sumU >= 75u) reasons |= kCpuReasonBaseSum75;
        if (in.totalBusyPct >= 75u && in.isBusiest) reasons |= kCpuReasonBaseTotal75;
    } else if (in.maxU >= 45u) {
        base = 10u;
    } else if (in.maxU >= 35u) {
        base = 8u;
        reasons |= kCpuReasonBaseMax35;
    } else if (in.maxU >= 25u) {
        base = 6u;
        reasons |= kCpuReasonBaseMax25;
    } else if (in.maxU >= 18u) {
        base = 5u;
        reasons |= kCpuReasonBaseMax18;
    } else if (in.maxU >= 12u) {
        base = 3u;
        reasons |= kCpuReasonBaseMax12;
    } else if (in.maxU >= 6u) {
        base = 2u;
        reasons |= kCpuReasonBaseMax6;
    } else if (in.maxU >= 3u) {
        base = 1u;
        reasons |= kCpuReasonBaseMax3;
    }

    uint32_t uiFloor = 0u;
    if (uiBoost) {
        if (in.maxU >= 25u) {
            uiFloor = 12u;
            reasons |= kCpuReasonUiMax25;
        }
        const uint32_t busyThr = in.inputBoost ? 60u : 50u;
        if (in.totalBusyPct >= busyThr) {
            if (in.isTop1 || in.isTop2) {
                if (uiFloor < 12u) uiFloor = 12u;
                reasons |= kCpuReasonUiBusyTop;
            } else {
                if (uiFloor < 10u) uiFloor = 10u;
                reasons |= kCpuReasonUiBusyOther;
            }
        } else if (in.isTop1 || in.isTop2) {
            if (uiFloor < 10u) uiFloor = 10u;
            reasons |= kCpuReasonUiTopFloor;
        } else {
            if (uiFloor < 5u) uiFloor = 5u;
            reasons |= kCpuReasonUiOtherFloor;
        }
    } else if (in.uiActive && in.isBusiest) {
        if (uiFloor < 5u) uiFloor = 5u;
        reasons |= kCpuReasonUiActiveFloor;
    }

    const uint32_t uiTarget = (uiFloor > base) ? uiFloor : base;
    const uint32_t ioFloor = (in.ioBoost && in.maxU >= 5u && in.ioBoostLvl > 0u)
        ? in.ioBoostLvl : 0u;
    if (ioFloor > 0u) reasons |= kCpuReasonIoFloor;
    const uint32_t floorTarget = (ioFloor > uiTarget) ? ioFloor : uiTarget;
    out.baseTarget = base;
    out.uiFloor = uiFloor;
    out.uiTarget = uiTarget;
    out.ioFloor = ioFloor;
    out.floorTarget = floorTarget;
    out.reasonMask = reasons;
    return out;
}

struct CpuClusterDiag {
    uint32_t maxU;
    uint32_t sumU;
    uint32_t activeCount;
    uint32_t rawTarget;   // base demand before UI/input and I/O floors
    uint32_t uiFloor;
    uint32_t uiTarget;
    uint32_t ioFloor;
    uint32_t floorTarget;
    uint32_t reasonMask;
    uint32_t cap;
    uint32_t finalRequest; // after hold/down, before send
    uint32_t hold;
    uint32_t down;
    uint32_t lastSuccessLvl; // cached per-domain SET success, not live hardware
    int32_t rc;              // per-domain SET return code from actual send
    uint32_t classifyFlags;
};

struct CpuDecisionRecord {
    SnapHeader header;
    uint32_t generation;
    uint32_t sampleMask; // CPUs actually read successfully in this sample
    uint32_t physMask;   // topology physical core mask (kept separate)
    uint32_t maxU[3];
    uint32_t sumU[3];
    uint32_t activeCount[3];
    uint32_t globalSum;
    uint32_t top1Cluster;
    uint32_t top2Cluster;
    uint64_t tickIntervalNs;
    uint64_t frameDelta;
    uint64_t hidAgeNs;
    uint64_t ioAgeNs;
    uint32_t animStreak;
    uint32_t thermalCap;
    uint32_t finalCap;
    uint32_t lowPower;
    uint32_t conditionHits;
    uint32_t targetChanges;
    uint32_t finallyConstrained;
    CpuClusterDiag cluster[3];
    bool resValid;
    GenResidency res;
};

static inline void noteCpuClassification(CpuDecisionRecord &rec, uint32_t flags)
{
    if (flags & kCpuFlagConditionHit) rec.conditionHits++;
    if (flags & kCpuFlagTargetChanged) rec.targetChanges++;
    if (flags & kCpuFlagFinallyConstrained) rec.finallyConstrained++;
}

// ---------------------------------------------------------------------------
// GPU vote classification and BW-reason attribution.
// ---------------------------------------------------------------------------
enum class GpuVoteKind : uint32_t {
    kNone = 0u,
    kOppOnly = 1u,
    kBwOnly = 2u,
    kBoth = 3u,
};

static inline GpuVoteKind classifyGpuVote(uint32_t oldOpp, uint32_t oldBw,
                                          uint32_t newOpp, uint32_t newBw)
{
    const bool opp = (newOpp != oldOpp);
    const bool bw = (newBw != oldBw);
    if (opp && bw) return GpuVoteKind::kBoth;
    if (opp) return GpuVoteKind::kOppOnly;
    if (bw) return GpuVoteKind::kBwOnly;
    return GpuVoteKind::kNone;
}

struct GpuVoteCounters {
    uint64_t oppOnly;
    uint64_t bwOnly;
    uint64_t both;
    uint64_t failed;
    uint64_t wakeBoosts;
    uint64_t changes;
};

static inline void noteGpuVoteSuccess(GpuVoteKind kind, GpuVoteCounters &c)
{
    c.changes++;
    switch (kind) {
        case GpuVoteKind::kOppOnly: c.oppOnly++; break;
        case GpuVoteKind::kBwOnly: c.bwOnly++; break;
        case GpuVoteKind::kBoth: c.both++; break;
        default: break;
    }
}

static inline bool gpuVoteSumMatchesChanges(const GpuVoteCounters &c)
{
    return c.oppOnly + c.bwOnly + c.both == c.changes;
}

enum BwReasonBits : uint32_t {
    kBwReasonInput = 0x01u,
    kBwReasonAnim = 0x02u,
    kBwReasonCpuPeak = 0x04u,
    kBwReasonVpu = 0x08u,
    kBwReasonCdsp = 0x10u,
    kBwReasonOldCurGE9 = 0x20u,
    kBwReasonBusyGE55 = 0x40u,
    kBwReasonCount = 7u,
};

static constexpr uint32_t kBwFloorIdx = 8u; // nominal 8 (per current YOGA mapping)

static inline bool cpuPeakFresh(uint64_t nowNs, uint64_t updateNs, uint64_t maxAgeNs)
{
    if (updateNs == 0u || nowNs < updateNs) return false;
    return (nowNs - updateNs) <= maxAgeNs;
}

struct BwReasonStats {
    uint64_t overlapNs[kBwReasonCount];
    uint64_t removalLowersNs[kBwReasonCount];
    uint64_t samples;
};

struct GpuBwInput {
    bool ddrFloor;
    bool allowBoost;   // protection permits new boost votes
    bool inputActive;
    bool animActive;
    uint64_t nowNs;
    uint64_t cpuPeakUpdateNs;
    uint32_t cpuPeakPct;
    uint32_t vpuCount;
    uint32_t cdspCount;
    uint32_t curOpp;
    uint32_t sampleBusyPct;
    uint32_t nominalBwIdx; // nominal BW vote for the requested OPP (max with floor)
    uint64_t maxCpuPeakAgeNs;
};

struct GpuBwResult {
    uint32_t reasonMask;
    uint32_t minBwIdx;
    uint32_t removalDropsMask;
    bool cpuPeakFresh;
};

static inline uint32_t computeBwMinIdx(uint32_t mask)
{
    // Every active reason in the current YOGA policy requests the 8th nominal BW vote.
    return (mask == 0u) ? 0u : kBwFloorIdx;
}

// Protection gate: without a valid protection sample no swap floor/boost may be sent.
static inline uint32_t gatedSwapFloorOpp(uint32_t swapFloorOpp, bool allowBoost)
{
    return allowBoost ? swapFloorOpp : 0u;
}

static inline GpuBwResult evaluateGpuBw(const GpuBwInput &in)
{
    GpuBwResult out = {};
    const bool fresh = cpuPeakFresh(in.nowNs, in.cpuPeakUpdateNs,
                                    in.maxCpuPeakAgeNs ? in.maxCpuPeakAgeNs : 500000000ULL);
    out.cpuPeakFresh = fresh;
    uint32_t mask = 0u;
    if (in.ddrFloor) {
        if (in.allowBoost && in.inputActive) mask |= kBwReasonInput;
        if (in.allowBoost && in.animActive) mask |= kBwReasonAnim;
        // R0: a CPU peak older than 500 ms must not keep requesting BW8. The
        // shared cpuMaxClusterUtil value is left untouched (never cleared).
        if (in.allowBoost && fresh && in.cpuPeakPct >= 45u) mask |= kBwReasonCpuPeak;
        if (in.vpuCount > 0u) mask |= kBwReasonVpu;
        if (in.cdspCount > 0u) mask |= kBwReasonCdsp;
        if (in.curOpp >= 9u) mask |= kBwReasonOldCurGE9;
        if (in.sampleBusyPct >= 55u) mask |= kBwReasonBusyGE55;
    }
    out.reasonMask = mask;
    out.minBwIdx = computeBwMinIdx(mask);
    // Marginal removal is measured against the actual vote max(nominal, floor):
    // when the nominal OPP vote is already 8 (or above), dropping a floor reason
    // cannot lower the vote, so its marginal time must be zero.
    const uint32_t voteWith = (in.nominalBwIdx > out.minBwIdx) ? in.nominalBwIdx : out.minBwIdx;
    uint32_t drops = 0u;
    for (uint32_t b = 0; b < kBwReasonCount; ++b) {
        const uint32_t bit = 1u << b;
        if (!(mask & bit)) continue;
        const uint32_t floorWithout = computeBwMinIdx(mask & ~bit);
        const uint32_t voteWithout = (in.nominalBwIdx > floorWithout) ? in.nominalBwIdx : floorWithout;
        if (voteWithout < voteWith)
            drops |= bit;
    }
    out.removalDropsMask = drops;
    return out;
}

static inline void noteBwReasons(BwReasonStats &st, const GpuBwResult &r, uint64_t dtNs)
{
    st.samples++;
    for (uint32_t b = 0; b < kBwReasonCount; ++b) {
        const uint32_t bit = 1u << b;
        if (r.reasonMask & bit) st.overlapNs[b] += dtNs;
        if (r.removalDropsMask & bit) st.removalLowersNs[b] += dtNs;
    }
}

struct GpuDecisionRecord {
    SnapHeader header;
    uint64_t dtNs;
    uint64_t busyNs;
    uint64_t swapDelta;
    uint64_t computeDelta;
    bool ringBusy;
    bool wakeBoosted;
    bool inputActive;
    bool animActive;
    bool cpuPeakFresh;
    uint32_t swapAnimStreak;
    uint32_t downCount;
    uint32_t oldOpp;
    uint32_t baseOpp;
    uint32_t afterComputeFloorOpp;
    uint32_t afterInputFloorOpp;
    uint32_t afterAnimFloorOpp;
    uint32_t effMaxOpp;
    uint32_t nominalBwIdx;
    uint32_t minVoteBwIdx;
    uint32_t finalVoteBwIdx;
    uint32_t finalOpp;
    uint32_t oldBwIdx;
    uint32_t newBwIdx;
    uint32_t reasonMask;
    uint32_t removalDropsMask;
    GpuVoteKind successKind;
    bool voteAttempted;
    bool voteSuccess;
    bool dcvsPaused;
    uint32_t consecutiveFails;
    int32_t voteRc;
    bool resValid;
    GenResidency res;
    GpuVoteCounters votes;
    uint64_t pauses;
    BwReasonStats bw;
};

struct GpuDiagCounters {
    GpuVoteCounters votes;
    uint64_t pauseCount;
    BwReasonStats bw;
};

} // namespace x1e_diag
