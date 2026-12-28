// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for R0 diagnostics: preallocated residency accounting,
// seqlock snapshots, CPU/GPU decision classification, OPP/BW vote split and
// BW-reason overlap/freshness attribution.
#include "X1EDvfsTelemetry.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

using namespace x1e_diag;

static void testResidency()
{
    ResidencyTracker tr = {};
    residencyInit(tr);
    int slot = residencyBeginGeneration(tr, 1u, 1000ULL);
    assert(slot == 0);

    // Before any successful request: intervals are first-unknown. A failure
    // before the first success is still unknown (no level to attribute).
    residencyTick(tr, 2000ULL, 1000ULL, 0ULL, ResidencyEvent::kNone, nullptr);
    residencyTick(tr, 3000ULL, 1000ULL, 0ULL, ResidencyEvent::kNone, nullptr);
    residencyTick(tr, 4000ULL, 1000ULL, 0ULL, ResidencyEvent::kFailure, nullptr);
    GenResidency &g = tr.gens[tr.current];
    assert(g.firstUnknownNs == 3000ULL && g.failures == 1ULL && !g.hasSuccess);
    assert(g.residentNs == 0ULL && g.failureUnknownNs == 0ULL);
    assert(g.successes == 0ULL);
    // First failure is visible: the following interval is failure-unknown until
    // a request actually succeeds (no per-level residency yet).
    residencyTick(tr, 5000ULL, 1000ULL, 0ULL, ResidencyEvent::kNone, nullptr);
    assert(g.failureUnknownNs == 1000ULL && g.firstUnknownNs == 3000ULL);
    assert(g.residentNs == 0ULL && residencyValid(g));

    // First success: interval ending at this tick is still failure-unknown and
    // does not invent a per-level residency before any successful request.
    ResidencyLevels lv = {};
    lv.cpuValid = true;
    lv.cpuLvl[0] = 2u; lv.cpuLvl[1] = 3u; lv.cpuLvl[2] = 4u;
    lv.gpuValid = true; lv.gpuOpp = 7u; lv.gpuBw = 5u;
    residencyTick(tr, 6000ULL, 1000ULL, 0ULL, ResidencyEvent::kSuccess, &lv);
    assert(g.firstUnknownNs == 3000ULL && g.failureUnknownNs == 2000ULL);
    assert(g.hasSuccess && g.successes == 1ULL);
    assert(g.lastFailed == false);
    for (uint32_t d = 0; d < 3u; ++d)
        for (uint32_t l = 0; l < kResidencyCpuLevels; ++l)
            assert(g.cpuLvlNs[d][l] == 0ULL);
    for (uint32_t i = 0; i < kResidencyGpuOpps; ++i) assert(g.gpuOppNs[i] == 0ULL);
    for (uint32_t i = 0; i < kResidencyGpuBwLevels; ++i) assert(g.gpuBwNs[i] == 0ULL);

    // No-vote/no-send interval is attributed to the PREVIOUS successful request
    // and is NOT counted as another success.
    residencyTick(tr, 7000ULL, 1000ULL, 0ULL, ResidencyEvent::kNone, nullptr);
    assert(g.successes == 1ULL && g.residentNs == 1000ULL);
    assert(g.cpuLvlNs[0][2] == 1000ULL && g.cpuLvlNs[1][3] == 1000ULL &&
           g.cpuLvlNs[2][4] == 1000ULL);
    assert(g.gpuOppNs[7] == 1000ULL && g.gpuBwNs[5] == 1000ULL);

    // New success applies only to subsequent intervals.
    ResidencyLevels lv2 = {};
    lv2.cpuValid = true;
    lv2.cpuLvl[0] = 5u; lv2.cpuLvl[1] = 6u; lv2.cpuLvl[2] = 7u;
    lv2.gpuValid = true; lv2.gpuOpp = 9u; lv2.gpuBw = 8u;
    residencyTick(tr, 8000ULL, 1000ULL, 0ULL, ResidencyEvent::kSuccess, &lv2);
    assert(g.residentNs == 2000ULL && g.successes == 2ULL);
    assert(g.cpuLvlNs[0][2] == 2000ULL && g.gpuOppNs[7] == 2000ULL);
    residencyTick(tr, 9000ULL, 1000ULL, 0ULL, ResidencyEvent::kNone, nullptr);
    assert(g.residentNs == 3000ULL && g.successes == 2ULL);
    assert(g.cpuLvlNs[0][5] == 1000ULL && g.gpuOppNs[9] == 1000ULL &&
           g.gpuBwNs[8] == 1000ULL);

    // Failed request: the interval before the failure still belongs to the
    // previous success; following intervals are failure-unknown until success.
    residencyTick(tr, 10000ULL, 1000ULL, 0ULL, ResidencyEvent::kFailure, nullptr);
    assert(g.residentNs == 4000ULL && g.failures == 2ULL && g.lastFailed);
    residencyTick(tr, 11000ULL, 1000ULL, 0ULL, ResidencyEvent::kNone, nullptr);
    assert(g.failureUnknownNs == 3000ULL && g.residentNs == 4000ULL);
    residencyTick(tr, 12000ULL, 1000ULL, 0ULL, ResidencyEvent::kSuccess, &lv2);
    assert(g.failureUnknownNs == 4000ULL && !g.lastFailed && g.successes == 3ULL);
    assert(residencyValid(g));

    // Sleep is split from awake separately.
    residencyTick(tr, 13000ULL, 500ULL, 500ULL, ResidencyEvent::kNone, nullptr);
    assert(g.sleepNs == 500ULL && residencyValid(g));
    const uint64_t awakeBefore = g.awakeNs;
    const uint64_t residentBefore = g.residentNs;
    residencySleep(tr, 13500ULL, 700ULL);
    assert(g.sleepNs == 1200ULL);
    assert(g.awakeNs == awakeBefore && g.residentNs == residentBefore);
    assert(residencyValid(g));

    // Read includes the still-open awake interval and per-level attribution
    // without mutating the ledger.
    GenResidency snap = {};
    assert(residencyRead(tr, 0u, 250ULL, &snap));
    assert(snap.awakeNs == g.awakeNs + 250ULL);
    assert(snap.residentNs == g.residentNs + 250ULL);
    assert(snap.gpuOppNs[9] == g.gpuOppNs[9] + 250ULL);
    assert(snap.cpuLvlNs[1][6] == g.cpuLvlNs[1][6] + 250ULL);
    assert(residencyValid(snap));
    assert(g.awakeNs != snap.awakeNs);

    // A new boot generation starts with its own first-unknown split and zero
    // per-level buckets; the old generation remains readable.
    slot = residencyBeginGeneration(tr, 2u, 14000ULL);
    assert(slot == 1 && tr.current == 1u);
    residencyTick(tr, 15000ULL, 1000ULL, 0ULL, ResidencyEvent::kNone, nullptr);
    assert(tr.gens[1].firstUnknownNs == 1000ULL && tr.gens[1].generation == 2u);
    assert(tr.gens[1].residentNs == 0ULL && !tr.gens[1].hasSuccess);
    assert(tr.gens[1].gpuOppNs[9] == 0ULL);
    assert(tr.gens[0].generation == 1u && residencyValid(tr.gens[0]));

    // More generations than fixed slots drops old generations visibly.
    residencyBeginGeneration(tr, 3u, 12000ULL);
    residencyBeginGeneration(tr, 4u, 13000ULL);
    residencyBeginGeneration(tr, 5u, 14000ULL);
    assert(tr.droppedGenerations == 1u);
}

