// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan+TSan unit tests for X1ENVMeCore.h (multi-queue QD=64, HMB,
// zero-copy PRP, FUA, whitelist-guarded TRIM/DSM, opt-in DWC iMSI IRQ,
// drain gate, and APFS Virtual Interface regression guard).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <atomic>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "X1ENVMeCore.h"

namespace {

using namespace x1e_nvme;

void testMdtsAndQueueTopology()
{
    // MDTS = 0 (no controller limit) -> capped by 256 PRP pages = 1 MiB = 2048 x 512B blocks
    assert(calcMaxCmdBlks(0u, 4096u, 512u, 256u) == 2048u);
    // MDTS = 7 -> 4 KiB << 7 = 512 KiB = 1024 x 512B blocks
    assert(calcMaxCmdBlks(7u, 4096u, 512u, 256u) == 1024u);
    // MDTS = 5 -> 128 KiB = 256 x 512B blocks
    assert(calcMaxCmdBlks(5u, 4096u, 512u, 256u) == 256u);
    // 4 KiB logical blocks with MDTS = 8 -> 1 MiB = 256 blocks
    assert(calcMaxCmdBlks(8u, 4096u, 4096u, 256u) == 256u);
    // Zero-safety guards
    assert(calcMaxCmdBlks(7u, 4096u, 0u, 256u) == 1u);
    assert(calcMaxCmdBlks(7u, 4096u, 512u, 0u) == 1u);

    // Queue topology planning
    auto tOff = planQueueTopology(false, 16u);
    assert(tOff.asyncQueues == 0u && tOff.syncQueueId == 1u && tOff.totalIoQueues == 1u);

    auto tOne = planQueueTopology(true, 1u);
    assert(tOne.asyncQueues == 0u && tOne.syncQueueId == 1u && tOne.totalIoQueues == 1u);

    auto tTwo = planQueueTopology(true, 2u);
    assert(tTwo.asyncQueues == 1u && tTwo.syncQueueId == 2u && tTwo.totalIoQueues == 2u);

    auto tFive = planQueueTopology(true, 5u);
    assert(tFive.asyncQueues == 4u && tFive.syncQueueId == 5u && tFive.totalIoQueues == 5u);

    auto tMany = planQueueTopology(true, 16u);
    assert(tMany.asyncQueues == 4u && tMany.syncQueueId == 5u && tMany.totalIoQueues == 5u);
}

void testHmbPlanningAndDescriptors()
{
    // Typical 64 MiB HMB Identify Controller fields: HMPRE=16384 (64 MiB), HMMIN=4096 (16 MiB)
    uint8_t id[4096] = {};
    writeLe32(id, 272u, 16384u); // HMPRE
    writeLe32(id, 276u, 4096u);  // HMMIN
    writeLe32(id, 332u, 0u);     // HMMINDS
    id[336] = 0u;
    id[337] = 0u;                // HMMAXD

    const HmbCaps caps = parseHmbCaps(id, sizeof(id));
    assert(caps.hmpre == 16384u && caps.hmmin == 4096u && caps.hmminds == 0u && caps.hmmaxd == 0u);

    const HmbPlan plan = planHmb(caps, kHmbDefaultCapMiB);
    assert(plan.supported);
    assert(plan.targetPages == 16384u);
    assert(plan.targetBytes == 64ULL * 1024ULL * 1024ULL);
    assert(plan.maxDescriptors == 256u);
    assert(plan.initialChunkBytes == 2u * 1024u * 1024u);

    // Default 64 MiB cap trims larger HMPRE (e.g. 128 MiB) cleanly to 64 MiB
    HmbCaps largeCaps = caps;
    largeCaps.hmpre = 32768u;
    const HmbPlan cappedPlan = planHmb(largeCaps, kHmbDefaultCapMiB);
    assert(cappedPlan.supported && cappedPlan.targetPages == 16384u);

    // Cap smaller than HMMIN must cleanly reject
    const HmbPlan tooSmallCap = planHmb(caps, 8u);
    assert(!tooSmallCap.supported);

    // Unsupported HMPRE=0
    HmbCaps noHmb{};
    assert(!planHmb(noHmb, kHmbDefaultCapMiB).supported);

    // Constrained HMMAXD=4 for 64 MiB -> initialChunkBytes must auto-scale to 16 MiB
    HmbCaps tightMaxd = caps;
    tightMaxd.hmmaxd = 4u;
    const HmbPlan pTight = planHmb(tightMaxd, kHmbDefaultCapMiB);
    assert(pTight.supported && pTight.maxDescriptors == 4u && pTight.initialChunkBytes == (16u << 20));

    // HMMINDS=1024 (4 MiB min descriptor size) -> minChunkBytes == 4 MiB
    HmbCaps minDs = caps;
    minDs.hmminds = 1024u;
    const HmbPlan pMinDs = planHmb(minDs, kHmbDefaultCapMiB);
    assert(pMinDs.supported && pMinDs.minChunkBytes == (4u << 20) && pMinDs.initialChunkBytes >= (4u << 20));

    // Descriptor list encoding (32 x 2 MiB = 64 MiB = 16384 pages)
    std::vector<HmbChunk> chunks;
    for (uint32_t i = 0u; i < 32u; ++i) {
        chunks.push_back(HmbChunk{ 0x80000000ULL + static_cast<uint64_t>(i) * (2ULL << 20), 2u << 20 });
    }
    uint8_t descPage[4096] = {};
    uint32_t totalPages = 0u;
    assert(encodeHmbDescriptorList(chunks.data(), static_cast<uint32_t>(chunks.size()), caps,
                                   descPage, sizeof(descPage), &totalPages));
    assert(totalPages == 16384u);
    for (uint32_t i = 0u; i < 32u; ++i) {
        assert(readLe64(descPage, i * 16u + 0u) == 0x80000000ULL + static_cast<uint64_t>(i) * (2ULL << 20));
        assert(readLe32(descPage, i * 16u + 8u) == 512u); // 2 MiB / 4 KiB
        assert(readLe32(descPage, i * 16u + 12u) == 0u);
    }

    // Reject unaligned PA, below-HMMIN, >HMMAXD, below-HMMINDS
    HmbChunk badAlign = { 0x80000800ULL, 16u << 20 };
    assert(!encodeHmbDescriptorList(&badAlign, 1u, caps, descPage, sizeof(descPage), &totalPages));

    HmbChunk tooSmallTotal = { 0x80000000ULL, 4u << 20 }; // 1024 pages < HMMIN(4096)
    assert(!encodeHmbDescriptorList(&tooSmallTotal, 1u, caps, descPage, sizeof(descPage), &totalPages));

    assert(!encodeHmbDescriptorList(chunks.data(), 32u, tightMaxd, descPage, sizeof(descPage), &totalPages));
    assert(!encodeHmbDescriptorList(chunks.data(), 32u, minDs, descPage, sizeof(descPage), &totalPages));

    // Set Features FID 0x0D SQE layout
    const Sqe sfEn = buildHmbSetFeaturesSqe(true, false, 16384u, 0x0000000123456000ULL, 32u);
    assert(sfEn.cdw0 == kAdminOpcSetFeatures);
    assert(sfEn.cdw10 == kFidHostMemoryBuffer);
    assert(sfEn.cdw11 == kHmbCdw11Enable);
    assert(sfEn.cdw12 == 16384u);
    assert(sfEn.cdw13 == 0x23456000u);
    assert(sfEn.cdw14 == 0x00000001u);
    assert(sfEn.cdw15 == 32u);

    const Sqe sfDis = buildHmbSetFeaturesSqe(false, false, 0u, 0ULL, 0u);
    assert(sfDis.cdw10 == kFidHostMemoryBuffer && sfDis.cdw11 == 0u);

    // Get Features FID 0x0D MUST carry valid 4 KiB-aligned non-zero PRP1
    const Sqe gfHmb = buildHmbGetFeaturesSqe(0x0000000088000000ULL);
    assert(gfHmb.cdw0 == kAdminOpcGetFeatures);
    assert(gfHmb.cdw10 == kFidHostMemoryBuffer);
    assert(gfHmb.prp1 == 0x0000000088000000ULL && (gfHmb.prp1 & kPageMask) == 0ULL);

    // HMB overshoot guard when HMPRE=6 MiB (1536 pages), HMMIN=4 MiB (1024), HMMINDS=4 MiB (1024)
    {
        HmbCaps c6m{};
        c6m.hmpre = 1536u;
        c6m.hmmin = 1024u;
        c6m.hmminds = 1024u;
        const HmbPlan p6m = planHmb(c6m, kHmbDefaultCapMiB);
        assert(p6m.supported && p6m.targetBytes == (6ULL << 20) && p6m.minChunkBytes == (4u << 20));
        uint64_t got = 0ULL;
        uint32_t chunksAlloc = 0u;
        while (got < p6m.targetBytes) {
            const uint32_t sz = calcNextHmbChunkBytes(p6m.targetBytes - got, p6m.initialChunkBytes, p6m.minChunkBytes);
            if (sz == 0u) break;
            got += sz;
            chunksAlloc++;
        }
        assert(chunksAlloc == 1u && got == (4ULL << 20) && got <= p6m.targetBytes);
    }
}

void testZeroCopyPrpAndFua()
{
    uint64_t prpList[512] = {};
    const uint64_t prpListPa = 0x90000000ULL;

    auto makeProvider = [](const std::vector<PhysSeg> &segs) {
        return [segs](uint64_t off, PhysSeg &out) -> bool {
            uint64_t pos = 0ULL;
            for (const auto &s : segs) {
                if (off < pos + s.len) {
                    const uint64_t delta = off - pos;
                    out.pa = s.pa + delta;
                    out.len = s.len - delta;
                    return true;
                }
                pos += s.len;
            }
            return false;
        };
    };

    // 1. Single 4 KiB aligned page
    {
        std::vector<PhysSeg> segs = { { 0x100000ULL, 4096ULL } };
        auto r = buildPrpDirect(0ULL, 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(segs));
        assert(r.ok && r.prpCount == 1u && r.prp1 == 0x100000ULL && r.prp2 == 0ULL);
    }

    // 2. Single unaligned sub-page (512B offset, 2048B len) -> fits in PRP1
    {
        std::vector<PhysSeg> segs = { { 0x100200ULL, 2048ULL } };
        auto r = buildPrpDirect(0ULL, 2048ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(segs));
        assert(r.ok && r.prpCount == 1u && r.prp1 == 0x100200ULL && r.prp2 == 0ULL);
    }

    // 3. Unaligned start spanning cleanly into a 4 KiB-aligned second page -> PRP1 + PRP2
    {
        std::vector<PhysSeg> segs = {
            { 0x100800ULL, 2048ULL },
            { 0x200000ULL, 2048ULL }
        };
        auto r = buildPrpDirect(0ULL, 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(segs));
        assert(r.ok && r.prpCount == 2u && r.prp1 == 0x100800ULL && r.prp2 == 0x200000ULL);
    }

    // 4. Full 1 MiB (256 scattered 4 KiB pages) -> PRP1 + PRP List (255 entries)
    {
        std::vector<PhysSeg> segs;
        for (uint32_t i = 0u; i < 256u; ++i) {
            segs.push_back(PhysSeg{ 0x40000000ULL + static_cast<uint64_t>(i) * 0x10000ULL, 4096ULL });
        }
        memset(prpList, 0, sizeof(prpList));
        auto r = buildPrpDirect(0ULL, 256ULL * 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(segs));
        assert(r.ok && r.prpCount == 256u && r.prp1 == 0x40000000ULL && r.prp2 == prpListPa);
        for (uint32_t i = 1u; i < 256u; ++i) {
            assert(prpList[i - 1u] == 0x40000000ULL + static_cast<uint64_t>(i) * 0x10000ULL);
        }
    }

    // 5. Fallback-to-bounce rejection cases
    {
        std::vector<PhysSeg> segs = {
            { 0x100000ULL, 4096ULL },
            { 0x200200ULL, 4096ULL }
        };
        assert(!buildPrpDirect(0ULL, 8192ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(segs)).ok);
    }
    {
        std::vector<PhysSeg> segs = {
            { 0x100000ULL, 2048ULL },
            { 0x200000ULL, 2048ULL }
        };
        assert(!buildPrpDirect(0ULL, 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(segs)).ok);
    }
    {
        std::vector<PhysSeg> segs = { { 0x0001000000000000ULL, 4096ULL } };
        assert(!buildPrpDirect(0ULL, 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(segs)).ok);
    }
    {
        std::vector<PhysSeg> segs = { { 0x50000000ULL, 257ULL * 4096ULL } };
        assert(!buildPrpDirect(0ULL, 257ULL * 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(segs)).ok);
    }
    // NVMe 1.4 §4.3: PRP1 MUST be 4-byte (Dword) aligned (reject +1, +2, +3 offsets)
    for (uint64_t mis = 1ULL; mis <= 3ULL; ++mis) {
        std::vector<PhysSeg> s1 = { { 0x100000ULL + mis, 512ULL } };
        assert(!buildPrpDirect(0ULL, 512ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(s1)).ok);

        std::vector<PhysSeg> s2 = {
            { 0x100000ULL + mis, 4096ULL - mis },
            { 0x200000ULL, mis }
        };
        assert(!buildPrpDirect(0ULL, 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(s2)).ok);
    }
    {
        std::vector<PhysSeg> s4 = { { 0x100004ULL, 512ULL } };
        auto r4 = buildPrpDirect(0ULL, 512ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(s4));
        assert(r4.ok && r4.prpCount == 1u && r4.prp1 == 0x100004ULL && r4.prp2 == 0ULL);
    }
    // Overflow-free 48-bit physical end address boundary check
    {
        std::vector<PhysSeg> cross48 = { { (kMaxDmaPhysAddr + 1ULL) - 2048ULL, 4096ULL } };
        assert(!buildPrpDirect(0ULL, 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(cross48)).ok);
        std::vector<PhysSeg> hugeSeg = { { 0x100000ULL, UINT64_MAX - 0x80000ULL } };
        auto rHuge = buildPrpDirect(0ULL, 4096ULL, prpListPa, prpList, kMaxPrpPages, makeProvider(hugeSeg));
        assert(rHuge.ok && rHuge.prpCount == 1u && rHuge.prp1 == 0x100000ULL);
    }

    // 6. FUA bit in Read/Write SQE CDW12 & 16-bit NLB mask
    const Sqe wrNoFua = buildRwSqe(true, false, 1u, 17u, 0x123456789ULL, 8u, 0x100000ULL, 0ULL);
    assert((wrNoFua.cdw0 & 0xFFu) == kIoOpcWrite);
    assert((wrNoFua.cdw0 >> 16) == 17u);
    assert(wrNoFua.cdw10 == 0x23456789u && wrNoFua.cdw11 == 0x1u);
    assert(wrNoFua.cdw12 == 7u);
    assert((wrNoFua.cdw12 & kRwCdw12Fua) == 0u);

    const Sqe wrFua = buildRwSqe(true, true, 1u, 42u, 100ULL, 1u, 0x100000ULL, 0ULL);
    assert((wrFua.cdw12 & kRwCdw12Fua) == kRwCdw12Fua);
    assert((wrFua.cdw12 & 0xFFFFu) == 0u);

    const Sqe rdFua = buildRwSqe(false, true, 1u, 5u, 200ULL, 16u, 0x100000ULL, 0x200000ULL);
    assert((rdFua.cdw0 & 0xFFu) == kIoOpcRead);
    assert(rdFua.cdw12 == (15u | kRwCdw12Fua));

    // Huge nblks must never bleed into bit 30 (FUA)
    const Sqe wrMask = buildRwSqe(true, false, 1u, 1u, 0ULL, (1u << 30) + 5u, 0x100000ULL, 0ULL);
    assert((wrMask.cdw12 & kRwCdw12Fua) == 0u);
    assert((wrMask.cdw12 & 0xFFFFu) == 4u);
}

void testMultiQueueQd64AndOutOfOrderCqe()
{
    QueueStateMachine qs[kMaxAsyncQueues];
    for (uint32_t i = 0u; i < kMaxAsyncQueues; ++i) {
        qs[i].init(kAsyncIoEntries, kMaxSlotsPerQueue, kMaxReqsPerQueue);
        assert(qs[i].pool.availableSlots() == kMaxSlotsPerQueue);
        assert(qs[i].pool.availableReqs() == kMaxReqsPerQueue);
    }

    // Sticky-Q0 overflow routing
    uint32_t rr = 0u;
    assert(selectAsyncQueue(4u, 0u, rr) == 0u);
    assert(selectAsyncQueue(4u, 1u, rr) == 0u);
    assert(selectAsyncQueue(4u, 2u, rr) == 0u);
    assert(selectAsyncQueue(4u, 2u, rr) == 1u);
    assert(selectAsyncQueue(4u, 2u, rr) == 2u);
    assert(selectAsyncQueue(4u, 2u, rr) == 3u);
    assert(selectAsyncQueue(4u, 2u, rr) == 0u);

    // Saturate all 4 queues to QD=64 (256 simultaneous in-flight commands)
    struct Pending { uint32_t qi; int reqIdx; int slotId; uint64_t tag; };
    std::vector<Pending> inflight;
    for (uint32_t qi = 0u; qi < kMaxAsyncQueues; ++qi) {
        for (uint32_t k = 0u; k < kMaxSlotsPerQueue; ++k) {
            int rIdx = -1, sId = -1;
            const uint64_t tag = (static_cast<uint64_t>(qi) << 32) | k;
            assert(qs[qi].reserveRequest(tag, 1u, &rIdx, &sId));
            (void)qs[qi].markSubmitted(rIdx, sId, 1000ULL + k);
            inflight.push_back(Pending{ qi, rIdx, sId, tag });
        }
        assert(qs[qi].inFlight == kMaxSlotsPerQueue);
        int rIdx = -1, sId = -1;
        assert(!qs[qi].reserveRequest(999ULL, 1u, &rIdx, &sId));
    }

    // Complete all 256 commands out of order (reversed per queue)
    for (uint32_t qi = 0u; qi < kMaxAsyncQueues; ++qi) {
        Cqe wrongPhase{};
        wrongPhase.cid = 0u;
        wrongPhase.status = static_cast<uint16_t>(qs[qi].cqPhase ^ 1u);
        assert(!qs[qi].consumeCqe(wrongPhase).matched);

        for (int k = static_cast<int>(kMaxSlotsPerQueue) - 1; k >= 0; --k) {
            const Pending &p = inflight[qi * kMaxSlotsPerQueue + static_cast<uint32_t>(k)];
            Cqe cqe{};
            cqe.cid = static_cast<uint16_t>(p.slotId);
            cqe.status = qs[qi].cqPhase;
            auto out = qs[qi].consumeCqe(cqe);
            assert(out.matched && out.reqCompleted && out.firstErrStatus == 0u && out.userTag == p.tag);
        }
        assert(qs[qi].inFlight == 0u);
        assert(qs[qi].pool.availableSlots() == kMaxSlotsPerQueue);
        assert(qs[qi].pool.availableReqs() == kMaxReqsPerQueue);
        assert(!qs[qi].pool.freeSlot(0));
        assert(!qs[qi].pool.freeReq(0));
    }

    // Multi-command request (8 cmds) with out-of-order CQE + error latching + CQ phase wrap-around
    QueueStateMachine &q = qs[0];
    for (uint32_t round = 0u; round < 40u; ++round) {
        int rIdx = -1;
        int slots[8] = {};
        assert(q.reserveRequest(0xCAFE0000ULL + round, 8u, &rIdx, slots));
        for (uint32_t c = 0u; c < 8u; ++c) {
            (void)q.markSubmitted(rIdx, slots[c], 5000ULL + round * 10u + c);
        }
        const uint32_t order[8] = { 5, 2, 7, 0, 3, 6, 1, 4 };
        for (uint32_t idx = 0u; idx < 8u; ++idx) {
            const uint32_t c = order[idx];
            Cqe cqe{};
            cqe.cid = static_cast<uint16_t>(slots[c]);
            const uint16_t errSc = (round == 5u && c == 3u) ? 0x0281u : 0u;
            cqe.status = static_cast<uint16_t>((errSc << 1) | (q.cqPhase & 1u));
            auto out = q.consumeCqe(cqe);
            assert(out.matched);
            if (idx < 7u) {
                assert(!out.reqCompleted);
            } else {
                assert(out.reqCompleted);
                assert(out.userTag == 0xCAFE0000ULL + round);
                assert(out.totalCmds == 8u);
                assert(out.firstErrStatus == (round == 5u ? 0x0281u : 0u));
            }
        }
    }
    assert(q.inFlight == 0u && q.pool.availableSlots() == kMaxSlotsPerQueue);

    // Timeout check & quarantine without CID reuse
    assert(kIoCmdTimeoutNs == 30000000000ULL);
    int rIdx = -1, sId = -1;
    assert(q.reserveRequest(0x1111ULL, 1u, &rIdx, &sId));
    (void)q.markSubmitted(rIdx, sId, 1000000ULL);
    assert(q.findTimedOutSlot(500000ULL, kIoCmdTimeoutNs) == -1);
    assert(q.findTimedOutSlot(1000000ULL + kIoCmdTimeoutNs - 1ULL) == -1);
    assert(q.findTimedOutSlot(1000000ULL + kIoCmdTimeoutNs) == sId);
    q.quarantineOnTimeout();
    assert(q.dead && q.slots[sId].quarantined && q.slots[sId].inFlight);
    int rNew = -1, sNew = -1;
    assert(!q.reserveRequest(0x2222ULL, 1u, &rNew, &sNew));
    assert(q.pool.availableSlots() == kMaxSlotsPerQueue - 1u);
    assert(q.findTimedOutSlot(1000000ULL + 2ULL * kIoCmdTimeoutNs) == -1);
    {
        Cqe lateCqe{};
        lateCqe.cid = static_cast<uint16_t>(sId);
        lateCqe.status = q.cqPhase;
        auto lateOut = q.consumeCqe(lateCqe);
        assert(lateOut.matched && lateOut.reqCompleted && lateOut.userTag == 0x1111ULL);
        assert(q.inFlight == 0u && q.pool.availableSlots() == kMaxSlotsPerQueue);
    }

    // Multi-command abortUnsubmitted() frees tail slots cleanly without double-complete or leak
    {
        QueueStateMachine qm;
        qm.init(kAsyncIoEntries, kMaxSlotsPerQueue, kMaxReqsPerQueue);
        int mr = -1;
        int mslots[8] = {};
        assert(qm.reserveRequest(0xABCDULL, 8u, &mr, mslots));
        for (uint32_t c = 0u; c < 4u; ++c) {
            (void)qm.markSubmitted(mr, mslots[c], 100ULL + c);
        }
        auto tailRes = qm.abortUnsubmitted(mr, mslots, 4u, 8u, 0x0001u);
        assert(!tailRes.reqCompleted);
        assert(qm.pool.availableSlots() == kMaxSlotsPerQueue - 4u);
        for (uint32_t c = 0u; c < 4u; ++c) {
            Cqe cqe{};
            cqe.cid = static_cast<uint16_t>(mslots[c]);
            cqe.status = qm.cqPhase;
            auto out = qm.consumeCqe(cqe);
            assert(out.matched);
            if (c < 3u) {
                assert(!out.reqCompleted);
            } else {
                assert(out.reqCompleted && out.userTag == 0xABCDULL && out.firstErrStatus == 0x0001u);
            }
        }
        assert(qm.inFlight == 0u && qm.pool.availableSlots() == kMaxSlotsPerQueue && qm.pool.availableReqs() == kMaxReqsPerQueue);

        int mr2 = -1;
        int mslots2[4] = {};
        assert(qm.reserveRequest(0xBEEFULL, 4u, &mr2, mslots2));
        auto zRes = qm.abortUnsubmitted(mr2, mslots2, 0u, 4u, 0x0002u);
        assert(zRes.reqCompleted && zRes.userTag == 0xBEEFULL && zRes.firstErrStatus == 0x0002u);
        assert(qm.pool.availableSlots() == kMaxSlotsPerQueue && qm.pool.availableReqs() == kMaxReqsPerQueue);
    }
}

void testDsmTrimWhitelistAndIscTailProtection()
{
    WritePolicy pol{};
    pol.writeEnabled = true;
    pol.totalBlocks = 2000000000ULL;
    // Range 0: macOS APFS container
    pol.writeRanges[0] = { 500000000ULL, 1499999999ULL };
    // Range 1: iSC partition (501 MiB = 1,026,048 sectors)
    pol.writeRanges[1] = { 1500000000ULL, 1501026047ULL };
    pol.writeRangeCount = 2u;
    pol.hasIscRange = true;
    pol.iscFirstLba = 1500000000ULL;
    pol.iscLastLba = 1501026047ULL;
    // Reserved 1 MiB iSC tail slack (2048 LBAs) starting at logRingFirstLba
    pol.logRingFirstLba = 1501024000ULL;

    // 1. Whole-disk unmap MUST be hard rejected
    UnmapExtent validApfs = { 500000100ULL, 256ULL };
    assert(validateUnmapRequest(pol, &validApfs, 1u, true) == DsmCheckStatus::kNotPermitted);

    // 2. MBR / GPT / ESP / Windows / out-of-gap ranges MUST be hard rejected
    UnmapExtent mbr = { 0ULL, 34ULL };
    UnmapExtent esp = { 2048ULL, 532480ULL };
    UnmapExtent win = { 10000000ULL, 1000000ULL };
    UnmapExtent aboveIsc = { 1501026048ULL, 64ULL };
    assert(validateUnmapRequest(pol, &mbr, 1u, false) == DsmCheckStatus::kNotPermitted);
    assert(validateUnmapRequest(pol, &esp, 1u, false) == DsmCheckStatus::kNotPermitted);
    assert(validateUnmapRequest(pol, &win, 1u, false) == DsmCheckStatus::kNotPermitted);
    assert(validateUnmapRequest(pol, &aboveIsc, 1u, false) == DsmCheckStatus::kNotPermitted);

    // 3. Reserved iSC tail slack MUST be hard rejected down to a single overlapping sector
    UnmapExtent iscEdgeOverlap = { pol.logRingFirstLba - 1ULL, 2ULL };
    UnmapExtent klogRegion     = { pol.logRingFirstLba, 1024ULL };
    UnmapExtent tailEnd        = { pol.logRingFirstLba + 1024ULL, 1024ULL };
    assert(validateUnmapRequest(pol, &iscEdgeOverlap, 1u, false) == DsmCheckStatus::kNotPermitted);
    assert(validateUnmapRequest(pol, &klogRegion, 1u, false) == DsmCheckStatus::kNotPermitted);
    assert(validateUnmapRequest(pol, &tailEnd, 1u, false) == DsmCheckStatus::kNotPermitted);

    // 4. Mixed batch (valid + 1 illegal) MUST reject entire request
    UnmapExtent mixed[3] = {
        { 500000000ULL, 128ULL },
        { 600000000ULL, 512ULL },
        { pol.logRingFirstLba, 1ULL }
    };
    assert(validateUnmapRequest(pol, mixed, 3u, false) == DsmCheckStatus::kNotPermitted);

    // 5. Exact valid boundary inside iSC strictly below logRingFirstLba MUST succeed
    UnmapExtent iscValidEdge = { pol.logRingFirstLba - 16ULL, 16ULL };
    assert(validateUnmapRequest(pol, &iscValidEdge, 1u, false) == DsmCheckStatus::kOk);

    // 6. Beyond disk end & null extents with non-zero count -> kBadArgument
    UnmapExtent oob = { pol.totalBlocks - 4ULL, 8ULL };
    assert(validateUnmapRequest(pol, &oob, 1u, false) == DsmCheckStatus::kBadArgument);
    assert(validateUnmapRequest(pol, nullptr, 3u, false) == DsmCheckStatus::kBadArgument);
    assert(validateUnmapRequest(pol, nullptr, 0u, false) == DsmCheckStatus::kNoOp);

    // 7. Read-only mode rejects all TRIM
    WritePolicy roPol = pol;
    roPol.writeEnabled = false;
    assert(validateUnmapRequest(roPol, &validApfs, 1u, false) == DsmCheckStatus::kNotPermitted);

    // 8. Multi-batch DSM encoding (> 256 extents -> 256 + 14) + SQE wire check
    std::vector<UnmapExtent> many;
    for (uint32_t i = 0u; i < 270u; ++i) {
        many.push_back(UnmapExtent{ 500000000ULL + static_cast<uint64_t>(i) * 100ULL, 64ULL });
    }
    assert(validateUnmapRequest(pol, many.data(), static_cast<uint32_t>(many.size()), false) == DsmCheckStatus::kOk);

    uint8_t dsmPage[4096] = {};
    DsmCursor cur{};
    int n1 = encodeNextDsmBatch(pol, many.data(), static_cast<uint32_t>(many.size()), cur, dsmPage, sizeof(dsmPage));
    assert(n1 == 256);
    assert(readLe32(dsmPage, 0u) == 0u);
    assert(readLe32(dsmPage, 4u) == 64u);
    assert(readLe64(dsmPage, 8u) == 500000000ULL);
    const Sqe dsmSqe1 = buildDsmDeallocateSqe(1u, 0xA0000000ULL, static_cast<uint32_t>(n1));
    assert(dsmSqe1.cdw0 == kIoOpcDsm && dsmSqe1.nsid == 1u && dsmSqe1.prp1 == 0xA0000000ULL);
    assert(dsmSqe1.cdw10 == 255u && dsmSqe1.cdw11 == kDsmAttrDeallocate);

    int n2 = encodeNextDsmBatch(pol, many.data(), static_cast<uint32_t>(many.size()), cur, dsmPage, sizeof(dsmPage));
    assert(n2 == 14);
    assert(readLe64(dsmPage, 8u) == 500000000ULL + 256ULL * 100ULL);
    int n3 = encodeNextDsmBatch(pol, many.data(), static_cast<uint32_t>(many.size()), cur, dsmPage, sizeof(dsmPage));
    assert(n3 == 0);

    // 9. > UINT32_MAX extent chunk splitting
    WritePolicy hugePol = pol;
    hugePol.hasIscRange = false;
    hugePol.writeRangeCount = 1u;
    hugePol.totalBlocks = 10000000000ULL;
    hugePol.writeRanges[0] = { 1000000ULL, 9000000000ULL };
    UnmapExtent huge = { 1000000ULL, 0x100000005ULL };
    DsmCursor hcur{};
    int hn = encodeNextDsmBatch(hugePol, &huge, 1u, hcur, dsmPage, sizeof(dsmPage));
    assert(hn == 2);
    assert(readLe32(dsmPage, 4u) == 0xFFFFFFFFu && readLe64(dsmPage, 8u) == 1000000ULL);
    assert(readLe32(dsmPage, 20u) == 6u && readLe64(dsmPage, 24u) == 1000000ULL + 0xFFFFFFFFULL);

    // 10. Defense-in-depth: encoder rejects unvalidated illegal extent even if caller skipped validateUnmapRequest
    DsmCursor badCur{};
    assert(encodeNextDsmBatch(pol, &klogRegion, 1u, badCur, dsmPage, sizeof(dsmPage)) == -1);
}

void testIrqEpochReaperPolicyAndDrainGate()
{
    // Hybrid micro-poll + IRQ epoch machine
    IrqWakeEpoch ep{};
    const uint64_t s0 = ep.snapshot();
    assert(!ep.changedSince(s0));
    ep.signalIrq();
    assert(ep.changedSince(s0));
    const uint64_t s1 = ep.snapshot();
    assert(!ep.changedSince(s1));

    // DWC iMSI storm guard: two-step shouldTripStorm() + publishStormFallback()
    DwcMsiStormGuard sg{};
    for (uint32_t i = 0u; i < kDwcMsiStormLimit; ++i) {
        assert(!sg.shouldTripStorm(0u));
        assert(!sg.isStormFallback());
    }
    // Non-zero status resets streak
    assert(!sg.shouldTripStorm(0x1u));
    assert(sg.emptyStreak == 0u && !sg.isStormFallback());
    for (uint32_t i = 0u; i < kDwcMsiStormLimit; ++i) {
        assert(!sg.shouldTripStorm(0u));
    }
    // 100001st empty IRQ trips storm check, yet stormFallback stays false until ISR finishes masking HW
    assert(sg.shouldTripStorm(0u));
    assert(!sg.isStormFallback());
    sg.publishStormFallback();
    assert(sg.isStormFallback());

    // Reaper wait policy + periodic CSTS/timeout health checks
    assert(computeReaperWait(true, true, 0u, 0u).kind == ReaperWaitKind::kYield);
    assert(computeReaperWait(true, true, 260u, 0u).kind == ReaperWaitKind::kDelayUs);
    auto irqSleep = computeReaperWait(true, true, 306u, 0u);
    assert(irqSleep.kind == ReaperWaitKind::kSleepIrq && irqSleep.param == 5u);
    assert(reaperWaitNeedsHealthCheck(irqSleep.kind));

    auto pollRamp = computeReaperWait(true, false, 310u, 0u);
    assert(pollRamp.kind == ReaperWaitKind::kDelayUs && pollRamp.param == 10u);
    auto pollSleep = computeReaperWait(true, false, 330u, 0u);
    assert(pollSleep.kind == ReaperWaitKind::kSleepMs && pollSleep.param == 1u);
    assert(reaperWaitNeedsHealthCheck(pollSleep.kind));
    assert(!reaperWaitNeedsHealthCheck(ReaperWaitKind::kYield));
    assert(!reaperWaitNeedsHealthCheck(ReaperWaitKind::kBlockIdle));

    // Idle -> 0 Hz unconditional block
    assert(computeReaperWait(false, false, 0u, 10u).kind == ReaperWaitKind::kYield);
    assert(computeReaperWait(false, false, 0u, 64u).kind == ReaperWaitKind::kBlockIdle);

    // Controller health & klog flush guard
    assert(canFlushKlogToController(false, true, true, kCstsRdyBit));
    assert(!canFlushKlogToController(true, true, true, kCstsRdyBit));
    assert(!canFlushKlogToController(false, false, true, kCstsRdyBit));
    assert(!canFlushKlogToController(false, true, false, kCstsRdyBit));
    assert(!canFlushKlogToController(false, true, true, kCstsRdyBit | kCstsCfsBit));
    assert(!canFlushKlogToController(false, true, true, 0xFFFFFFFFu));

    // Dirty-only klog one-shot timer policy (0 Hz when clean or draining)
    assert(!shouldArmDirtyKlogTimer(true, true, 100u, 100u, false));
    assert(shouldArmDirtyKlogTimer(true, true, 101u, 100u, false));
    assert(!shouldArmDirtyKlogTimer(true, true, 101u, 100u, true));
    assert(!shouldArmDirtyKlogTimer(true, false, 101u, 100u, false));
    assert(!shouldRearmKlogTimerAfterFlush(true, true, 200u, 200u));
    assert(!shouldRearmKlogTimerAfterFlush(true, false, 205u, 200u));
    assert(shouldRearmKlogTimerAfterFlush(true, true, 205u, 200u));

    // Lock-free DrainGate (single-threaded + TOCTOU ordering + leave underflow guard)
    DrainGate gate{};
    assert(gate.state() == DrainGate::kStateActive);
    assert(gate.tryEnter());
    assert(gate.tryEnter());
    assert(gate.activeAdmissions() == 2u);
    assert(gate.beginDrain() == 2u);
    assert(!gate.tryEnter());
    assert(!gate.isDrained([]() { return 0u; }));
    assert(gate.leave() == 1u);
    assert(!gate.isDrained([]() { return 0u; }));
    assert(gate.leave() == 0u);
    // Extra leave() at count==0 MUST NOT underflow into upper state bits
    assert(gate.leave() == 0u);
    assert(gate.state() == DrainGate::kStateDraining && gate.activeAdmissions() == 0u);
    assert(!gate.isDrained([]() { return 1u; }));
    assert(gate.isDrained([]() { return 0u; }));
    gate.markStopped();
    assert(gate.leave() == 0u && gate.state() == DrainGate::kStateStopped);
    assert(!gate.tryEnter());
    gate.resume();
    assert(gate.state() == DrainGate::kStateActive);
    assert(gate.tryEnter());
    assert(gate.leave() == 0u);

    // Deterministic TOCTOU regression: readInFlight() is never called before activeAdmissions==0
    {
        DrainGate tGate{};
        std::atomic<uint32_t> infl{0u};
        assert(tGate.tryEnter());
        tGate.beginDrain();
        bool readCalledWhileActive = false;
        assert(!tGate.isDrained([&]() {
            readCalledWhileActive = true;
            return infl.load(std::memory_order_acquire);
        }));
        assert(!readCalledWhileActive);
        infl.fetch_add(1u, std::memory_order_release);
        tGate.leave();
        assert(!tGate.isDrained([&]() { return infl.load(std::memory_order_acquire); }));
        infl.fetch_sub(1u, std::memory_order_release);
        assert(tGate.isDrained([&]() { return infl.load(std::memory_order_acquire); }));
    }

    // Multi-threaded ASan/UBSan/TSan stress test on DrainGate
    std::atomic<uint32_t> simInFlight{0u};
    std::atomic<bool> done{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&]() {
            while (!done.load(std::memory_order_acquire)) {
                if (gate.tryEnter()) {
                    simInFlight.fetch_add(1u, std::memory_order_acq_rel);
                    gate.leave();
                    simInFlight.fetch_sub(1u, std::memory_order_acq_rel);
                }
            }
        });
    }
    for (int cycle = 0; cycle < 100; ++cycle) {
        gate.beginDrain();
        while (!gate.isDrained([&]() { return simInFlight.load(std::memory_order_acquire); })) {
            std::this_thread::yield();
        }
        gate.markStopped();
        assert(gate.activeAdmissions() == 0u);
        assert(simInFlight.load(std::memory_order_acquire) == 0u);
        gate.resume();
    }
    done.store(true, std::memory_order_release);
    for (auto &w : workers) {
        w.join();
    }
    assert(gate.activeAdmissions() == 0u && simInFlight.load() == 0u);
}

