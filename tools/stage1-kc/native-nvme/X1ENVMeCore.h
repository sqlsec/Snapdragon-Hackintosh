/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ENVMeCore.h — Clean-room host-testable NVMe 1.4 core policies & state machines
 * for X1ENVMeBlock (X1E80100 internal NVMe SSD).
 *
 * Written solely from the NVMe Base Specification 1.4/2.0 and Apple IOStorageFamily
 * public contracts. Zero kernel-only headers, zero floating-point operations.
 *
 * Covers:
 *   1. Controller geometry, MDTS command sizing, and queue topology planning
 *   2. Host Memory Buffer (HMB, FID 0x0D) planner & descriptor list serializer
 *   3. Zero-copy Scatter-Gather PRP builder + alignment/bounce classifier
 *   4. Multi-queue QD=64 O(1) slot/request tracker, out-of-order CQE matcher,
 *      sticky-Q0 overflow load balancer, and timeout quarantine state machine
 *   5. Whitelist-guarded DSM Deallocate (TRIM, opcode 0x09) validator & chunker
 *      strictly enforcing APFS/iSC write bounds and iSC tail log-ring isolation
 *   6. Hybrid micro-poll + IRQ wakeup epoch machine, adaptive reaper backoff,
 *      and DWC iMSI empty-IRQ storm guard
 *   7. Lock-free atomic drain gate, controller CSTS health check, and dirty-only
 *      klog timer policy
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace x1e_nvme {

// ============================================================================
// Constants & NVMe 1.4 Wire Formats
// ============================================================================

static constexpr uint32_t kPageSize             = 4096u;
static constexpr uint64_t kPageMask             = 4095ULL;
static constexpr uint64_t kMaxDmaPhysAddr       = 0x0000FFFFFFFFFFFFULL; // 48-bit physical address cap

static constexpr uint32_t kMaxAsyncQueues       = 4u;
static constexpr uint32_t kAdminEntries         = 16u;
static constexpr uint32_t kSyncIoEntries        = 32u;
static constexpr uint32_t kAsyncIoEntries       = 128u;
static constexpr uint32_t kMaxSlotsPerQueue     = 64u;
static constexpr uint32_t kMaxReqsPerQueue      = 64u;
static constexpr uint32_t kMaxReqCmds           = 32u;   // up to 32 commands per async I/O request
static constexpr uint32_t kMaxPrpPages          = 256u;  // 256 * 4 KiB = 1 MiB per single NVMe cmd
static constexpr uint64_t kMaxXferBytes         = 16ULL << 20;
static constexpr uint32_t kDefaultReadXferMiB   = 2u;
static constexpr uint32_t kDefaultWriteXferMiB  = 1u;
static constexpr uint32_t kBounceBytes          = 128u * 1024u; // 128 KiB sync/fallback bounce buffer

// NVMe Admin opcodes
static constexpr uint8_t  kAdminOpcDeleteSq     = 0x00u;
static constexpr uint8_t  kAdminOpcCreateSq     = 0x01u;
static constexpr uint8_t  kAdminOpcDeleteCq     = 0x04u;
static constexpr uint8_t  kAdminOpcCreateCq     = 0x05u;
static constexpr uint8_t  kAdminOpcIdentify     = 0x06u;
static constexpr uint8_t  kAdminOpcSetFeatures  = 0x09u;
static constexpr uint8_t  kAdminOpcGetFeatures  = 0x0Au;

// I/O command timeout threshold (30 s, accommodates SSD background GC / SLC flush)
static constexpr uint64_t kIoCmdTimeoutNs       = 30000000000ULL;

// NVMe Feature Identifiers (FID)
static constexpr uint8_t  kFidVolatileWrCache   = 0x06u;
static constexpr uint8_t  kFidNumberOfQueues    = 0x07u;
static constexpr uint8_t  kFidHostMemoryBuffer  = 0x0Du;

// NVMe NVM I/O opcodes
static constexpr uint8_t  kIoOpcFlush           = 0x00u;
static constexpr uint8_t  kIoOpcWrite           = 0x01u;
static constexpr uint8_t  kIoOpcRead            = 0x02u;
static constexpr uint8_t  kIoOpcDsm             = 0x09u;

// NVMe Read/Write CDW12 flags
static constexpr uint32_t kRwCdw12Fua           = (1u << 30); // Force Unit Access

// NVMe Identify Controller ONCS (bytes 521:520) & VWC (byte 525)
static constexpr uint16_t kOncsDsmBit           = (1u << 2);  // Dataset Management supported
static constexpr uint8_t  kVwcPresentBit        = (1u << 0);  // Volatile Write Cache present

// NVMe Dataset Management (0x09)
static constexpr uint32_t kDsmAttrDeallocate    = (1u << 2);  // AD = 1
static constexpr uint32_t kDsmMaxRangesPerCmd   = 256u;       // 256 * 16 B = 4 KiB page

// NVMe Host Memory Buffer (FID 0x0D)
static constexpr uint32_t kHmbMaxChunks         = 256u;       // 256 * 16 B = 4 KiB descriptor page
static constexpr uint32_t kHmbDefaultChunkBytes = 2u * 1024u * 1024u;
static constexpr uint32_t kHmbDefaultCapMiB     = 64u;
static constexpr uint32_t kHmbCdw11Enable       = (1u << 0);  // EHM
static constexpr uint32_t kHmbCdw11MemReturn    = (1u << 1);  // MR

// Synopsys DesignWare PCIe Root Port internal MSI registers (DBI offsets)
static constexpr uint32_t kDwcMsiAddrLo         = 0x820u;
static constexpr uint32_t kDwcMsiAddrHi         = 0x824u;
static constexpr uint32_t kDwcMsiEn0            = 0x828u;
static constexpr uint32_t kDwcMsiMask0          = 0x82Cu;
static constexpr uint32_t kDwcMsiSts0           = 0x830u;
static constexpr uint32_t kDwcMsiStormLimit     = 100000u;

struct Sqe {
    uint32_t cdw0;
    uint32_t nsid;
    uint32_t cdw2, cdw3;
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
static_assert(sizeof(Sqe) == 64u, "NVMe SQE must be 64 bytes");

struct Cqe {
    uint32_t dw0, dw1;
    uint16_t sqhd, sqid;
    uint16_t cid, status;
};
static_assert(sizeof(Cqe) == 16u, "NVMe CQE must be 16 bytes");

struct DsmRange {
    uint32_t contextAttrs;
    uint32_t lengthBlocks;
    uint64_t startLba;
};
static_assert(sizeof(DsmRange) == 16u, "NVMe DSM Range must be 16 bytes");

struct HmbDescEntry {
    uint64_t bufferAddr;
    uint32_t bufferSizePages;
    uint32_t reserved;
};
static_assert(sizeof(HmbDescEntry) == 16u, "NVMe HMB Descriptor Entry must be 16 bytes");

// Endian-safe little-endian helpers
static inline uint16_t readLe16(const uint8_t *p, size_t off)
{
    return static_cast<uint16_t>(static_cast<uint16_t>(p[off]) |
                                 (static_cast<uint16_t>(p[off + 1u]) << 8));
}

static inline uint32_t readLe32(const uint8_t *p, size_t off)
{
    return static_cast<uint32_t>(p[off]) |
           (static_cast<uint32_t>(p[off + 1u]) << 8) |
           (static_cast<uint32_t>(p[off + 2u]) << 16) |
           (static_cast<uint32_t>(p[off + 3u]) << 24);
}

static inline uint64_t readLe64(const uint8_t *p, size_t off)
{
    return static_cast<uint64_t>(readLe32(p, off)) |
           (static_cast<uint64_t>(readLe32(p, off + 4u)) << 32);
}

static inline void writeLe32(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0u] = static_cast<uint8_t>(v & 0xFFu);
    p[off + 1u] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[off + 2u] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[off + 3u] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static inline void writeLe64(uint8_t *p, size_t off, uint64_t v)
{
    writeLe32(p, off, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    writeLe32(p, off + 4u, static_cast<uint32_t>(v >> 32));
}

// ============================================================================
// 1. Controller Geometry, MDTS & Queue Topology Planner
// ============================================================================

static inline uint32_t calcMaxCmdBlks(uint8_t mdts,
                                      uint32_t capMpsMinBytes,
                                      uint64_t blockSize,
                                      uint32_t maxPrpPages = kMaxPrpPages)
{
    if (blockSize == 0ULL || maxPrpPages == 0u) {
        return 1u;
    }
    uint64_t maxBytes = static_cast<uint64_t>(maxPrpPages) * kPageSize;
    if (mdts != 0u && mdts < 20u) {
        const uint64_t base = (capMpsMinBytes > 0u) ? static_cast<uint64_t>(capMpsMinBytes) : kPageSize;
        const uint64_t mdtsBytes = base << mdts;
        if (mdtsBytes < maxBytes) {
            maxBytes = mdtsBytes;
        }
    }
    if (maxBytes < blockSize) {
        return 1u;
    }
    const uint64_t blks = maxBytes / blockSize;
    return (blks > 0xFFFFULL) ? 0xFFFFu : static_cast<uint32_t>(blks); // NVMe NLB is 16-bit (0-based)
}

struct QueueTopology {
    uint32_t asyncQueues = 0u;   // QID 1 .. asyncQueues (0 = single-queue sync fallback mode)
    uint16_t syncQueueId = 1u;   // Dedicated sync/klog/panic queue (QID = asyncQueues + 1, or 1 if mq=0)
    uint32_t totalIoQueues = 1u; // asyncQueues + 1
};

// Plan I/O queue allocation:
// - When mqEnabled == false or controllerAvail <= 1: single sync queue QID=1 (legacy-compatible).
// - When mqEnabled == true and controllerAvail >= 2: reserve 1 dedicated sync/klog/panic queue
//   and use min(maxAsync, controllerAvail - 1) independent async I/O queues (up to 4 async + 1 sync = 5).
static inline QueueTopology planQueueTopology(bool mqEnabled,
                                              uint32_t controllerAvailQueues,
                                              uint32_t maxAsync = kMaxAsyncQueues)
{
    QueueTopology topo{};
    if (!mqEnabled || controllerAvailQueues <= 1u || maxAsync == 0u) {
        topo.asyncQueues = 0u;
        topo.syncQueueId = 1u;
        topo.totalIoQueues = 1u;
        return topo;
    }
    uint32_t asyncQ = controllerAvailQueues - 1u;
    if (asyncQ > maxAsync) {
        asyncQ = maxAsync;
    }
    topo.asyncQueues = asyncQ;
    topo.syncQueueId = static_cast<uint16_t>(asyncQ + 1u);
    topo.totalIoQueues = asyncQ + 1u;
    return topo;
}

// ============================================================================
// 2. Host Memory Buffer (HMB, NVMe 1.4 FID 0x0D) Planner & Serializer
// ============================================================================

struct HmbCaps {
    uint32_t hmpre   = 0u; // Preferred size in 4 KiB units (Identify bytes 275:272)
    uint32_t hmmin   = 0u; // Minimum size in 4 KiB units (Identify bytes 279:276)
    uint32_t hmminds = 0u; // Min descriptor entry size in 4 KiB units (Identify bytes 335:332, 0=unlimited)
    uint16_t hmmaxd  = 0u; // Max descriptor entries (Identify bytes 337:336, 0=unlimited)
};

static inline HmbCaps parseHmbCaps(const uint8_t *idCtrl, size_t idLen)
{
    HmbCaps caps{};
    if (!idCtrl || idLen < 512u) {
        return caps;
    }
    caps.hmpre   = readLe32(idCtrl, 272u);
    caps.hmmin   = readLe32(idCtrl, 276u);
    caps.hmminds = readLe32(idCtrl, 332u);
    caps.hmmaxd  = readLe16(idCtrl, 336u);
    return caps;
}

struct HmbPlan {
    bool     supported         = false;
    uint32_t targetPages       = 0u; // 4 KiB pages
    uint64_t targetBytes       = 0ULL;
    uint32_t maxDescriptors    = 0u;
    uint32_t initialChunkBytes = 0u;
    uint32_t minChunkBytes     = kPageSize;
};

static inline HmbPlan planHmb(const HmbCaps &caps, uint32_t capMiB = kHmbDefaultCapMiB)
{
    HmbPlan plan{};
    if (caps.hmpre == 0u) {
        return plan;
    }
    if (capMiB == 0u || capMiB > 1024u) {
        capMiB = kHmbDefaultCapMiB;
    }
    const uint64_t capPages = static_cast<uint64_t>(capMiB) * 256ULL;
    uint64_t wantPages = caps.hmpre;
    if (wantPages > capPages) {
        wantPages = capPages;
    }
    if (wantPages < caps.hmmin) {
        // Cap is smaller than controller's mandatory minimum; cannot satisfy safely
        return plan;
    }
    uint32_t maxDesc = kHmbMaxChunks;
    if (caps.hmmaxd != 0u && caps.hmmaxd < maxDesc) {
        maxDesc = caps.hmmaxd;
    }
    if (maxDesc == 0u) {
        return plan;
    }

    const uint64_t minChunk64 = (caps.hmminds > 1u)
        ? (static_cast<uint64_t>(caps.hmminds) * kPageSize)
        : static_cast<uint64_t>(kPageSize);
    if (minChunk64 > (64ULL << 20)) {
        return plan;
    }

    const uint64_t wantBytes = wantPages * kPageSize;
    uint32_t chunkBytes = kHmbDefaultChunkBytes;
    while (static_cast<uint64_t>(chunkBytes) * maxDesc < wantBytes && chunkBytes < (64u << 20)) {
        chunkBytes <<= 1;
    }
    if (minChunk64 > chunkBytes) {
        chunkBytes = static_cast<uint32_t>(minChunk64);
    }
    if (static_cast<uint64_t>(chunkBytes) * maxDesc < wantBytes) {
        // Trim target to what fits in maxDesc * maxChunkBytes, provided it stays >= hmmin
        const uint64_t maxFitPages = (static_cast<uint64_t>(chunkBytes) * maxDesc) / kPageSize;
        if (maxFitPages < caps.hmmin || maxFitPages == 0ULL) {
            return plan;
        }
        wantPages = maxFitPages;
    }

    plan.supported = true;
    plan.targetPages = static_cast<uint32_t>(wantPages);
    plan.targetBytes = wantPages * kPageSize;
    plan.maxDescriptors = maxDesc;
    plan.initialChunkBytes = chunkBytes;
    plan.minChunkBytes = static_cast<uint32_t>(minChunk64);
    return plan;
}

struct HmbChunk {
    uint64_t pa    = 0ULL;
    uint32_t bytes = 0u;
};

static inline bool encodeHmbDescriptorList(const HmbChunk *chunks,
                                           uint32_t nChunks,
                                           const HmbCaps &caps,
                                           uint8_t *outDescPage,
                                           size_t outDescBytes,
                                           uint32_t *outTotalPages)
{
    if (!chunks || !outDescPage || !outTotalPages || nChunks == 0u || nChunks > kHmbMaxChunks) {
        return false;
    }
    if (outDescBytes < static_cast<size_t>(nChunks) * sizeof(HmbDescEntry)) {
        return false;
    }
    if (caps.hmmaxd != 0u && nChunks > caps.hmmaxd) {
        return false;
    }

    const uint64_t minChunkBytes = (caps.hmminds > 1u)
        ? (static_cast<uint64_t>(caps.hmminds) * kPageSize)
        : static_cast<uint64_t>(kPageSize);

    memset(outDescPage, 0, outDescBytes);
    uint64_t totalPages = 0ULL;
    for (uint32_t i = 0u; i < nChunks; ++i) {
        const uint64_t pa = chunks[i].pa;
        const uint32_t bytes = chunks[i].bytes;
        if (pa == 0ULL || (pa & kPageMask) != 0ULL || pa > kMaxDmaPhysAddr) {
            return false;
        }
        if (bytes == 0u || (bytes & kPageMask) != 0u || static_cast<uint64_t>(bytes) < minChunkBytes) {
            return false;
        }
        const uint32_t pages = bytes / kPageSize;
        writeLe64(outDescPage, static_cast<size_t>(i) * 16u + 0u, pa);
        writeLe32(outDescPage, static_cast<size_t>(i) * 16u + 8u, pages);
        writeLe32(outDescPage, static_cast<size_t>(i) * 16u + 12u, 0u);
        totalPages += pages;
    }
    if (totalPages == 0ULL || totalPages > 0xFFFFFFFFULL || totalPages < caps.hmmin) {
        return false;
    }
    *outTotalPages = static_cast<uint32_t>(totalPages);
    return true;
}

static inline Sqe buildHmbSetFeaturesSqe(bool enable,
                                         bool memoryReturn,
                                         uint32_t totalPages,
                                         uint64_t descListPa,
                                         uint32_t descCount)
{
    Sqe c{};
    c.cdw0 = kAdminOpcSetFeatures;
    c.cdw10 = kFidHostMemoryBuffer;
    if (enable) {
        c.cdw11 = kHmbCdw11Enable | (memoryReturn ? kHmbCdw11MemReturn : 0u);
        c.cdw12 = totalPages;
        c.cdw13 = static_cast<uint32_t>(descListPa & 0xFFFFFFF0ULL); // 16-byte aligned HMDLLA
        c.cdw14 = static_cast<uint32_t>(descListPa >> 32);
        c.cdw15 = descCount;
    } else {
        c.cdw11 = 0u; // EHM = 0
    }
    return c;
}

// NVMe 1.4 §5.21.1.13: Get Features FID 0x0D writes a 16-byte Host Memory Buffer
// Attributes Data Structure to PRP1 (MUST be a valid 4 KiB-aligned DMA address).
static inline Sqe buildHmbGetFeaturesSqe(uint64_t attrBufPa)
{
    Sqe c{};
    c.cdw0 = kAdminOpcGetFeatures;
    c.prp1 = attrBufPa;
    c.cdw10 = kFidHostMemoryBuffer; // SEL=0 (current)
    return c;
}

// Compute next HMB chunk size without ever overshooting targetBytes (HMPRE).
// Returns 0 when allocation should stop (either target reached, or remaining < minChunkBytes).
static inline uint32_t calcNextHmbChunkBytes(uint64_t remainingBytes,
                                             uint32_t curChunkBytes,
                                             uint32_t minChunkBytes)
{
    if (remainingBytes == 0ULL || minChunkBytes == 0u || curChunkBytes == 0u) {
        return 0u;
    }
    if (remainingBytes < static_cast<uint64_t>(minChunkBytes)) {
        // Never round up past targetBytes (HMPRE)
        return 0u;
    }
    uint64_t sz = (static_cast<uint64_t>(curChunkBytes) <= remainingBytes)
        ? static_cast<uint64_t>(curChunkBytes)
        : (remainingBytes & ~kPageMask);
    if (sz < static_cast<uint64_t>(minChunkBytes)) {
        sz = minChunkBytes;
    }
    if (sz > remainingBytes) {
        return 0u;
    }
    return static_cast<uint32_t>(sz);
}

// ============================================================================
// 3. Zero-Copy Scatter-Gather PRP Builder & Read/Write SQE Builder
// ============================================================================

struct PhysSeg {
    uint64_t pa  = 0ULL;
    uint64_t len = 0ULL;
};

struct PrpBuildResult {
    bool     ok       = false;
    uint64_t prp1     = 0ULL;
    uint64_t prp2     = 0ULL;
    uint32_t prpCount = 0u; // Total PRP entries (1=PRP1 only, 2=PRP1+PRP2, >=3=PRP1+list[prpCount-1])
};

// Build NVMe PRP1/PRP2/PRP-List directly from a segment provider callback:
//   nextSeg(uint64_t byteOffset, PhysSeg &out) -> bool
// Writes entries 1..(prpCount-1) directly into prpListVa[0..(prpCount-2)] when prpCount >= 3,
// avoiding any large stack scratch array (keeps kernel stack frames well below 1024 B).
template <typename NextSegFn>
static inline PrpBuildResult buildPrpDirect(uint64_t startOffset,
                                            uint64_t totalBytes,
                                            uint64_t prpListPa,
                                            uint64_t *prpListVa,
                                            uint32_t maxPrpPages,
                                            NextSegFn nextSeg)
{
    PrpBuildResult res{};
    if (totalBytes == 0ULL || maxPrpPages == 0u || maxPrpPages > 512u) {
        return res;
    }
    uint64_t offset = startOffset;
    uint64_t need = totalBytes;
    uint64_t firstPa = 0ULL;
    uint64_t secondPa = 0ULL;
    uint32_t count = 0u;

    while (need > 0ULL) {
        PhysSeg seg{};
        if (!nextSeg(offset, seg) || seg.pa == 0ULL || seg.len == 0ULL) {
            return PrpBuildResult{};
        }
        // NVMe 1.4 §4.3: ALL PRP entries (including PRP1) MUST be Dword (4-byte) aligned (bits [1:0] == 00b).
        if ((seg.pa & 3ULL) != 0ULL) {
            return PrpBuildResult{};
        }
        if (seg.pa > kMaxDmaPhysAddr) {
            return PrpBuildResult{};
        }
        const uint64_t pageOff = seg.pa & kPageMask;
        // Every segment after PRP1 MUST start on a 4 KiB page boundary
        if (count > 0u && pageOff != 0ULL) {
            return PrpBuildResult{};
        }
        const uint64_t take = (seg.len < need) ? seg.len : need;
        // Overflow-free 48-bit physical end address check
        if ((take - 1ULL) > (kMaxDmaPhysAddr - seg.pa)) {
            return PrpBuildResult{};
        }
        // Any non-final segment MUST end cleanly on a 4 KiB page boundary (no intra-page holes)
        if (take < need && (((seg.pa + take) & kPageMask) != 0ULL)) {
            return PrpBuildResult{};
        }

        uint64_t curPa = seg.pa;
        uint64_t left = take;
        while (left > 0ULL) {
            if (count >= maxPrpPages) {
                return PrpBuildResult{};
            }
            if (count == 0u) {
                firstPa = curPa;
            } else if (count == 1u) {
                secondPa = curPa;
                if (prpListVa) {
                    prpListVa[0] = curPa;
                }
            } else {
                if (!prpListVa || prpListPa == 0ULL || (prpListPa & kPageMask) != 0ULL) {
                    return PrpBuildResult{};
                }
                prpListVa[count - 1u] = curPa;
            }
            count++;

            const uint64_t toPageEnd = kPageSize - (curPa & kPageMask);
            const uint64_t step = (left < toPageEnd) ? left : toPageEnd;
            curPa += step;
            left -= step;
        }
        offset += take;
        need -= take;
    }

    if (count == 0u) {
        return PrpBuildResult{};
    }
    res.ok = true;
    res.prpCount = count;
    res.prp1 = firstPa;
    if (count == 1u) {
        res.prp2 = 0ULL;
    } else if (count == 2u) {
        res.prp2 = secondPa;
    } else {
        res.prp2 = prpListPa;
    }
    return res;
}

static inline Sqe buildRwSqe(bool write,
                             bool fua,
                             uint32_t nsid,
                             uint16_t cid,
                             uint64_t lba,
                             uint32_t nblks,
                             uint64_t prp1,
                             uint64_t prp2)
{
    Sqe sqe{};
    sqe.cdw0 = static_cast<uint32_t>(write ? kIoOpcWrite : kIoOpcRead) |
               (static_cast<uint32_t>(cid) << 16);
    sqe.nsid = nsid;
    sqe.prp1 = prp1;
    sqe.prp2 = prp2;
    sqe.cdw10 = static_cast<uint32_t>(lba & 0xFFFFFFFFULL);
    sqe.cdw11 = static_cast<uint32_t>(lba >> 32);
    sqe.cdw12 = (((nblks > 0u) ? (nblks - 1u) : 0u) & 0xFFFFu) | (fua ? kRwCdw12Fua : 0u);
    return sqe;
}

// ============================================================================
// 4. Multi-Queue QD=64 Slot/Request Tracker & Out-of-Order CQE State Machine
// ============================================================================

struct SlotPool {
    uint32_t maxSlots    = 0u;
    uint32_t maxReqs     = 0u;
    uint32_t freeSlotTop = 0u;
    uint32_t freeReqTop  = 0u;
    uint16_t freeSlots[kMaxSlotsPerQueue] = {};
    uint16_t freeReqs[kMaxReqsPerQueue]   = {};
    uint8_t  slotUsed[kMaxSlotsPerQueue]  = {};
    uint8_t  reqUsed[kMaxReqsPerQueue]    = {};

    void init(uint32_t nSlots, uint32_t nReqs)
    {
        maxSlots = (nSlots > kMaxSlotsPerQueue) ? kMaxSlotsPerQueue : nSlots;
        maxReqs  = (nReqs > kMaxReqsPerQueue) ? kMaxReqsPerQueue : nReqs;
        freeSlotTop = maxSlots;
        freeReqTop = maxReqs;
        for (uint32_t i = 0u; i < maxSlots; ++i) {
            freeSlots[i] = static_cast<uint16_t>(maxSlots - 1u - i);
            slotUsed[i] = 0u;
        }
        for (uint32_t i = 0u; i < maxReqs; ++i) {
            freeReqs[i] = static_cast<uint16_t>(maxReqs - 1u - i);
            reqUsed[i] = 0u;
        }
    }

    uint32_t availableSlots() const { return freeSlotTop; }
    uint32_t availableReqs()  const { return freeReqTop; }
    uint32_t inFlightSlots()  const { return maxSlots - freeSlotTop; }

    int allocSlot()
    {
        if (freeSlotTop == 0u) return -1;
        const uint16_t id = freeSlots[--freeSlotTop];
        slotUsed[id] = 1u;
        return static_cast<int>(id);
    }

    bool freeSlot(int id)
    {
        if (id < 0 || static_cast<uint32_t>(id) >= maxSlots || slotUsed[id] == 0u) return false;
        slotUsed[id] = 0u;
        freeSlots[freeSlotTop++] = static_cast<uint16_t>(id);
        return true;
    }

    int allocReq()
    {
        if (freeReqTop == 0u) return -1;
        const uint16_t id = freeReqs[--freeReqTop];
        reqUsed[id] = 1u;
        return static_cast<int>(id);
    }

    bool freeReq(int id)
    {
        if (id < 0 || static_cast<uint32_t>(id) >= maxReqs || reqUsed[id] == 0u) return false;
        reqUsed[id] = 0u;
        freeReqs[freeReqTop++] = static_cast<uint16_t>(id);
        return true;
    }
};

// Pure host-testable command-completion aggregator (models CID->slot->request completion
// including out-of-order CQEs, multi-command requests, and error latching).
struct CompletionOutcome {
    bool     matched        = false;
    bool     reqCompleted   = false;
    int      reqIdx         = -1;
    uint16_t nvmeStatus     = 0u;
    uint16_t firstErrStatus = 0u;
    uint64_t userTag        = 0ULL;
    uint32_t totalCmds      = 0u;
};

struct QueueStateMachine {
    struct ReqEntry {
        uint64_t userTag        = 0ULL;
        uint32_t remainingCmds  = 0u;
        uint32_t totalCmds      = 0u;
        uint16_t firstErrStatus = 0u;
        bool     inUse          = false;
    };
    struct SlotEntry {
        int16_t  reqIdx      = -1;
        bool     inFlight    = false;
        bool     quarantined = false; // Timed out while controller may still DMA: NEVER reuse CID until late CQE or hw reset
        uint64_t submitNs    = 0ULL;
    };

    SlotPool  pool{};
    ReqEntry  reqs[kMaxReqsPerQueue]{};
    SlotEntry slots[kMaxSlotsPerQueue]{};
    uint32_t  sqEntries = kAsyncIoEntries;
    uint32_t  sqTail    = 0u;
    uint32_t  cqHead    = 0u;
    uint16_t  cqPhase   = 1u;
    uint32_t  inFlight  = 0u;
    bool      dead      = false;

    void init(uint32_t entries, uint32_t maxSlots = kMaxSlotsPerQueue, uint32_t maxReqs = kMaxReqsPerQueue)
    {
        sqEntries = (entries >= 2u) ? entries : 2u;
        const uint32_t capSlots = (sqEntries - 1u < maxSlots) ? (sqEntries - 1u) : maxSlots;
        pool.init(capSlots, maxReqs);
        memset(reqs, 0, sizeof(reqs));
        memset(slots, 0, sizeof(slots));
        for (uint32_t i = 0u; i < kMaxSlotsPerQueue; ++i) {
            slots[i].reqIdx = -1;
        }
        sqTail = 0u;
        cqHead = 0u;
        cqPhase = 1u;
        inFlight = 0u;
        dead = false;
    }

    // Reserve a request and `numCmds` slots atomically (all-or-nothing)
    bool reserveRequest(uint64_t userTag, uint32_t numCmds, int *outReqIdx, int *outSlotIds)
    {
        if (dead || !outReqIdx || !outSlotIds || numCmds == 0u || numCmds > kMaxReqCmds) {
            return false;
        }
        if (pool.availableReqs() == 0u || pool.availableSlots() < numCmds) {
            return false;
        }
        const int rIdx = pool.allocReq();
        if (rIdx < 0) return false;
        for (uint32_t k = 0u; k < numCmds; ++k) {
            const int sId = pool.allocSlot();
            if (sId < 0) {
                for (uint32_t j = 0u; j < k; ++j) {
                    (void)pool.freeSlot(outSlotIds[j]);
                }
                (void)pool.freeReq(rIdx);
                return false;
            }
            outSlotIds[k] = sId;
        }
        reqs[rIdx].userTag = userTag;
        reqs[rIdx].remainingCmds = numCmds;
        reqs[rIdx].totalCmds = numCmds;
        reqs[rIdx].firstErrStatus = 0u;
        reqs[rIdx].inUse = true;
        *outReqIdx = rIdx;
        return true;
    }

    // Mark a reserved slot as submitted onto the SQ ring
    uint32_t markSubmitted(int reqIdx, int slotId, uint64_t nowNs)
    {
        slots[slotId].reqIdx = static_cast<int16_t>(reqIdx);
        slots[slotId].inFlight = true;
        slots[slotId].quarantined = false;
        slots[slotId].submitNs = nowNs;
        inFlight++;
        const uint32_t sqIdx = sqTail;
        sqTail = (sqTail + 1u) % sqEntries;
        return sqIdx;
    }

    // Quarantine queue on timeout without freeing CIDs or releasing DMA buffers while controller may still DMA.
    // Late CQEs still retire quarantined slots cleanly via consumeCqe().
    void quarantineOnTimeout()
    {
        dead = true;
        for (uint32_t s = 0u; s < pool.maxSlots; ++s) {
            if (slots[s].inFlight) {
                slots[s].quarantined = true;
            }
        }
    }

    // Cancel unsubmitted tail slots [submittedCount .. totalCmds-1] of a multi-command request.
    // Returns CompletionOutcome with reqCompleted=true if all remaining cmds are now 0 (caller must complete).
    CompletionOutcome abortUnsubmitted(int reqIdx, const int *slotIds, uint32_t submittedCount,
                                       uint32_t totalCmds, uint16_t errStatus)
    {
        CompletionOutcome out{};
        if (reqIdx < 0 || static_cast<uint32_t>(reqIdx) >= pool.maxReqs || !reqs[reqIdx].inUse) {
            return out;
        }
        const uint32_t unsubmitted = (totalCmds > submittedCount) ? (totalCmds - submittedCount) : 0u;
        for (uint32_t u = submittedCount; u < totalCmds; ++u) {
            (void)pool.freeSlot(slotIds[u]);
        }
        ReqEntry &r = reqs[reqIdx];
        if (r.firstErrStatus == 0u) {
            r.firstErrStatus = errStatus;
        }
        if (r.remainingCmds >= unsubmitted) {
            r.remainingCmds -= unsubmitted;
        } else {
            r.remainingCmds = 0u;
        }
        if (r.remainingCmds == 0u) {
            out.matched = true;
            out.reqCompleted = true;
            out.reqIdx = reqIdx;
            out.firstErrStatus = r.firstErrStatus;
            out.userTag = r.userTag;
            out.totalCmds = r.totalCmds;
            r.inUse = false;
            (void)pool.freeReq(reqIdx);
        }
        return out;
    }

    // Process one CQE with NVMe phase-tag validation and out-of-order CID matching
    CompletionOutcome consumeCqe(const Cqe &cqe)
    {
        CompletionOutcome out{};
        if ((cqe.status & 1u) != cqPhase) {
            return out;
        }
        cqHead = (cqHead + 1u) % sqEntries;
        if (cqHead == 0u) {
            cqPhase ^= 1u;
        }
        const uint16_t cid = cqe.cid;
        const uint16_t sc = static_cast<uint16_t>((cqe.status >> 1) & 0x7FFFu);
        if (cid >= pool.maxSlots || !slots[cid].inFlight) {
            return out; // Stale or spurious CID safely ignored
        }

        out.matched = true;
        out.nvmeStatus = sc;
        SlotEntry &sl = slots[cid];
        const int16_t rIdx = sl.reqIdx;
        sl.inFlight = false;
        sl.quarantined = false;
        sl.reqIdx = -1;
        if (inFlight > 0u) inFlight--;
        (void)pool.freeSlot(static_cast<int>(cid));

        if (rIdx >= 0 && static_cast<uint32_t>(rIdx) < pool.maxReqs && reqs[rIdx].inUse) {
            ReqEntry &r = reqs[rIdx];
            if (sc != 0u && r.firstErrStatus == 0u) {
                r.firstErrStatus = sc;
            }
            if (r.remainingCmds > 0u) {
                r.remainingCmds--;
            }
            if (r.remainingCmds == 0u) {
                out.reqCompleted = true;
                out.reqIdx = rIdx;
                out.firstErrStatus = r.firstErrStatus;
                out.userTag = r.userTag;
                out.totalCmds = r.totalCmds;
                r.inUse = false;
                (void)pool.freeReq(rIdx);
            }
        }
        return out;
    }

    // Find oldest non-quarantined timed-out slot (returns -1 if none)
    int findTimedOutSlot(uint64_t nowNs, uint64_t timeoutNs = kIoCmdTimeoutNs) const
    {
        for (uint32_t s = 0u; s < pool.maxSlots; ++s) {
            if (slots[s].inFlight && !slots[s].quarantined && nowNs > slots[s].submitNs &&
                (nowNs - slots[s].submitNs) >= timeoutNs) {
                return static_cast<int>(s);
            }
        }
        return -1;
    }
};

// Sticky-Q0 overflow load balancer:
// Keeps single-stream QD=1 workloads pinned to Q0 (zero cross-queue cache bouncing)
// and automatically spreads concurrent I/O across all active queues once Q0 has >=2 in-flight.
static inline uint32_t selectAsyncQueue(uint32_t numQueues,
                                        uint32_t q0InFlight,
                                        uint32_t &rrCursor)
{
    if (numQueues <= 1u) {
        return 0u;
    }
    if (q0InFlight < 2u) {
        return 0u;
    }
    const uint32_t idx = rrCursor % numQueues;
    rrCursor++;
    return idx;
}

// ============================================================================
// 5. Whitelist-Guarded DSM Deallocate (TRIM, opcode 0x09) Policy & Chunker
// ============================================================================

struct LbaRange {
    uint64_t firstLba = 0ULL;
    uint64_t lastLba  = 0ULL;
};

struct UnmapExtent {
    uint64_t blockStart = 0ULL;
    uint64_t blockCount = 0ULL;
};

struct WritePolicy {
    bool     writeEnabled    = false;
    LbaRange writeRanges[2]  = {};
    uint32_t writeRangeCount = 0u;
    bool     hasIscRange     = false;
    uint64_t iscFirstLba     = 0ULL;
    uint64_t iscLastLba      = 0ULL;
    uint64_t logRingFirstLba = 0ULL; // Start of reserved 1 MiB iSC tail (kernel log ring slack)
    uint64_t totalBlocks     = 0ULL;

    bool isWriteAllowed(uint64_t lba, uint64_t nblks) const
    {
        if (!writeEnabled || nblks == 0ULL || (nblks - 1ULL) > (UINT64_MAX - lba)) {
            return false;
        }
        const uint64_t end = lba + nblks - 1ULL;
        for (uint32_t i = 0u; i < writeRangeCount && i < 2u; ++i) {
            if (lba >= writeRanges[i].firstLba && end <= writeRanges[i].lastLba) {
                return true;
            }
        }
        return false;
    }

    // Mirrors X1ENVMeBlock::is_host_write_allowed():
    // 1. Must lie 100% inside a whitelisted Apple APFS or iSC partition;
    // 2. If it touches iSC at all, it MUST stay strictly below logRingFirstLba
    //    (protecting the reserved iSC tail log-ring slack region).
    bool isHostWriteAllowed(uint64_t lba, uint64_t nblks) const
    {
        if (!isWriteAllowed(lba, nblks)) {
            return false;
        }
        if (hasIscRange) {
            const uint64_t end = lba + nblks - 1ULL;
            const bool overlapsIsc = !(end < iscFirstLba || lba > iscLastLba);
            if (overlapsIsc && end >= logRingFirstLba) {
                return false;
            }
        }
        return true;
    }
};

enum class DsmCheckStatus : uint8_t {
    kOk = 0,
    kNoOp,
    kBadArgument,
    kNotPermitted
};

// Strictly validate ALL extents up-front BEFORE issuing any NVMe DSM command.
// Any out-of-whitelist extent, whole-disk flag, or overlap with the reserved iSC tail
// causes hard rejection (kNotPermitted).
static inline DsmCheckStatus validateUnmapRequest(const WritePolicy &policy,
                                                  const UnmapExtent *extents,
                                                  uint32_t extentsCount,
                                                  bool wholeOption)
{
    if (wholeOption) {
        return DsmCheckStatus::kNotPermitted;
    }
    if (extentsCount == 0u) {
        return DsmCheckStatus::kNoOp;
    }
    if (!extents) {
        return DsmCheckStatus::kBadArgument;
    }
    if (!policy.writeEnabled) {
        return DsmCheckStatus::kNotPermitted;
    }
    bool anyNonZero = false;
    for (uint32_t i = 0u; i < extentsCount; ++i) {
        const uint64_t start = extents[i].blockStart;
        const uint64_t count = extents[i].blockCount;
        if (count == 0ULL) {
            continue;
        }
        anyNonZero = true;
        if (start >= policy.totalBlocks || count > policy.totalBlocks - start) {
            return DsmCheckStatus::kBadArgument;
        }
        if (!policy.isHostWriteAllowed(start, count)) {
            return DsmCheckStatus::kNotPermitted;
        }
    }
    return anyNonZero ? DsmCheckStatus::kOk : DsmCheckStatus::kNoOp;
}

struct DsmCursor {
    uint32_t extentIdx = 0u;
    uint64_t curLba    = 0ULL;
    uint64_t curRem    = 0ULL;
};

// Pack the next batch of up to `maxRanges` (<= 256) 16-byte NVMe DSM Range Definitions
// into `outBuf`. Splits extents exceeding UINT32_MAX blocks and re-checks
// `policy.isHostWriteAllowed()` on every emitted range (defense-in-depth).
// Returns number of ranges written (0 when exhausted), or -1 on policy violation.
static inline int encodeNextDsmBatch(const WritePolicy &policy,
                                     const UnmapExtent *extents,
                                     uint32_t extentsCount,
                                     DsmCursor &cursor,
                                     uint8_t *outBuf,
                                     size_t outBufBytes,
                                     uint32_t maxRanges = kDsmMaxRangesPerCmd)
{
    if (!outBuf || maxRanges == 0u) {
        return -1;
    }
    if (maxRanges > kDsmMaxRangesPerCmd) {
        maxRanges = kDsmMaxRangesPerCmd;
    }
    if (outBufBytes < static_cast<size_t>(maxRanges) * sizeof(DsmRange)) {
        return -1;
    }

    uint32_t emitted = 0u;
    while (emitted < maxRanges) {
        while (cursor.curRem == 0ULL) {
            if (cursor.extentIdx >= extentsCount) {
                return static_cast<int>(emitted);
            }
            const UnmapExtent &e = extents[cursor.extentIdx++];
            if (e.blockCount == 0ULL) {
                continue;
            }
            cursor.curLba = e.blockStart;
            cursor.curRem = e.blockCount;
        }

        const uint32_t chunk = (cursor.curRem > 0xFFFFFFFFULL)
            ? 0xFFFFFFFFu
            : static_cast<uint32_t>(cursor.curRem);

        // Defense-in-depth check right before serializing onto DMA page
        if (!policy.isHostWriteAllowed(cursor.curLba, chunk)) {
            return -1;
        }

        const size_t off = static_cast<size_t>(emitted) * sizeof(DsmRange);
        writeLe32(outBuf, off + 0u, 0u);             // Context Attributes = 0
        writeLe32(outBuf, off + 4u, chunk);          // Length in logical blocks
        writeLe64(outBuf, off + 8u, cursor.curLba);  // Starting LBA

        cursor.curLba += chunk;
        cursor.curRem -= chunk;
        emitted++;
    }
    return static_cast<int>(emitted);
}

static inline Sqe buildDsmDeallocateSqe(uint32_t nsid, uint64_t dsmBufPa, uint32_t rangeCount)
{
    Sqe c{};
    c.cdw0 = kIoOpcDsm;
    c.nsid = nsid;
    c.prp1 = dsmBufPa;
    c.cdw10 = (rangeCount > 0u) ? ((rangeCount - 1u) & 0xFFu) : 0u; // NR (0-based)
    c.cdw11 = kDsmAttrDeallocate;                                    // AD = 1
    return c;
}

// ============================================================================
// 6. Hybrid Micro-Poll + IRQ Wakeup Epoch Machine & Reaper Backoff Policy
// ============================================================================

struct IrqWakeEpoch {
    volatile uint64_t epoch = 0ULL;

    uint64_t signalIrq()
    {
        return __atomic_add_fetch(&epoch, 1ULL, __ATOMIC_RELEASE);
    }

    uint64_t snapshot() const
    {
        return __atomic_load_n(&epoch, __ATOMIC_ACQUIRE);
    }

    bool changedSince(uint64_t seen) const
    {
        return __atomic_load_n(&epoch, __ATOMIC_ACQUIRE) != seen;
    }
};

struct DwcMsiStormGuard {
    uint32_t      emptyStreak   = 0u;
    volatile bool stormFallback = false;

    bool isStormFallback() const
    {
        return __atomic_load_n(&stormFallback, __ATOMIC_ACQUIRE);
    }

    // Check & update streak WITHOUT publishing stormFallback yet so ISR can mask DWC iMSI
    // strictly before publishStormFallback() makes stormFallback visible to other CPUs.
    bool shouldTripStorm(uint32_t statusBits)
    {
        if (statusBits != 0u) {
            emptyStreak = 0u;
            return false;
        }
        emptyStreak++;
        return emptyStreak > kDwcMsiStormLimit;
    }

    void publishStormFallback()
    {
        __atomic_store_n(&stormFallback, true, __ATOMIC_RELEASE);
    }

    // Convenience helper (single-step check + publish)
    bool recordIrq(uint32_t statusBits)
    {
        if (shouldTripStorm(statusBits)) {
            publishStormFallback();
            return true;
        }
        return false;
    }

    void reset()
    {
        emptyStreak = 0u;
        __atomic_store_n(&stormFallback, false, __ATOMIC_RELEASE);
    }
};

enum class ReaperWaitKind : uint8_t {
    kYield = 0,     // Ultra-short CPU yield (sub-microsecond)
    kDelayUs,       // Short IODelay(param) micro-poll
    kSleepIrq,      // Event-driven sleep on IRQ wakeEvent with safety timeout (ms)
    kSleepMs,       // Yield CPU via IOSleep(param ms) during slow stalls/flushes
    kBlockIdle      // Indefinite sleep (0 Hz idle wakeups) until submit wakes reaper
};

struct ReaperWaitAction {
    ReaperWaitKind kind  = ReaperWaitKind::kYield;
    uint32_t       param = 0u;
};

static inline ReaperWaitAction computeReaperWait(bool hasInFlight,
                                                 bool irqAttached,
                                                 uint32_t busySpins,
                                                 uint32_t idleSpins)
{
    if (hasInFlight) {
        // Phase 1: Ultra-low-latency burst yield (~1-5 us) for fast 4K completions
        if (busySpins < 256u) {
            return { ReaperWaitKind::kYield, 0u };
        }
        // Phase 2: Short 1 us micro-poll window (~50 us total)
        if (busySpins < 306u) {
            return { ReaperWaitKind::kDelayUs, 1u };
        }
        // Phase 3: If hardware IRQ is attached, sleep immediately on wakeEvent (5 ms safety timeout)
        if (irqAttached) {
            return { ReaperWaitKind::kSleepIrq, 5u };
        }
        // Phase 4 (polling fallback): brief 10 us ramp (~240 us), then IOSleep(1 ms) to avoid busy-burn
        if (busySpins < 330u) {
            return { ReaperWaitKind::kDelayUs, 10u };
        }
        return { ReaperWaitKind::kSleepMs, 1u };
    }

    // No in-flight commands: tiny burst coalesce window, then 0 Hz indefinite sleep
    if (idleSpins < 64u) {
        return { ReaperWaitKind::kYield, 0u };
    }
    return { ReaperWaitKind::kBlockIdle, 0u };
}

// Both kSleepIrq (opt-in IRQ mode) and kSleepMs (polling fallback) MUST run periodic CSTS/timeout health checks.
static inline bool reaperWaitNeedsHealthCheck(ReaperWaitKind kind)
{
    return kind == ReaperWaitKind::kSleepIrq || kind == ReaperWaitKind::kSleepMs;
}

// ============================================================================
// 7. Lock-Free Drain Gate, CSTS Health Check & Dirty-Only Klog Timer Policy
// ============================================================================

struct DrainGate {
    static constexpr uint32_t kStateActive   = 0u;
    static constexpr uint32_t kStateDraining = 1u;
    static constexpr uint32_t kStateStopped  = 2u;

    // Packed [63:32] = state, [31:0] = activeAdmissions
    volatile uint64_t stateAndCount = 0ULL;

    static constexpr uint32_t stateOf(uint64_t v) { return static_cast<uint32_t>(v >> 32); }
    static constexpr uint32_t countOf(uint64_t v) { return static_cast<uint32_t>(v & 0xFFFFFFFFULL); }
    static constexpr uint64_t pack(uint32_t st, uint32_t cnt)
    {
        return (static_cast<uint64_t>(st) << 32) | static_cast<uint64_t>(cnt);
    }

    bool tryEnter()
    {
        uint64_t cur = __atomic_load_n(&stateAndCount, __ATOMIC_ACQUIRE);
        for (;;) {
            if (stateOf(cur) != kStateActive) {
                return false;
            }
            const uint32_t cnt = countOf(cur);
            if (cnt == 0xFFFFFFFFu) {
                return false;
            }
            const uint64_t next = pack(kStateActive, cnt + 1u);
            if (__atomic_compare_exchange_n(&stateAndCount, &cur, next, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return true;
            }
        }
    }

    // CAS-protected leave(): never underflows count==0 into upper state bits
    uint32_t leave()
    {
        uint64_t cur = __atomic_load_n(&stateAndCount, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint32_t cnt = countOf(cur);
            if (cnt == 0u) {
                return 0u;
            }
            const uint64_t next = pack(stateOf(cur), cnt - 1u);
            if (__atomic_compare_exchange_n(&stateAndCount, &cur, next, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return cnt - 1u;
            }
        }
    }

    uint32_t beginDrain()
    {
        uint64_t cur = __atomic_load_n(&stateAndCount, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint64_t next = pack(kStateDraining, countOf(cur));
            if (__atomic_compare_exchange_n(&stateAndCount, &cur, next, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return countOf(cur);
            }
        }
    }

    void markStopped()
    {
        uint64_t cur = __atomic_load_n(&stateAndCount, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint64_t next = pack(kStateStopped, countOf(cur));
            if (__atomic_compare_exchange_n(&stateAndCount, &cur, next, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return;
            }
        }
    }

    void resume()
    {
        uint64_t cur = __atomic_load_n(&stateAndCount, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint64_t next = pack(kStateActive, countOf(cur));
            if (__atomic_compare_exchange_n(&stateAndCount, &cur, next, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return;
            }
        }
    }

    uint32_t state() const
    {
        return stateOf(__atomic_load_n(&stateAndCount, __ATOMIC_ACQUIRE));
    }

    uint32_t activeAdmissions() const
    {
        return countOf(__atomic_load_n(&stateAndCount, __ATOMIC_ACQUIRE));
    }

    bool admissionsDrained() const
    {
        const uint64_t v = __atomic_load_n(&stateAndCount, __ATOMIC_ACQUIRE);
        return stateOf(v) != kStateActive && countOf(v) == 0u;
    }

    // Strictly enforce reverse-producer ordering (eliminates TOCTOU):
    //   Producer: tryEnter() -> inFlight++ (RELEASE) -> leave() (RELEASE)
    //   Consumer: (1) ACQUIRE state!=Active && activeAdmissions==0,
    //             (2) ONLY THEN invoke readInFlight() and require == 0.
    template <typename ReadInFlightFn>
    bool isDrained(ReadInFlightFn readInFlight) const
    {
        if (!admissionsDrained()) {
            return false;
        }
        return readInFlight() == 0u;
    }
};

static constexpr uint32_t kCstsRdyBit = 1u << 0;
static constexpr uint32_t kCstsCfsBit = 1u << 1;

static inline bool isControllerHealthyCsts(uint32_t csts)
{
    return csts != 0xFFFFFFFFu && (csts & kCstsCfsBit) == 0u && (csts & kCstsRdyBit) != 0u;
}

static inline bool canFlushKlogToController(bool hwDmaStopped,
                                            bool syncQueueReady,
                                            bool barMapped,
                                            uint32_t csts)
{
    return !hwDmaStopped && syncQueueReady && barMapped && isControllerHealthyCsts(csts);
}

static inline bool shouldArmDirtyKlogTimer(bool klogReady,
                                           bool gateActive,
                                           uint32_t curPos,
                                           uint32_t lastPos,
                                           bool alreadyArmed)
{
    return klogReady && gateActive && !alreadyArmed && (curPos != lastPos);
}

static inline bool shouldRearmKlogTimerAfterFlush(bool klogReady,
                                                  bool gateActive,
                                                  uint32_t curPosAfterFlush,
                                                  uint32_t lastFlushedPos)
{
    return klogReady && gateActive && (curPosAfterFlush != lastFlushedPos);
}

} // namespace x1e_nvme