static void testSnapshotSeqlock()
{
    SnapshotCell<CpuDecisionRecord> cell = {};
    CpuDecisionRecord out = {};
    // A zero-initialised or initialised-but-unpublished cell never reports a
    // valid snapshot.
    assert(!cell.read(&out));
    cell.init();
    assert(!cell.read(&out));
    assert(__atomic_load_n(&cell.published, __ATOMIC_ACQUIRE) == 0u);
    auto pubSlot = [&]() -> uint32_t {
        return __atomic_load_n(&cell.published, __ATOMIC_ACQUIRE) - 1u;
    };
    CpuDecisionRecord rec = {};
    rec.generation = 7u;
    rec.globalSum = 42u;
    rec.top1Cluster = 2u;
    assert(cell.publish(rec, 1234ULL));
    assert(__atomic_load_n(&cell.published, __ATOMIC_ACQUIRE) == 1u);
    assert(cell.slots[1].readers == 0u && cell.slots[0].readers == 0u);
    assert(cell.read(&out));
    assert(out.header.version == kSnapVersion);
    assert(out.header.length == sizeof(CpuDecisionRecord));
    assert(out.header.seq == 1ULL);
    assert(out.header.timeNs == 1234ULL);
    assert(out.header.dropped == 0ULL);
    assert(out.generation == 7u && out.globalSum == 42u && out.top1Cluster == 2u);

    // Second publish uses the other slot and bumps seq.
    rec.globalSum = 99u;
    assert(cell.publish(rec, 2345ULL));
    assert(cell.read(&out) && out.globalSum == 99u && out.header.seq == 2ULL);

    // A pinned reader on the unpublished slot blocks overwrite (drop counted);
    // the published snapshot remains readable and intact.
    const uint32_t nextSlot = pubSlot() ^ 1u;
    __atomic_fetch_add(&cell.slots[nextSlot].readers, 1u, __ATOMIC_ACQ_REL);
    rec.globalSum = 123u;
    assert(!cell.publish(rec, 3456ULL));
    assert(__atomic_load_n(&cell.dropped, __ATOMIC_RELAXED) == 1ULL);
    assert(cell.read(&out) && out.globalSum == 99u && out.header.seq == 2ULL);
    __atomic_fetch_sub(&cell.slots[nextSlot].readers, 1u, __ATOMIC_RELEASE);
    assert(cell.publish(rec, 4567ULL));
    assert(cell.read(&out) && out.header.dropped == 1ULL && out.globalSum == 123u &&
           out.header.seq == 3ULL);

    // A reader pinning the currently published slot does not block publishing
    // to the alternate slot; the snapshot read stays consistent.
    const uint32_t currentPublished = pubSlot();
    __atomic_fetch_add(&cell.slots[currentPublished].readers, 1u, __ATOMIC_ACQ_REL);
    rec.globalSum = 321u;
    assert(cell.publish(rec, 5678ULL));
    assert(cell.read(&out) && out.globalSum == 321u && out.header.seq == 4ULL);
    __atomic_fetch_sub(&cell.slots[currentPublished].readers, 1u, __ATOMIC_RELEASE);
    assert(cell.slots[0].readers == 0u && cell.slots[1].readers == 0u);
}