void testApfsVirtualInterconnectAndDriverInvariants()
{
    // Regression guard: com.apple.filesystems.apfs::_nx_is_virtual() calls
    // strstr(Protocol Characteristics["Physical Interconnect"], "Virtual Interface").
    // Advertising PCI causes _apfs_vfsop_mount to enter iBoot ARV root-snapshot lookup and
    // panic at apfs_vfsops.c:2921 ("The global payload bytes pointer is NULL") under DarwinBoot.
    std::string selfPath(__FILE__);
    size_t slash = selfPath.find_last_of("/\\");
    std::string nvmeCppPath = (slash == std::string::npos)
        ? std::string("X1ENVMeBlock.cpp")
        : selfPath.substr(0, slash + 1) + "X1ENVMeBlock.cpp";
    std::ifstream in(nvmeCppPath);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string src = ss.str();

    assert(src.find("OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual)") != std::string::npos);
    assert(src.find("kIOPropertyPhysicalInterconnectTypePCI") == std::string::npos);
    assert(src.find("kIOPropertyMediumTypeSolidStateKey") != std::string::npos);
    assert(src.find("kIOStorageFeatureUnmap") != std::string::npos);
    assert(src.find("doUnmap(") != std::string::npos);
    assert(src.find("buildPrpDirect(") != std::string::npos);
    assert(src.find("setup_hmb_locked()") != std::string::npos);
    // Ensure zero writable CTLFLAG_ANYBODY sysctl and zero unmerged sleep/affinity symbols
    assert(src.find("CTLFLAG_ANYBODY") == std::string::npos);
    assert(src.find("armcpu_spi_set_enabled") == std::string::npos);
    assert(src.find("armcpu_spi_set_affinity") == std::string::npos);
}

} // namespace

int main()
{
    testMdtsAndQueueTopology();
    testHmbPlanningAndDescriptors();
    testZeroCopyPrpAndFua();
    testMultiQueueQd64AndOutOfOrderCqe();
    testDsmTrimWhitelistAndIscTailProtection();
    testIrqEpochReaperPolicyAndDrainGate();
    testApfsVirtualInterconnectAndDriverInvariants();
    printf("test_nvme_mq_hmb_trim: ALL PASS\n");
    return 0;
}