static uint32_t legacyCpuClusterTarget(uint32_t d, const uint32_t maxU[3], const uint32_t sumU[3],
                                        uint32_t totalBusyPct, uint32_t busiestCluster, bool uiActive,
                                        bool inputBoost, bool animBoost, uint32_t top1Cluster,
                                        uint32_t top2Cluster)
{
    uint32_t lvl = 0u;
    const bool uiBoost = inputBoost || animBoost;
    const uint32_t fullThr = uiBoost ? 25u : 40u;
    if (maxU[d] >= fullThr || sumU[d] >= 75u ||
        (totalBusyPct >= 75u && d == busiestCluster)) {
        lvl = 12u;
    } else if (maxU[d] >= 45u) {
        lvl = 10u;
    } else if (maxU[d] >= 35u) {
        lvl = 8u;
    } else if (maxU[d] >= 25u) {
        lvl = 6u;
    } else if (maxU[d] >= 18u) {
        lvl = 5u;
    } else if (maxU[d] >= 12u) {
        lvl = 3u;
    } else if (maxU[d] >= 6u) {
        lvl = 2u;
    } else if (maxU[d] >= 3u) {
        lvl = 1u;
    }
    if (uiBoost) {
        const uint32_t busyThr = inputBoost ? 60u : 50u;
        if (totalBusyPct >= busyThr) {
            if ((d == top1Cluster || d == top2Cluster) && lvl < 12u)
                lvl = 12u;
            else if (lvl < 10u)
                lvl = 10u;
        } else if ((d == top1Cluster || d == top2Cluster) && lvl < 10u) {
            lvl = 10u;
        } else if (lvl < 5u) {
            lvl = 5u;
        }
    } else if (uiActive && d == busiestCluster && lvl < 5u) {
        lvl = 5u;
    }
    return lvl;
}

static void testCpuTargetSplit()
{
    // The decomposition's floorTarget must exactly preserve the legacy policy
    // for all threshold boundaries, UI/input/animation modes and topologies.
    for (uint32_t maxV = 0; maxV <= 100u; ++maxV) {
        for (uint32_t total = 0; total <= 120u; total += 5u) {
            for (uint32_t sumExtra = 0; sumExtra <= 75u; sumExtra += 25u) {
                for (uint32_t flags = 0; flags < 32u; ++flags) {
                    const bool uiActive = (flags & 1u) != 0u;
                    const bool inputBoost = (flags & 2u) != 0u;
                    const bool animBoost = (flags & 4u) != 0u;
                    const uint32_t d = 1u;
                    const bool isBusiest = (flags & 8u) != 0u;
                    const bool isTop1 = (flags & 16u) != 0u;
                    const bool isTop2 = (flags & 24u) == 8u; // top2 but not top1
                    uint32_t maxU[3] = { 0u, maxV, 0u };
                    uint32_t sumU[3] = { 0u, maxV + sumExtra, 0u };
                    const uint32_t busiest = isBusiest ? d : 0u;
                    const uint32_t top1 = isTop1 ? d : 0u;
                    const uint32_t top2 = isTop2 ? d : 2u;
                    CpuTargetInput in = {};
                    in.maxU = maxV;
                    in.sumU = maxV + sumExtra;
                    in.totalBusyPct = total;
                    in.uiActive = uiActive;
                    in.inputBoost = inputBoost;
                    in.animBoost = animBoost;
                    in.isBusiest = isBusiest;
                    in.isTop1 = isTop1;
                    in.isTop2 = isTop2;
                    in.ioBoost = false;
                    in.ioBoostLvl = 0u;
                    const CpuTargetSplit ts = evaluateCpuTarget(in);
                    const uint32_t legacy = legacyCpuClusterTarget(
                        d, maxU, sumU, total, busiest, uiActive, inputBoost, animBoost, top1, top2);
                    assert(ts.floorTarget == legacy);
                    assert(ts.uiTarget >= ts.baseTarget);
                    assert(ts.floorTarget == ts.uiTarget);
                    if (ts.baseTarget > 0u || ts.uiFloor > 0u)
                        assert(ts.reasonMask != 0u);
                }
            }
        }
    }

    // Base demand stays load-only while UI/input and I/O floors are separated.
    CpuTargetInput in = {};
    in.maxU = 25u;
    in.sumU = 25u;
    in.inputBoost = true;
    CpuTargetSplit ts = evaluateCpuTarget(in);
    assert(ts.baseTarget == 6u && ts.uiFloor == 12u && ts.floorTarget == 12u);
    assert((ts.reasonMask & kCpuReasonBaseMax25) != 0u);
    assert((ts.reasonMask & kCpuReasonUiMax25) != 0u);

    in = {};
    in.maxU = 10u;
    in.sumU = 10u;
    in.ioBoost = true;
    in.ioBoostLvl = 12u;
    ts = evaluateCpuTarget(in);
    assert(ts.baseTarget == 2u && ts.uiFloor == 0u && ts.uiTarget == 2u);
    assert(ts.ioFloor == 12u && ts.floorTarget == 12u);
    assert((ts.reasonMask & kCpuReasonIoFloor) != 0u);

    // I/O floor only applies to active clusters (maxU >= 5%).
    in.maxU = 4u;
    ts = evaluateCpuTarget(in);
    assert(ts.ioFloor == 0u && ts.floorTarget == ts.uiTarget);

    // UI active raises only the busiest cluster floor to 5.
    in = {};
    in.maxU = 6u;
    in.uiActive = true;
    in.isBusiest = true;
    ts = evaluateCpuTarget(in);
    assert(ts.baseTarget == 2u && ts.uiFloor == 5u && ts.floorTarget == 5u);
    assert((ts.reasonMask & kCpuReasonUiActiveFloor) != 0u);
}

static void testCpuClassification()
{
    // Condition hit, target changed and cap constrained all at once.
    uint32_t f = classifyCpuDecision(12u, 12u, 8u, 12u, true);
    assert(f == (kCpuFlagConditionHit | kCpuFlagTargetChanged | kCpuFlagFinallyConstrained));

    // Steady state: no condition, same final level.
    f = classifyCpuDecision(5u, 0u, 5u, 5u, false);
    assert(f == 0u);

    // Floor raises demand and changes target, but cap does not constrain.
    f = classifyCpuDecision(2u, 6u, 6u, 5u, true);
    assert(f == (kCpuFlagConditionHit | kCpuFlagTargetChanged));

    // Raw target differs from previous, but final cap returns to previous level.
    f = classifyCpuDecision(12u, 0u, 4u, 4u, false);
    assert(f == kCpuFlagFinallyConstrained);

    CpuDecisionRecord rec = {};
    noteCpuClassification(rec, kCpuFlagConditionHit | kCpuFlagTargetChanged);
    noteCpuClassification(rec, kCpuFlagConditionHit | kCpuFlagFinallyConstrained);
    assert(rec.conditionHits == 2u && rec.targetChanges == 1u && rec.finallyConstrained == 1u);
}

static void testGpuVoteSplit()
{
    assert(classifyGpuVote(10u, 7u, 11u, 7u) == GpuVoteKind::kOppOnly);
    assert(classifyGpuVote(10u, 7u, 10u, 8u) == GpuVoteKind::kBwOnly);
    assert(classifyGpuVote(10u, 7u, 11u, 8u) == GpuVoteKind::kBoth);
    assert(classifyGpuVote(10u, 7u, 10u, 7u) == GpuVoteKind::kNone);

    GpuVoteCounters c = {};
    noteGpuVoteSuccess(GpuVoteKind::kOppOnly, c);
    noteGpuVoteSuccess(GpuVoteKind::kBwOnly, c);
    noteGpuVoteSuccess(GpuVoteKind::kBoth, c);
    noteGpuVoteSuccess(GpuVoteKind::kBoth, c);
    assert(c.changes == 4ULL);
    assert(c.oppOnly == 1ULL && c.bwOnly == 1ULL && c.both == 2ULL);
    assert(gpuVoteSumMatchesChanges(c));
    // A failed vote does not increment changes; wake boosts are tracked separately.
    c.failed++;
    c.wakeBoosts++;
    assert(gpuVoteSumMatchesChanges(c));
}

static void testBwReasons()
{
    GpuBwInput base = {};
    base.ddrFloor = true;
    base.allowBoost = true;
    base.nowNs = 1000000000ULL;
    base.cpuPeakUpdateNs = base.nowNs - 100000000ULL;
    base.maxCpuPeakAgeNs = 500000000ULL;

    // Each reason independently requests the 8th BW vote.
    GpuBwInput in = base;
    in.inputActive = true;
    GpuBwResult r = evaluateGpuBw(in);
    assert(r.reasonMask == kBwReasonInput && r.minBwIdx == 8u);
    assert(r.removalDropsMask == kBwReasonInput);

    in = base; in.animActive = true;
    r = evaluateGpuBw(in);
    assert(r.reasonMask == kBwReasonAnim);

    in = base; in.cpuPeakPct = 45u;
    r = evaluateGpuBw(in);
    assert(r.cpuPeakFresh && r.reasonMask == kBwReasonCpuPeak);
    in.cpuPeakPct = 44u;
    assert(evaluateGpuBw(in).reasonMask == 0u);

    in = base; in.vpuCount = 1u;
    assert(evaluateGpuBw(in).reasonMask == kBwReasonVpu);
    in = base; in.cdspCount = 2u;
    assert(evaluateGpuBw(in).reasonMask == kBwReasonCdsp);
    in = base; in.curOpp = 9u;
    assert(evaluateGpuBw(in).reasonMask == kBwReasonOldCurGE9);
    in = base; in.curOpp = 8u;
    assert(evaluateGpuBw(in).reasonMask == 0u);
    in = base; in.sampleBusyPct = 55u;
    assert(evaluateGpuBw(in).reasonMask == kBwReasonBusyGE55);
    in.sampleBusyPct = 54u;
    assert(evaluateGpuBw(in).reasonMask == 0u);

    // Exactly 500 ms old is still fresh; older than 500 ms must not trigger
    // BW8 (without clearing the shared CPU peak value).
    in = base; in.cpuPeakPct = 90u;
    in.cpuPeakUpdateNs = base.nowNs - 500000000ULL;
    r = evaluateGpuBw(in);
    assert(r.cpuPeakFresh && (r.reasonMask & kBwReasonCpuPeak) != 0u);
    in.cpuPeakUpdateNs = base.nowNs - 500000001ULL;
    r = evaluateGpuBw(in);
    assert(!r.cpuPeakFresh && (r.reasonMask & kBwReasonCpuPeak) == 0u);
    assert(in.cpuPeakPct == 90u); // caller/shared value is not cleared
    in.cpuPeakUpdateNs = 0u;
    r = evaluateGpuBw(in);
    assert(!r.cpuPeakFresh && (r.reasonMask & kBwReasonCpuPeak) == 0u);
    in.cpuPeakUpdateNs = base.nowNs + 1ULL; // future timestamp invalid
    assert(!evaluateGpuBw(in).cpuPeakFresh);
    // Protection disables boost-driven reasons (input/anim/CPU peak) but keeps
    // hardware load reasons (VPU/CDSP/old-cur/busy).
    in = base; in.allowBoost = false;
    in.inputActive = in.animActive = true;
    in.cpuPeakPct = 90u; in.cpuPeakUpdateNs = base.nowNs - 1000ULL;
    in.vpuCount = 1u; in.cdspCount = 1u; in.curOpp = 9u; in.sampleBusyPct = 70u;
    r = evaluateGpuBw(in);
    assert((r.reasonMask & (kBwReasonInput | kBwReasonAnim | kBwReasonCpuPeak)) == 0u);
    assert((r.reasonMask & (kBwReasonVpu | kBwReasonCdsp | kBwReasonOldCurGE9 |
                            kBwReasonBusyGE55)) ==
           (kBwReasonVpu | kBwReasonCdsp | kBwReasonOldCurGE9 | kBwReasonBusyGE55));

    // All overlapping reasons: overlap and single-removal effect both counted.
    GpuBwInput all = base;
    all.allowBoost = true;
    all.inputActive = all.animActive = true;
    all.cpuPeakPct = 80u;
    all.vpuCount = 1u;
    all.cdspCount = 1u;
    all.curOpp = 10u;
    all.sampleBusyPct = 80u;
    r = evaluateGpuBw(all);
    const uint32_t allMask = kBwReasonInput | kBwReasonAnim | kBwReasonCpuPeak |
                             kBwReasonVpu | kBwReasonCdsp | kBwReasonOldCurGE9 |
                             kBwReasonBusyGE55;
    assert(r.reasonMask == allMask);
    // Overlapping reasons: removing any single bit leaves the others at 8,
    // so the vote does not drop when one overlapping reason is removed.
    assert(r.removalDropsMask == 0u);
    assert(r.minBwIdx == 8u);
    // Two overlapping reasons still mask each other; one reason alone drops.
    GpuBwInput two = base;
    two.inputActive = true;
    two.vpuCount = 1u;
    GpuBwResult r2 = evaluateGpuBw(two);
    assert(r2.reasonMask == (kBwReasonInput | kBwReasonVpu));
    assert(r2.removalDropsMask == 0u);

    BwReasonStats stats = {};
    noteBwReasons(stats, r, 10000000ULL);
    noteBwReasons(stats, r, 5000000ULL);
    assert(stats.samples == 2ULL);
    for (uint32_t b = 0; b < kBwReasonCount; ++b) {
        assert(stats.overlapNs[b] == 15000000ULL);
        assert(stats.removalLowersNs[b] == 0ULL);
    }
    // Single reason sampled over time records both overlap and removal-drop time.
    GpuBwInput solo = base;
    solo.allowBoost = true;
    solo.inputActive = true;
    GpuBwResult rs = evaluateGpuBw(solo);
    noteBwReasons(stats, rs, 3000000ULL);
    assert(stats.overlapNs[0] == 18000000ULL);
    assert(stats.removalLowersNs[0] == 3000000ULL);

    // Marginal removal compares max(nominal vote, floor): when nominal is 8,
    // adding/removing an extra floor reason has zero marginal vote effect.
    GpuBwInput nominal = base;
    nominal.inputActive = true;
    nominal.nominalBwIdx = 8u;
    r = evaluateGpuBw(nominal);
    assert(r.reasonMask == kBwReasonInput && r.minBwIdx == 8u);
    assert(r.removalDropsMask == 0u);
    nominal.nominalBwIdx = 2u;
    r = evaluateGpuBw(nominal);
    assert(r.removalDropsMask == kBwReasonInput);
    // Two overlapping reasons still have zero marginal only while the other
    // reason keeps the floor at 8; nominal 8 always yields zero marginal.
    nominal.nominalBwIdx = 8u;
    nominal.vpuCount = 1u;
    r = evaluateGpuBw(nominal);
    assert(r.removalDropsMask == 0u);
    nominal.inputActive = false;
    nominal.vpuCount = 0u;
    nominal.curOpp = 9u; // old cur>=9 maps to nominal 8 too
    r = evaluateGpuBw(nominal);
    assert(r.removalDropsMask == 0u);

    // Overlap timing is retained even when marginal removal is zero.
    BwReasonStats nominalStats = {};
    GpuBwInput nominalOverlap = base;
    nominalOverlap.inputActive = true;
    nominalOverlap.nominalBwIdx = 8u;
    noteBwReasons(nominalStats, evaluateGpuBw(nominalOverlap), 4000000ULL);
    assert(nominalStats.overlapNs[0] == 4000000ULL);
    assert(nominalStats.removalLowersNs[0] == 0ULL);

    // Protection gate: without a valid protection sample swap boost is off.
    assert(gatedSwapFloorOpp(9u, true) == 9u);
    assert(gatedSwapFloorOpp(9u, false) == 0u);

    // ddrFloor disabled: no reasons and no BW vote.
    all.ddrFloor = false;
    r = evaluateGpuBw(all);
    assert(r.reasonMask == 0u && r.minBwIdx == 0u && r.removalDropsMask == 0u);
}

int main()
{
    testResidency();
    testSnapshotSeqlock();
    testCpuTargetSplit();
    testCpuClassification();
    testGpuVoteSplit();
    testBwReasons();
    printf("test_dvfs_telemetry: PASS (residency invariant, seqlock, vote split, BW reasons)\n");
    return 0;
}
