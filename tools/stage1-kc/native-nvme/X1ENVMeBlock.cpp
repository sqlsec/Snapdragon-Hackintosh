// Clean-room NVMe IOBlockStorageDevice for Qualcomm X1E80100 internal NVMe SSD.
// Written from the NVMe Base Specification 1.4 and Apple IOStorageFamily headers; no Linux/Windows driver code.
//
// Features:
//   - Host Memory Buffer (HMB, NVMe 1.4 FID 0x0D, up to 64 MiB) with single heap-allocated global pool
//   - Zero-copy Scatter-Gather PRP up to controller MDTS (512 KiB - 1 MiB) with automatic bounce fallback
//   - Multi-queue async I/O (up to 4 independent I/O queues, per-queue lock, QD=64 in-flight) + dedicated sync/klog/panic queue
//   - Opt-in PCIe6a DWC internal MSI -> GICv3 SPI hybrid micro-poll/IRQ wakeup (safe default: adaptive micro-poll + 0 Hz idle sleep)
//   - Native IOBlockStorageDevice semantics: whitelist-guarded doUnmap() (DSM 0x09 Deallocate), FUA, real VWC state,
//     Virtual Interface / Internal / Solid State properties, dirty-only one-shot klog timer (0 Hz when silent)
//
// Safety: Hardware-enforced LBA write & TRIM whitelist. On startup, the driver reads the GPT and searches for
// Apple APFS (7C3457EF-0000-11AA-AA11-00306543ECAC) and iSC (69646961-6700-11AA-AA11-00306543ECAC) partitions
// strictly inside the safe gap [X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST] (the free space carved out for macOS,
// set per machine in config/machine.env and passed in by tools/stage1-kc/build-kc-x1e.sh).
// Only writes/unmaps whose [lba, lba+nblks-1] fall 100% inside those Apple partitions (and strictly below the
// reserved iSC tail log-ring slack [kLogRingFirstLba .. isc_last_lba_]) are permitted; every other write/unmap is rejected.
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "X1ENVMeCore.h"

#include "X1EPlatformShared.h"

extern "C" {
extern char x1e_klog_early[16384];
extern char * volatile x1e_klog_buf;
extern volatile uint32_t x1e_klog_cap;
extern volatile uint32_t x1e_klog_pos;
extern void (* volatile x1e_klog_flush_fn)(void);
extern "C" void x1e_klog_flush_now(void);

void thread_set_thread_name(thread_t th, const char *name);
kern_return_t clear_wait(thread_t thread, wait_result_t result);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
}

namespace {
constexpr uint64_t kEcamRootPort = 0x70000000ULL;   // PCIe segment 6, bus 0 (DWC Root Port DBI)
constexpr uint64_t kEcamSSD = 0x70100000ULL;        // PCIe segment 6, bus 1, dev 0, fn 0
constexpr unsigned kAdminEntries = x1e_nvme::kAdminEntries;
constexpr unsigned kIOEntries = x1e_nvme::kSyncIoEntries;
constexpr IOByteCount kPageSize = x1e_nvme::kPageSize;
constexpr IOByteCount kBounceBytes = x1e_nvme::kBounceBytes; // 128 KiB sync/fallback bounce buffer

// NVMe controller registers (NVMe Base Spec)
constexpr uint32_t kCAP = 0x00, kCC = 0x14, kCSTS = 0x1c;
constexpr uint32_t kAQA = 0x24, kASQ = 0x28, kACQ = 0x30;
constexpr uint32_t kCSTS_RDY = 1u, kCSTS_CFS = 2u;

using SQE = x1e_nvme::Sqe;
using CQE = x1e_nvme::Cqe;

static inline void nvmeCleanCache(const void *ptr, size_t len)
{
    const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63u);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + len + 63u) & ~uintptr_t(63u);
    for (uintptr_t p = start; p < end; p += 64u)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void nvmeInvCache(const void *ptr, size_t len)
{
    const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63u);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + len + 63u) & ~uintptr_t(63u);
    for (uintptr_t p = start; p < end; p += 64u)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint64_t nvmeNowNs()
{
    uint64_t up = 0ULL, ns = 0ULL;
    clock_get_uptime(&up);
    absolutetime_to_nanoseconds(up, &ns);
    return ns;
}

struct DMA {
    IOBufferMemoryDescriptor *md = nullptr;
    void *va = nullptr;
    uint64_t pa = 0;
    IOByteCount size = 0;

    bool alloc(IOByteCount bytes, uint64_t physMask = 0x0000FFFFFFFFF000ULL) {
        md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            bytes, physMask);
        if (!md) {
            return false;
        }
        va = md->getBytesNoCopy();
        IOByteCount seg_len = 0;
        pa = md->getPhysicalSegment(0, &seg_len, kIOMemoryMapperNone);
        if (!va || !pa || seg_len < bytes) {
            release();
            return false;
        }
        size = bytes;
        bzero(va, bytes);
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)va, bytes);
        return true;
    }

    void release() {
        if (md) {
            md->release();
            md = nullptr;
        }
        va = nullptr;
        pa = 0;
        size = 0;
    }
};

struct Mapping {
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *map = nullptr;
    volatile uint8_t *base = nullptr;

    bool map_io(uint64_t pa, IOByteCount len) {
        md = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
        if (!md) {
            return false;
        }
        map = md->createMappingInTask(kernel_task, 0, (IOOptionBits)kIOMapAnywhere | (IOOptionBits)kIOMapInhibitCache);
        if (!map) {
            release();
            return false;
        }
        base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        return base != nullptr;
    }

    uint32_t r32(uint32_t off) const { return *reinterpret_cast<volatile uint32_t *>(base + off); }
    uint16_t r16(uint32_t off) const { return *reinterpret_cast<volatile uint16_t *>(base + off); }
    void w32(uint32_t off, uint32_t v) const { *reinterpret_cast<volatile uint32_t *>(base + off) = v; __builtin_arm_dsb(0xf); }
    // SQ Tail Doorbell: orders prior SQE/PRP stores before MMIO doorbell write
    void w32_sq_db(uint32_t off, uint32_t v) const {
        __asm__ volatile("dsb oshst" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    }
    // CQ Head Doorbell: full Outer-Shareable barrier so prior CQE loads (status/cid)
    // complete BEFORE controller sees the updated CQ head and may reuse the CQE slot.
    void w32_cq_db(uint32_t off, uint32_t v) const {
        __asm__ volatile("dsb osh" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(base + off) = v;
    }
    void w16(uint32_t off, uint16_t v) const { *reinterpret_cast<volatile uint16_t *>(base + off) = v; __builtin_arm_dsb(0xf); }
    uint64_t r64(uint32_t off) const { return (uint64_t)r32(off) | ((uint64_t)r32(off + 4) << 32); }
    void w64(uint32_t off, uint64_t v) const { w32(off, (uint32_t)v); w32(off + 4, (uint32_t)(v >> 32)); }

    void release() {
        if (map) { map->release(); map = nullptr; }
        if (md) { md->release(); md = nullptr; }
        base = nullptr;
    }
};

// Walk standard PCI configuration-space capability list (PCIe Base Spec §7.5)
static uint16_t findPciCap(const Mapping &cfg, uint8_t targetId)
{
    if (!cfg.base) {
        return 0u;
    }
    const uint16_t status = cfg.r16(0x06u);
    if ((status & (1u << 4)) == 0u) {
        return 0u; // Capabilities list not present
    }
    uint16_t ptr = static_cast<uint16_t>(cfg.r16(0x34u) & 0x00FCu);
    for (unsigned step = 0u; step < 48u && ptr >= 0x40u && ptr <= 0xFCu; ++step) {
        const uint16_t hdr = cfg.r16(ptr);
        const uint8_t id = static_cast<uint8_t>(hdr & 0xFFu);
        if (id == targetId) {
            return ptr;
        }
        const uint16_t next = static_cast<uint16_t>((hdr >> 8) & 0xFCu);
        if (next == 0u || next == ptr) {
            break;
        }
        ptr = next;
    }
    return 0u;
}

struct Queue {
    DMA sq, cq;
    unsigned entries = 0, tail = 0, head = 0;
    uint16_t phase = 1, qid = 0, next_cid = 1;

    void release() {
        sq.release();
        cq.release();
    }
};

// Global single-allocation HMB pool (heap-allocated on first use to keep kext __DATA minimal;
// never freed while controller may DMA).
struct GlobalHmbPool {
    DMA chunks[x1e_nvme::kHmbMaxChunks];
    DMA desc;
    uint32_t nChunks = 0u;
    uint32_t totalPages = 0u;
    volatile uint32_t owner = 0u;
};

GlobalHmbPool *gNvmeHmbPool = nullptr;
bool gNvmeSysctlRegistered = false;

void copy_trimmed(char *dst, size_t dst_cap, const uint8_t *src, size_t n) {
    size_t len = n;
    while (len && (src[len - 1] == ' ' || src[len - 1] == 0)) {
        len--;
    }
    if (len >= dst_cap) {
        len = dst_cap - 1;
    }
    for (size_t i = 0; i < len; i++) {
        dst[i] = (src[i] >= 0x20 && src[i] < 0x7f) ? (char)src[i] : '?';
    }
    dst[len] = 0;
}
} // namespace

class X1ENVMeBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(X1ENVMeBlock)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 max) const override {
        if (capacities && max) {
            capacities[0] = blocks_ * block_size_;
        }
        return 1;
    }
    char *getVendorString() override { return vendor_; }
    char *getProductString() override { return product_; }
    char *getRevisionString() override { return revision_; }
    char *getAdditionalDeviceInfoString() override { return info_; }
    IOReturn reportBlockSize(UInt64 *size) override { *size = block_size_; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *ejectable) override { *ejectable = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *block) override { *block = blocks_ - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = true;
        if (changed) {
            *changed = false;
        }
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *removable) override { *removable = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *protect) override { *protect = !write_enabled_; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override {
        if (!enabled) {
            return kIOReturnBadArgument;
        }
        *enabled = (__atomic_load_n(&vwc_enabled_, __ATOMIC_ACQUIRE) != 0u);
        return kIOReturnSuccess;
    }
    IOReturn setWriteCacheState(bool enable) override;
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override;
    IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
                     IOStorageUnmapOptions options = 0) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

private:
    static constexpr uint32_t kReaperBatchMax = 32u;

    struct AsyncReq {
        IOMemoryDescriptor *buffer = nullptr;
        IOStorageCompletion completion{};
        IOByteCount totalBytes = 0u;
        uint32_t remainingCmds = 0u;
        uint32_t totalCmds = 0u;
        IOReturn firstErr = kIOReturnSuccess;
        bool write = false;
        bool inUse = false;
    };

    struct CmdSlot {
        int16_t reqIdx = -1;
        bool inFlight = false;
        bool quarantined = false; // Timed out while controller may still DMA: never reuse CID until late CQE or hw quiesce
        uint64_t submitNs = 0ULL;
    };

    struct DoneItem {
        IOMemoryDescriptor *buffer = nullptr;
        IOStorageCompletion completion{};
        IOReturn status = kIOReturnSuccess;
        IOByteCount actualBytes = 0u;
        uint32_t cmdCount = 0u;
        bool write = false;
    };

    struct IoQueueCtx {
        X1ENVMeBlock *owner = nullptr;
        uint32_t qIdx = 0u;
        Queue hw{};
        DMA prpPool{};
        IOLock *lock = nullptr;
        x1e_nvme::SlotPool pool{};
        AsyncReq reqs[x1e_nvme::kMaxReqsPerQueue]{};
        CmdSlot slots[x1e_nvme::kMaxSlotsPerQueue]{};
        // Per-reaper scratch buffers on heap (inside IoQueueCtx) to keep kernel stack frames < 512 B
        CQE reaperBatch[kReaperBatchMax]{};
        DoneItem reaperDone[kReaperBatchMax]{};
        volatile uint32_t inFlight = 0u;
        uint32_t slotWaiters = 0u;
        volatile uint8_t dead = 0u;           // Quarantined queue (no new admissions; late CQEs still reaped)
        volatile uint8_t reaperRun = 0u;
        volatile uint8_t reaperExited = 1u;
        volatile uint8_t reaperSleeping = 0u;
        uint32_t wakeEvent = 0u;
        uint32_t slotWaitEvent = 0u;
    };

    Mapping bar_;
    Mapping dbi_;
    DMA msi_page_;
    uint32_t dstrd_ = 0;
    uint32_t timeout_ms_ = 5000;
    Queue admin_, io_;
    DMA bounce_, prp_list_, dsm_buf_;
    IoQueueCtx *volatile queues_ = nullptr; // heap-allocated [kMaxAsyncQueues]
    IOLock *io_lock_ = nullptr;
    UInt64 blocks_ = 0;
    UInt64 block_size_ = 512;
    uint8_t mdts_ = 0;
    uint16_t oncs_ = 0;
    uint32_t max_cmd_blks_ = 256;
    volatile uint32_t num_async_queues_ = 0;
    uint32_t async_io_entries_ = x1e_nvme::kAsyncIoEntries;
    uint32_t max_slots_per_q_ = x1e_nvme::kMaxSlotsPerQueue;
    volatile uint32_t next_queue_ = 0;
    volatile uint8_t hw_dma_stopped_ = 0;
    volatile uint8_t sync_queue_ready_ = 0;

    // Feature switches (boot-args) & probed capabilities
    bool opt_mq_ = true;
    bool opt_hmb_ = true;
    bool opt_trim_ = true;
    bool opt_coherent_ = true;
    bool use_zero_copy_ = true;
    uint32_t opt_irq_spi_ = 0;
    bool vwc_present_ = false;
    volatile uint8_t vwc_enabled_ = 0;
    x1e_nvme::HmbCaps hmb_caps_{};
    volatile uint8_t hmb_enabled_ = 0;
    bool hmb_owner_ = false;
    uint32_t hmb_pages_ = 0;
    int32_t hmb_last_sc_ = 0;

    // Optional PCIe6a DWC iMSI -> GICv3 SPI state
    volatile uint8_t irq_attached_ = 0;
    uint32_t irq_intid_ = 0;
    uint32_t irq_readback_ = 0;
    uint64_t irq_router_ = 0;
    uint64_t msi_addr_ = 0;
    volatile uint64_t irq_count_ = 0;
    x1e_nvme::IrqWakeEpoch irq_epoch_{};
    x1e_nvme::DwcMsiStormGuard msi_storm_guard_{};

    // Telemetry counters
    volatile uint64_t read_ops_ = 0;
    volatile uint64_t write_ops_ = 0;
    volatile uint64_t zero_copy_ops_ = 0;
    volatile uint64_t bounce_ops_ = 0;
    volatile uint64_t fua_ops_ = 0;
    volatile uint64_t trim_ops_ = 0;
    volatile uint64_t trim_blks_ = 0;
    volatile uint64_t trim_rejected_ = 0;
    volatile uint64_t klog_timer_arms_ = 0;

    // Write whitelist & iSC tail protection
    struct WriteRange {
        uint64_t first_lba = 0;
        uint64_t last_lba = 0;
    };
    WriteRange write_ranges_[2] = {};
    unsigned write_range_count_ = 0;
    uint64_t isc_first_lba_ = 0;
    uint64_t isc_last_lba_ = 0;
    bool has_isc_range_ = false;
    bool write_enabled_ = false;
    bool write_warned_ = false;
    char vendor_[16] = "WD";
    char product_[48] = "WD PC SN740";
    char revision_[16] = "1.0";
    char info_[4] = "";

    // Drain gate & stopping flag
    x1e_nvme::DrainGate drain_gate_{};
    volatile uint8_t stopping_ = 0;

    static void publishAfterBSD(void *arg, wait_result_t);
    static void cqReaperEntry(void *arg, wait_result_t);
    static void msiIrqHandler(void *ctx);
    static void logTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void panicFlushLog(void);

    void setup_klog_ring();
    void maybe_arm_klog_timer();
    void flush_klog(bool panic_ctx, bool force_flush = false);

    IOWorkLoop *log_wl_ = nullptr;
    IOTimerEventSource *log_timer_ = nullptr;
    uint8_t *klog_page_ = nullptr;
    uint32_t klog_seq_ = 0;
    volatile uint32_t klog_last_pos_ = 0;
    volatile uint32_t klog_timer_armed_ = 0;
    bool klog_ready_ = false;
    X1EPlatformShared *shared_ = nullptr;

    void setup_hmb_locked();
    bool prepare_pcie6_msi(Mapping &ssd);
    bool attach_pcie6_irq();
    bool quiesce_controller_dma_locked();
    uint32_t bounce_max_blks() const;
    int select_live_async_queue();
    void wake_reaper(IoQueueCtx &q);
    void wake_all_reapers();
    void complete_done_batch(const DoneItem *items, uint32_t count);
    void abort_queue_inflight(IoQueueCtx &q, IOReturn err);
    void check_queue_health(IoQueueCtx &q, uint64_t &lastHealthNs);
    void cq_reaper_loop(IoQueueCtx &q);
    bool validate_prp_segments(IOMemoryDescriptor *buffer, IOByteCount total_bytes, uint32_t max_cmd_bytes) const;
    bool submit_async_zero_copy(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                                bool write, bool fua, IOStorageCompletion *completion);
    x1e_nvme::WritePolicy snapshot_write_policy() const;
    void set_max_xfer_properties(bool write, uint32_t mib);

    static X1ENVMeBlock *s_instance_;
    friend void x1e_klog_flush_now(void);
    friend int x1eNvmeStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);

    bool is_write_allowed(uint64_t lba, uint64_t nblks) const {
        if (!write_enabled_ || nblks == 0 || nblks - 1ULL > UINT64_MAX - lba) {
            return false;
        }
        const uint64_t end = lba + nblks - 1;
        for (unsigned i = 0; i < write_range_count_; i++) {
            if (lba >= write_ranges_[i].first_lba && end <= write_ranges_[i].last_lba) {
                return true;
            }
        }
        return false;
    }
    bool is_host_write_allowed(uint64_t lba, uint64_t nblks) const;
    bool wait_ready(bool ready, bool ignore_cfs = false);
    uint32_t doorbell(uint16_t qid, bool cq) const { return 0x1000u + (2u * qid + (cq ? 1u : 0u)) * (4u << dstrd_); }
    int submit(Queue &q, SQE cmd, uint32_t *dw0_out, bool panic_ctx = false);
    bool adopt_controller();
    void discover_apfs_write_whitelist();
    int rw_blocks_locked(bool write, uint64_t lba, uint32_t nblks, bool panic_ctx = false, bool fua = false);
};

OSDefineMetaClassAndStructors(X1ENVMeBlock, IOBlockStorageDevice)

X1ENVMeBlock *X1ENVMeBlock::s_instance_ = nullptr;

int x1eNvmeStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) {
        return EPERM;
    }
    char buf[448] = {};
    X1ENVMeBlock *inst = X1ENVMeBlock::s_instance_;
    if (inst) {
        const uint32_t hmbChunks = gNvmeHmbPool ? gNvmeHmbPool->nChunks : 0u;
        snprintf(buf, sizeof(buf),
                 "mq=%u q=%ux%u slots=%u sync_qid=%u mdts=%u max_kib=%llu coh=%u "
                 "hmb=%u(%uKiB/%uch,sc=%d) vwc=%u/%u trim=%u(ops=%llu,blks=%llu,rej=%llu) "
                 "irq=%u(spi=%u,cnt=%llu) zc=%llu bounce=%llu fua=%llu rd=%llu wr=%llu klog_arms=%llu",
                 inst->opt_mq_ ? 1u : 0u,
                 __atomic_load_n(&inst->num_async_queues_, __ATOMIC_ACQUIRE),
                 inst->async_io_entries_, inst->max_slots_per_q_,
                 static_cast<unsigned>(inst->io_.qid),
                 static_cast<unsigned>(inst->mdts_),
                 static_cast<unsigned long long>((static_cast<uint64_t>(inst->max_cmd_blks_) * inst->block_size_) >> 10),
                 inst->opt_coherent_ ? 1u : 0u,
                 static_cast<unsigned>(__atomic_load_n(&inst->hmb_enabled_, __ATOMIC_ACQUIRE)),
                 inst->hmb_pages_ * 4u, hmbChunks, static_cast<int>(inst->hmb_last_sc_),
                 inst->vwc_present_ ? 1u : 0u,
                 static_cast<unsigned>(__atomic_load_n(&inst->vwc_enabled_, __ATOMIC_ACQUIRE)),
                 (inst->opt_trim_ && (inst->oncs_ & x1e_nvme::kOncsDsmBit)) ? 1u : 0u,
                 static_cast<unsigned long long>(__atomic_load_n(&inst->trim_ops_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->trim_blks_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->trim_rejected_, __ATOMIC_RELAXED)),
                 static_cast<unsigned>(__atomic_load_n(&inst->irq_attached_, __ATOMIC_ACQUIRE)),
                 inst->opt_irq_spi_,
                 static_cast<unsigned long long>(__atomic_load_n(&inst->irq_count_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->zero_copy_ops_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->bounce_ops_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->fua_ops_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->read_ops_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->write_ops_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->klog_timer_arms_, __ATOMIC_RELAXED)));
    } else {
        snprintf(buf, sizeof(buf), "not_ready");
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_nvme_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, x1eNvmeStatsSysctl, "A",
                  "X1E NVMe MQ/HMB/PRP/TRIM/IRQ telemetry");

// Per-machine disk layout (config/machine.env -> -D flags). The build refuses to run without them.
#if !defined(X1E_NVME_SAFE_FIRST) || !defined(X1E_NVME_SAFE_LAST) || !defined(X1E_NVME_LOG_RING_LBA) || !defined(X1E_APFS_CONTAINER_UUID)
#error "X1E_NVME_SAFE_FIRST / X1E_NVME_SAFE_LAST / X1E_NVME_LOG_RING_LBA / X1E_APFS_CONTAINER_UUID must be set (config/machine.env)"
#endif

namespace {
constexpr uint64_t kLogRingFirstLba = X1E_NVME_LOG_RING_LBA;  // last 1 MiB of the iSC partition (tail slack after the 500 MiB container)
constexpr uint32_t kLogRingTotalBytes = 512 * 1024;   // 1024 LBAs = 512 KiB
constexpr uint32_t kLogRingHdrBytes = 64;
constexpr uint32_t kLogRingBodyCap = kLogRingTotalBytes - kLogRingHdrBytes;
} // namespace

void
X1ENVMeBlock::setup_klog_ring()
{
    if (!is_write_allowed(kLogRingFirstLba, kLogRingTotalBytes / 512)) {
        return;
    }
    klog_page_ = static_cast<uint8_t *>(IOMallocData(kLogRingTotalBytes));
    if (!klog_page_) {
        return;
    }
    bzero(klog_page_, kLogRingTotalBytes);
    // Copy early boot log from static 16 KiB kernel buffer into the 512 KiB ring body
    uint32_t early_pos = x1e_klog_pos;
    uint32_t early_cap = sizeof(x1e_klog_early);
    uint32_t copy_n = early_pos < early_cap ? early_pos : early_cap;
    if (copy_n > 0) {
        if (early_pos > early_cap) {
            uint32_t tail = early_pos % early_cap;
            memcpy(klog_page_ + kLogRingHdrBytes, x1e_klog_early + tail, early_cap - tail);
            memcpy(klog_page_ + kLogRingHdrBytes + (early_cap - tail), x1e_klog_early, tail);
        } else {
            memcpy(klog_page_ + kLogRingHdrBytes, x1e_klog_early, copy_n);
        }
    }
    x1e_klog_buf = reinterpret_cast<char *>(klog_page_ + kLogRingHdrBytes);
    x1e_klog_cap = kLogRingBodyCap;
    x1e_klog_pos = copy_n;
    __builtin_arm_dsb(0xf);

    s_instance_ = this;
    if (X1EPlatformShared *sh = x1ePlatformShared())
        __atomic_store_n(&shared_, sh, __ATOMIC_RELEASE);
    klog_ready_ = true;
    x1e_klog_flush_fn = &X1ENVMeBlock::panicFlushLog;
    flush_klog(false);

    log_wl_ = IOWorkLoop::workLoop();
    if (log_wl_) {
        log_timer_ = IOTimerEventSource::timerEventSource(this, &X1ENVMeBlock::logTimerFired);
        if (log_timer_ && log_wl_->addEventSource(log_timer_) == kIOReturnSuccess) {
            // One-shot dirty-only timer: arm once if boot log already advanced since initial flush.
            // When silent (x1e_klog_pos == klog_last_pos_), timer remains unarmed -> 0 Hz wakeups.
            maybe_arm_klog_timer();
        }
    }
}

void
X1ENVMeBlock::maybe_arm_klog_timer()
{
    if (!log_timer_ || !klog_ready_) {
        return;
    }
    const uint32_t cur_pos = x1e_klog_pos;
    const uint32_t last_pos = __atomic_load_n(&klog_last_pos_, __ATOMIC_ACQUIRE);
    const bool gate_active = (drain_gate_.state() == x1e_nvme::DrainGate::kStateActive);
    const bool armed = (__atomic_load_n(&klog_timer_armed_, __ATOMIC_ACQUIRE) != 0u);
    if (!x1e_nvme::shouldArmDirtyKlogTimer(klog_ready_, gate_active, cur_pos, last_pos, armed)) {
        return;
    }
    uint32_t expect = 0u;
    if (__atomic_compare_exchange_n(&klog_timer_armed_, &expect, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&klog_timer_arms_, 1ULL, __ATOMIC_RELAXED);
        log_timer_->setTimeoutMS(3000);
    }
}

void
X1ENVMeBlock::flush_klog(bool panic_ctx, bool force_flush)
{
    if (!klog_ready_ || !klog_page_) {
        return;
    }
    // In both normal and panic context, return immediately if controller DMA is stopped,
    // sync queue is not ready, or CSTS is unhealthy.
    const uint32_t csts = bar_.base ? bar_.r32(kCSTS) : 0xFFFFFFFFu;
    if (!x1e_nvme::canFlushKlogToController(
            __atomic_load_n(&hw_dma_stopped_, __ATOMIC_ACQUIRE) != 0u,
            __atomic_load_n(&sync_queue_ready_, __ATOMIC_ACQUIRE) != 0u,
            bar_.base != nullptr,
            csts)) {
        return;
    }
    const uint32_t cur_pos = x1e_klog_pos;
    if (!panic_ctx && !force_flush && cur_pos == __atomic_load_n(&klog_last_pos_, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (!panic_ctx) {
        IOLockLock(io_lock_);
    }
    klog_seq_++;
    memcpy(klog_page_, "X1ELOG01", 8);
    OSWriteLittleInt32(klog_page_, 8, klog_seq_);
    OSWriteLittleInt32(klog_page_, 12, cur_pos);
    OSWriteLittleInt32(klog_page_, 16, kLogRingBodyCap);
    OSWriteLittleInt32(klog_page_, 20, cur_pos > kLogRingBodyCap ? 1u : 0u);

    const uint32_t max_chunk_blks = bounce_max_blks();
    const uint32_t total_blks = kLogRingTotalBytes / (uint32_t)block_size_;
    uint32_t done_blks = 0;
    while (done_blks < total_blks) {
        const uint32_t chunk = (total_blks - done_blks < max_chunk_blks) ? (total_blks - done_blks) : max_chunk_blks;
        const uint32_t bytes = chunk * (uint32_t)block_size_;
        memcpy(bounce_.va, klog_page_ + done_blks * block_size_, bytes);
        if (rw_blocks_locked(true, kLogRingFirstLba + done_blks, chunk, panic_ctx) != 0) {
            break;
        }
        done_blks += chunk;
    }
    if (panic_ctx || force_flush) {
        SQE fl = {};
        fl.cdw0 = x1e_nvme::kIoOpcFlush;
        fl.nsid = 1;
        submit(io_, fl, nullptr, panic_ctx);
    }
    __atomic_store_n(&klog_last_pos_, cur_pos, __ATOMIC_RELEASE);
    if (!panic_ctx) {
        IOLockUnlock(io_lock_);
    }
}

void
X1ENVMeBlock::logTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *self = OSDynamicCast(X1ENVMeBlock, owner);
    if (!self) {
        return;
    }
    if (!__atomic_load_n(&self->shared_, __ATOMIC_ACQUIRE)) {
        if (X1EPlatformShared *sh = x1ePlatformShared())
            __atomic_store_n(&self->shared_, sh, __ATOMIC_RELEASE);
    }
    // Keep klog_timer_armed_ == 1 throughout flush_klog(false) so concurrent doAsyncReadWrite()
    // hot-path threads observe armed==1 and return immediately instead of blocking on log_wl_.
    self->flush_klog(false);

    // Dirty-only one-shot re-arm AFTER klog_last_pos_ has been updated: stay silent (0 Hz) if clean.
    const uint32_t cur_pos = x1e_klog_pos;
    const uint32_t last_pos = __atomic_load_n(&self->klog_last_pos_, __ATOMIC_ACQUIRE);
    const bool gate_active = (self->drain_gate_.state() == x1e_nvme::DrainGate::kStateActive);
    if (x1e_nvme::shouldRearmKlogTimerAfterFlush(self->klog_ready_, gate_active, cur_pos, last_pos)) {
        __atomic_add_fetch(&self->klog_timer_arms_, 1ULL, __ATOMIC_RELAXED);
        sender->setTimeoutMS(3000);
    } else {
        __atomic_store_n(&self->klog_timer_armed_, 0u, __ATOMIC_RELEASE);
    }
}

// Synchronous flush for other native kexts' bring-up tracing (thread context only, takes io_lock_).
extern "C" void
x1e_klog_flush_now(void)
{
    if (X1ENVMeBlock::s_instance_) {
        X1ENVMeBlock::s_instance_->flush_klog(false, true);
    }
}

void
X1ENVMeBlock::panicFlushLog(void)
{
    if (s_instance_) {
        s_instance_->flush_klog(true, true);
        // Strictly AFTER klog is flushed to NVMe, restore IT8987 EC fans to hardware AUTO
        // so a panic/watchdog reboot never strands manual low-PWM across warm reboot.
        X1EPlatformShared *shared = __atomic_load_n(&s_instance_->shared_, __ATOMIC_ACQUIRE);
        if (!shared)
            shared = x1ePlatformShared();
        if (shared) {
            if (auto fn = __atomic_load_n(&shared->ecHaltResetFn, __ATOMIC_ACQUIRE))
                fn();
        }
    }
}

bool
X1ENVMeBlock::wait_ready(bool ready, bool ignore_cfs)
{
    for (uint32_t ms = 0; ms <= timeout_ms_; ms++) {
        const uint32_t csts = bar_.r32(kCSTS);
        if (csts == 0xffffffffu || (!ignore_cfs && (csts & kCSTS_CFS))) {
            IOLog("[x1e-nvme] CSTS=0x%08x (fatal) while waiting for RDY=%d\n", csts, ready);
            return false;
        }
        if (((csts & kCSTS_RDY) != 0) == ready) {
            return true;
        }
        IODelay(1000);
    }
    IOLog("[x1e-nvme] timeout (%u ms) waiting for RDY=%d, CSTS=0x%08x\n", timeout_ms_, ready, bar_.r32(kCSTS));
    return false;
}

int
X1ENVMeBlock::submit(Queue &q, SQE cmd, uint32_t *dw0_out, bool panic_ctx)
{
    const uint16_t cid = q.next_cid++;
    cmd.cdw0 = (cmd.cdw0 & 0x0000FFFFu) | ((uint32_t)cid << 16);
    SQE *sq = static_cast<SQE *>(q.sq.va);
    sq[q.tail] = cmd;
    IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&sq[q.tail], sizeof(SQE));
    __builtin_arm_dsb(0xf);
    q.tail = (q.tail + 1) % q.entries;
    bar_.w32(doorbell(q.qid, false), q.tail);

    volatile CQE *cq = static_cast<volatile CQE *>(q.cq.va);
    bool logged_stale_cid = false;
    for (uint32_t us = 0; us < 5000000; ) {
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&cq[q.head], sizeof(CQE));
        __builtin_arm_dsb(0xf);
        const uint16_t st = cq[q.head].status;
        if ((st & 1u) == q.phase) {
            const uint16_t got_cid = cq[q.head].cid;
            const uint32_t got_dw0 = cq[q.head].dw0;
            q.head = (q.head + 1) % q.entries;
            if (q.head == 0) {
                q.phase ^= 1;
            }
            bar_.w32(doorbell(q.qid, true), q.head);
            if (got_cid != cid) {
                if (!logged_stale_cid) {
                    IOLog("[x1e-nvme] completion cid %u != submitted %u%s\n",
                          got_cid, cid, panic_ctx ? " (panic drain, continuing)" : "");
                    logged_stale_cid = true;
                }
                if (panic_ctx) {
                    continue;
                }
            }
            if (dw0_out) {
                *dw0_out = got_dw0;
            }
            return (st >> 1) & 0x7fff;
        }
        const uint32_t step = (us < 200) ? 1u : 10u;
        IODelay(step);
        us += step;
    }
    IOLog("[x1e-nvme] command opc 0x%02x qid %u timed out, CSTS=0x%08x\n", cmd.cdw0 & 0xff, q.qid, bar_.r32(kCSTS));
    return -1;
}

void
X1ENVMeBlock::setup_hmb_locked()
{
    if (!opt_hmb_) {
        IOLog("[x1e-nvme] HMB disabled by x1e-nvme-hmb=0\n");
        return;
    }
    const x1e_nvme::HmbPlan plan = x1e_nvme::planHmb(hmb_caps_, x1e_nvme::kHmbDefaultCapMiB);
    if (!plan.supported) {
        IOLog("[x1e-nvme] HMB not supported or unusable (hmpre=%u hmmin=%u hmminds=%u hmmaxd=%u)\n",
              hmb_caps_.hmpre, hmb_caps_.hmmin, hmb_caps_.hmminds, unsigned(hmb_caps_.hmmaxd));
        return;
    }
    if (!gNvmeHmbPool) {
        auto *pool = static_cast<GlobalHmbPool *>(IOMallocData(sizeof(GlobalHmbPool)));
        if (!pool) {
            IOLog("[x1e-nvme] HMB pool metadata alloc failed\n");
            return;
        }
        bzero(pool, sizeof(GlobalHmbPool));
        gNvmeHmbPool = pool;
    }
    GlobalHmbPool &pool = *gNvmeHmbPool;
    if (!hmb_owner_) {
        uint32_t expect = 0u;
        if (!__atomic_compare_exchange_n(&pool.owner, &expect, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOLog("[x1e-nvme] HMB global pool already owned\n");
            return;
        }
        hmb_owner_ = true;
    }

    const bool freshAlloc = (pool.nChunks == 0u);
    auto releaseFreshPool = [&]() {
        if (freshAlloc) {
            for (uint32_t i = 0u; i < pool.nChunks; ++i) {
                pool.chunks[i].release();
            }
            pool.nChunks = 0u;
            pool.totalPages = 0u;
            hmb_owner_ = false;
            __atomic_store_n(&pool.owner, 0u, __ATOMIC_RELEASE);
        }
    };

    if (freshAlloc) {
        if (!pool.desc.md && !pool.desc.alloc(kPageSize)) {
            IOLog("[x1e-nvme] HMB descriptor page alloc failed\n");
            releaseFreshPool();
            return;
        }
        uint64_t got = 0ULL;
        uint32_t cur = plan.initialChunkBytes;
        while (got < plan.targetBytes && pool.nChunks < plan.maxDescriptors) {
            const uint32_t sz = x1e_nvme::calcNextHmbChunkBytes(
                plan.targetBytes - got, cur, plan.minChunkBytes);
            if (sz == 0u) {
                break; // Remaining < minChunkBytes: never overshoot HMPRE
            }
            if (pool.chunks[pool.nChunks].alloc(sz)) {
                got += sz;
                pool.nChunks++;
                continue;
            }
            if (cur / 2u < plan.minChunkBytes || cur <= kPageSize) {
                break;
            }
            cur /= 2u;
        }
    } else {
        // Reusing existing physical chunks: zero them before re-enabling
        for (uint32_t i = 0u; i < pool.nChunks; ++i) {
            if (pool.chunks[i].va && pool.chunks[i].size > 0u) {
                bzero(pool.chunks[i].va, pool.chunks[i].size);
                nvmeCleanCache(pool.chunks[i].va, pool.chunks[i].size);
            }
        }
    }

    if (pool.nChunks == 0u) {
        IOLog("[x1e-nvme] HMB allocation incomplete (chunks=0)\n");
        releaseFreshPool();
        return;
    }

    // Build descriptor list directly into pool.desc.va without stack arrays
    x1e_nvme::HmbChunk *chunkDesc = static_cast<x1e_nvme::HmbChunk *>(
        IOMallocData(pool.nChunks * sizeof(x1e_nvme::HmbChunk)));
    if (!chunkDesc) {
        IOLog("[x1e-nvme] HMB chunk descriptor staging alloc failed\n");
        releaseFreshPool();
        return;
    }
    for (uint32_t i = 0u; i < pool.nChunks; ++i) {
        chunkDesc[i].pa = pool.chunks[i].pa;
        chunkDesc[i].bytes = static_cast<uint32_t>(pool.chunks[i].size);
    }
    uint32_t totalPages = 0u;
    const bool encOk = x1e_nvme::encodeHmbDescriptorList(
        chunkDesc, pool.nChunks, hmb_caps_,
        static_cast<uint8_t *>(pool.desc.va), kPageSize, &totalPages);
    IOFreeData(chunkDesc, pool.nChunks * sizeof(x1e_nvme::HmbChunk));
    if (!encOk) {
        IOLog("[x1e-nvme] HMB descriptor encode failed (chunks=%u hmmin=%u)\n", pool.nChunks, hmb_caps_.hmmin);
        releaseFreshPool(); // Never sent to controller: safe to release freshly allocated chunks
        return;
    }
    nvmeCleanCache(pool.desc.va, kPageSize);

    const SQE cmd = x1e_nvme::buildHmbSetFeaturesSqe(true, false, totalPages, pool.desc.pa, pool.nChunks);
    const int sc = submit(admin_, cmd, nullptr);
    hmb_last_sc_ = sc;
    if (sc == 0) {
        // Persist totalPages ONLY after Set Features FID 0x0D succeeds
        pool.totalPages = totalPages;
        hmb_pages_ = totalPages;
        __atomic_store_n(&hmb_enabled_, 1u, __ATOMIC_RELEASE);
        IOLog("[x1e-nvme] HMB enabled: %u KiB in %u chunks (hmpre=%u hmmin=%u hmminds=%u hmmaxd=%u)\n",
              totalPages * 4u, pool.nChunks, hmb_caps_.hmpre, hmb_caps_.hmmin,
              hmb_caps_.hmminds, unsigned(hmb_caps_.hmmaxd));
    } else {
        pool.totalPages = 0u;
        hmb_pages_ = 0u;
        __atomic_store_n(&hmb_enabled_, 0u, __ATOMIC_RELEASE);
        IOLog("[x1e-nvme] HMB Set Features FID 0x0D failed sc=%#x (continuing without HMB)\n", unsigned(sc));
    }
}

void
X1ENVMeBlock::msiIrqHandler(void *ctx)
{
    auto *self = static_cast<X1ENVMeBlock *>(ctx);
    if (!self || !self->dbi_.base) {
        return;
    }
    if (__atomic_load_n(&self->stopping_, __ATOMIC_ACQUIRE) != 0u ||
        self->msi_storm_guard_.isStormFallback()) {
        self->dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
        self->dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
        return;
    }
    const uint32_t sts = self->dbi_.r32(x1e_nvme::kDwcMsiSts0);
    if (sts != 0u) {
        self->dbi_.w32(x1e_nvme::kDwcMsiSts0, sts); // W1C drop level-triggered SPI before EOI
        (void)self->msi_storm_guard_.recordIrq(sts);
        __atomic_add_fetch(&self->irq_count_, 1ULL, __ATOMIC_RELAXED);
        self->irq_epoch_.signalIrq();
        self->wake_all_reapers();
    } else if (self->msi_storm_guard_.shouldTripStorm(0u)) {
        // Empty-IRQ storm protection: mask DWC iMSI strictly BEFORE publishing stormFallback
        // so no concurrent CPU observes isStormFallback()==true while ISR touches DBI.
        self->dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
        self->dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
        __atomic_store_n(&self->irq_attached_, 0u, __ATOMIC_RELEASE);
        self->msi_storm_guard_.publishStormFallback();
        self->irq_epoch_.signalIrq();
        self->wake_all_reapers();
    }
}

// Phase 1 of opt-in PCIe6a DWC iMSI setup (runs before Create I/O CQ):
// Programs DBI & endpoint MSI capability with MASK0=0xFFFFFFFF so NO interrupt can fire
// until queues_ and num_async_queues_ are fully initialized and attach_pcie6_irq() unmasks it.
bool
X1ENVMeBlock::prepare_pcie6_msi(Mapping &ssd)
{
    if (opt_irq_spi_ == 0u) {
        return false;
    }
    if (opt_irq_spi_ < 2u || opt_irq_spi_ > 987u) {
        IOLog("[x1e-nvme] invalid x1e-nvme-irq SPI=%u (staying in adaptive micro-poll mode)\n", opt_irq_spi_);
        return false;
    }
    if (!dbi_.map_io(kEcamRootPort, 0x1000)) {
        IOLog("[x1e-nvme] cannot map PCIe6a DBI for opt-in iMSI\n");
        return false;
    }
    const uint16_t msiCap = findPciCap(ssd, 0x05u); // PCI MSI Capability ID = 0x05
    if (msiCap == 0u) {
        IOLog("[x1e-nvme] SSD has no PCI MSI cap (0x05); staying in adaptive micro-poll mode\n");
        dbi_.release();
        return false;
    }
    const uint16_t msiCtrl = ssd.r16(msiCap + 2u);
    const bool is64 = (msiCtrl & (1u << 7)) != 0u;
    if (is64) {
        if (!msi_page_.alloc(kPageSize, 0x00000000FFFFF000ULL) && !msi_page_.alloc(kPageSize)) {
            IOLog("[x1e-nvme] MSI target page alloc failed\n");
            dbi_.release();
            return false;
        }
    } else {
        // 32-bit-only MSI capability: MUST obtain a real <4 GiB physical address; never truncate high bits.
        if (!msi_page_.alloc(kPageSize, 0x00000000FFFFF000ULL) || (msi_page_.pa >> 32) != 0ULL) {
            IOLog("[x1e-nvme] 32-bit MSI requires <4 GiB target page (pa=%#llx); staying in micro-poll mode\n",
                  static_cast<unsigned long long>(msi_page_.pa));
            msi_page_.release();
            dbi_.release();
            return false;
        }
    }
    msi_addr_ = msi_page_.pa;

    // Keep group 0 masked until attach_pcie6_irq() runs AFTER queues_ & num_async_queues_ are published
    dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
    dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
    dbi_.w32(x1e_nvme::kDwcMsiAddrLo, static_cast<uint32_t>(msi_addr_ & 0xFFFFFFFFULL));
    dbi_.w32(x1e_nvme::kDwcMsiAddrHi, static_cast<uint32_t>(msi_addr_ >> 32));
    dbi_.w32(x1e_nvme::kDwcMsiSts0, 0xFFFFFFFFu);

    // Program SSD PCI MSI capability for 1 vector (MME=0, data=0, MSI enable=1) + INTx disable
    ssd.w32(msiCap + 4u, static_cast<uint32_t>(msi_addr_ & 0xFFFFFFFFULL));
    if (is64) {
        ssd.w32(msiCap + 8u, static_cast<uint32_t>(msi_addr_ >> 32));
        ssd.w16(msiCap + 12u, 0u);
    } else {
        ssd.w16(msiCap + 8u, 0u);
    }
    const uint16_t newMsiCtrl = static_cast<uint16_t>((msiCtrl & ~(0x7u << 4)) | 0x1u);
    ssd.w16(msiCap + 2u, newMsiCtrl);
    const uint16_t ssdCmd = ssd.r16(4u);
    ssd.w16(4u, static_cast<uint16_t>(ssdCmd | (1u << 10))); // Disable legacy INTx
    return true;
}

// Phase 2 of opt-in PCIe6a DWC iMSI setup (strictly AFTER queues_ & num_async_queues_ are published)
bool
X1ENVMeBlock::attach_pcie6_irq()
{
    if (!dbi_.base || opt_irq_spi_ < 2u || opt_irq_spi_ > 987u) {
        return false;
    }
    irq_intid_ = 32u + opt_irq_spi_;
    msi_storm_guard_.reset();
    dbi_.w32(x1e_nvme::kDwcMsiSts0, 0xFFFFFFFFu);
    const IOReturn rc = armcpu_spi_attach(irq_intid_, false, &X1ENVMeBlock::msiIrqHandler, this,
                                          &irq_readback_, &irq_router_);
    if (rc != kIOReturnSuccess) {
        IOLog("[x1e-nvme] opt-in PCIe6a GIC SPI %u (INTID %u) attach failed rc=%#x -> adaptive micro-poll\n",
              opt_irq_spi_, irq_intid_, rc);
        dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
        dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
        dbi_.release();
        msi_page_.release();
        return false;
    }
    if (msi_storm_guard_.isStormFallback()) {
        // Never unmap dbi_/msi_page_ after armcpu_spi_attach() succeeded (avoids SMP UAF with ISR;
        // X1ENVMeBlock::free() releases them safely, matching the runtime storm fallback path).
        IOLog("[x1e-nvme] opt-in PCIe6a SPI %u (INTID %u) tripped storm during attach -> adaptive micro-poll\n",
              opt_irq_spi_, irq_intid_);
        dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
        dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
        return false;
    }
    __atomic_store_n(&irq_attached_, 1u, __ATOMIC_RELEASE);
    dbi_.w32(x1e_nvme::kDwcMsiEn0, 0xFFFFFFFFu);
    dbi_.w32(x1e_nvme::kDwcMsiMask0, 0u);
    IOLog("[x1e-nvme] opt-in PCIe6a DWC iMSI attached: SPI %u (INTID %u) addr=%#llx rb=%#x router=%#llx\n",
          opt_irq_spi_, irq_intid_, static_cast<unsigned long long>(msi_addr_),
          irq_readback_, static_cast<unsigned long long>(irq_router_));
    return true;
}

bool
X1ENVMeBlock::quiesce_controller_dma_locked()
{
    __atomic_store_n(&sync_queue_ready_, 0u, __ATOMIC_RELEASE);
    if (!bar_.base) {
        __atomic_store_n(&hw_dma_stopped_, 1u, __ATOMIC_RELEASE);
        return true;
    }
    const uint32_t csts = bar_.r32(kCSTS);
    if (csts == 0xFFFFFFFFu) {
        __atomic_store_n(&hw_dma_stopped_, 1u, __ATOMIC_RELEASE);
        return true;
    }
    bar_.w32(kCC, bar_.r32(kCC) & ~1u);
    const bool stopped = wait_ready(false, /*ignore_cfs=*/true);
    if (stopped) {
        __atomic_store_n(&hw_dma_stopped_, 1u, __ATOMIC_RELEASE);
    }
    return stopped;
}

uint32_t
X1ENVMeBlock::bounce_max_blks() const
{
    if (block_size_ == 0u) {
        return 1u;
    }
    uint32_t cap = static_cast<uint32_t>(kBounceBytes / block_size_);
    if (max_cmd_blks_ > 0u && max_cmd_blks_ < cap) {
        cap = max_cmd_blks_;
    }
    return (cap > 0u) ? cap : 1u;
}

int
X1ENVMeBlock::select_live_async_queue()
{
    IoQueueCtx *qs = __atomic_load_n(&queues_, __ATOMIC_ACQUIRE);
    const uint32_t nq = __atomic_load_n(&num_async_queues_, __ATOMIC_ACQUIRE);
    if (!qs || nq == 0u) {
        return -1;
    }
    uint32_t start = 0u;
    if (nq > 1u && (__atomic_load_n(&qs[0].dead, __ATOMIC_ACQUIRE) != 0u ||
                    __atomic_load_n(&qs[0].inFlight, __ATOMIC_RELAXED) >= 2u)) {
        start = __atomic_fetch_add(&next_queue_, 1u, __ATOMIC_RELAXED) % nq;
    }
    for (uint32_t i = 0u; i < nq; ++i) {
        const uint32_t idx = (start + i) % nq;
        if (__atomic_load_n(&qs[idx].dead, __ATOMIC_ACQUIRE) == 0u) {
            return static_cast<int>(idx);
        }
    }
    return -1;
}

void
X1ENVMeBlock::wake_reaper(IoQueueCtx &q)
{
    // Full Store-Load barrier (dmb ish) symmetric with reaper's store(reaperSleeping=1) + seq_cst fence + load,
    // eliminating ARMv8.3 STLR/LDADDL -> LDAPR lost-wakeup reordering.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&q.reaperSleeping, __ATOMIC_ACQUIRE) != 0u) {
        thread_wakeup(reinterpret_cast<event_t>(&q.wakeEvent));
    }
}

void
X1ENVMeBlock::wake_all_reapers()
{
    IoQueueCtx *qs = __atomic_load_n(&queues_, __ATOMIC_ACQUIRE);
    const uint32_t nq = __atomic_load_n(&num_async_queues_, __ATOMIC_ACQUIRE);
    if (!qs || nq == 0u) {
        return;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint32_t qi = 0u; qi < nq; ++qi) {
        if (__atomic_load_n(&qs[qi].reaperSleeping, __ATOMIC_ACQUIRE) != 0u) {
            thread_wakeup(reinterpret_cast<event_t>(&qs[qi].wakeEvent));
        }
    }
}

void
X1ENVMeBlock::complete_done_batch(const DoneItem *items, uint32_t count)
{
    for (uint32_t i = 0u; i < count; ++i) {
        const DoneItem &it = items[i];
        if (it.status == kIOReturnSuccess) {
            if (it.write) {
                __atomic_add_fetch(&write_ops_, 1ULL, __ATOMIC_RELAXED);
            } else {
                __atomic_add_fetch(&read_ops_, 1ULL, __ATOMIC_RELAXED);
            }
            if (it.cmdCount > 0u) {
                __atomic_add_fetch(&zero_copy_ops_, it.cmdCount, __ATOMIC_RELAXED);
            }
        }
        if (it.buffer) {
            it.buffer->complete();
            it.buffer->release();
        }
        IOStorageCompletion c = it.completion;
        IOStorage::complete(&c, it.status, (it.status == kIOReturnSuccess) ? it.actualBytes : 0u);
    }
}

void
X1ENVMeBlock::abort_queue_inflight(IoQueueCtx &q, IOReturn err)
{
    // Safety invariant: caller MUST ONLY invoke abort_queue_inflight() AFTER controller DMA
    // is confirmed stopped (hw_dma_stopped_ == 1, i.e., CSTS.RDY==0 or CSTS==0xFFFFFFFF).
    // Never release IOMemoryDescriptor or recycle CIDs while the SSD may still DMA.
    if (__atomic_load_n(&hw_dma_stopped_, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    for (;;) {
        uint32_t nDone = 0u;
        IOLockLock(q.lock);
        for (uint32_t s = 0u; s < q.pool.maxSlots && nDone < kReaperBatchMax; ++s) {
            if (!q.slots[s].inFlight) {
                continue;
            }
            q.slots[s].inFlight = false;
            q.slots[s].quarantined = false;
            const int16_t ri = q.slots[s].reqIdx;
            q.slots[s].reqIdx = -1;
            (void)q.pool.freeSlot(static_cast<int>(s));
            __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_RELEASE);
            if (ri >= 0 && static_cast<uint32_t>(ri) < x1e_nvme::kMaxReqsPerQueue && q.reqs[ri].inUse) {
                AsyncReq &r = q.reqs[ri];
                if (r.firstErr == kIOReturnSuccess) {
                    r.firstErr = err;
                }
                if (r.remainingCmds > 0u) {
                    r.remainingCmds--;
                }
                if (r.remainingCmds == 0u) {
                    q.reaperDone[nDone++] = DoneItem{ r.buffer, r.completion, r.firstErr, 0u, 0u, r.write };
                    r.buffer = nullptr;
                    r.inUse = false;
                    (void)q.pool.freeReq(static_cast<int>(ri));
                }
            }
        }
        if (q.slotWaiters > 0u) {
            IOLockWakeup(q.lock, &q.slotWaitEvent, false);
        }
        const bool more = (__atomic_load_n(&q.inFlight, __ATOMIC_ACQUIRE) > 0u);
        IOLockUnlock(q.lock);
        if (nDone > 0u) {
            complete_done_batch(q.reaperDone, nDone);
        }
        if (!more || nDone == 0u) {
            break;
        }
    }
}

void
X1ENVMeBlock::check_queue_health(IoQueueCtx &q, uint64_t &lastHealthNs)
{
    const uint64_t nowNs = nvmeNowNs();
    if (nowNs < lastHealthNs || (nowNs - lastHealthNs) < 50000000ULL) {
        return;
    }
    lastHealthNs = nowNs;

    // Only inspect CSTS MMIO on stall/health path (never on normal I/O hot path)
    const uint32_t csts = bar_.r32(kCSTS);
    if (csts == 0xFFFFFFFFu || (csts & kCSTS_CFS) || !(csts & kCSTS_RDY)) {
        __atomic_store_n(&q.dead, 1u, __ATOMIC_RELEASE);
        IOLog("[x1e-nvme] q%u fatal CSTS=0x%08x during I/O; quarantining queue\n", q.hw.qid, csts);
        if (csts == 0xFFFFFFFFu) {
            __atomic_store_n(&hw_dma_stopped_, 1u, __ATOMIC_RELEASE);
            abort_queue_inflight(q, kIOReturnIOError);
        } else if (io_lock_) {
            IOLockLock(io_lock_);
            const bool stopped = quiesce_controller_dma_locked();
            IOLockUnlock(io_lock_);
            if (stopped) {
                abort_queue_inflight(q, kIOReturnIOError);
            } else {
                IOLog("[x1e-nvme] q%u CC.EN=0 failed to drop RDY; pinning buffers to prevent DMA UAF\n", q.hw.qid);
            }
        }
        return;
    }

    // Check for >=30s non-quarantined command timeout (safe for SSD GC/SLC flush).
    // Never recycle CIDs or release DMA buffers while the SSD may still DMA:
    // quarantine queue (q.dead=1) and pin in-flight slots until late CQE or hw quiesce.
    IOLockLock(q.lock);
    const uint64_t chkNs = nvmeNowNs();
    int toSlot = -1;
    uint64_t toAgeMs = 0ULL;
    for (uint32_t s = 0u; s < q.pool.maxSlots; ++s) {
        if (q.slots[s].inFlight && !q.slots[s].quarantined && chkNs > q.slots[s].submitNs &&
            (chkNs - q.slots[s].submitNs) >= x1e_nvme::kIoCmdTimeoutNs) {
            toSlot = static_cast<int>(s);
            toAgeMs = (chkNs - q.slots[s].submitNs) / 1000000ULL;
            break;
        }
    }
    if (toSlot >= 0) {
        __atomic_store_n(&q.dead, 1u, __ATOMIC_RELEASE);
        for (uint32_t s = 0u; s < q.pool.maxSlots; ++s) {
            if (q.slots[s].inFlight) {
                q.slots[s].quarantined = true;
            }
        }
        if (q.slotWaiters > 0u) {
            IOLockWakeup(q.lock, &q.slotWaitEvent, false);
        }
    }
    IOLockUnlock(q.lock);
    if (toSlot >= 0) {
        IOLog("[x1e-nvme] q%u timeout >=30s slot=%d age=%llums sqtail=%u cqhead=%u phase=%u CSTS=0x%08x "
              "(quarantining queue; preserving DMA buffers until late CQE or hw quiesce)\n",
              q.hw.qid, toSlot, static_cast<unsigned long long>(toAgeMs),
              q.hw.tail, q.hw.head, static_cast<unsigned>(q.hw.phase), csts);
    }
}

void
X1ENVMeBlock::cqReaperEntry(void *arg, wait_result_t)
{
    auto *q = static_cast<IoQueueCtx *>(arg);
    char tname[24];
    snprintf(tname, sizeof(tname), "x1e-nvme-cq%u", q->qIdx);
    thread_set_thread_name(current_thread(), tname);
    q->owner->cq_reaper_loop(*q);
    __atomic_store_n(&q->reaperExited, 1u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void
X1ENVMeBlock::cq_reaper_loop(IoQueueCtx &q)
{
    auto *cq = reinterpret_cast<volatile CQE *>(q.hw.cq.va);
    uint32_t idleSpins = 0u;
    uint32_t busySpins = 0u;
    uint64_t lastHealthNs = nvmeNowNs();

    while (__atomic_load_n(&q.reaperRun, __ATOMIC_ACQUIRE) != 0u &&
           __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) == 0u) {
        const uint64_t seenIrqEpoch = irq_epoch_.snapshot();
        uint32_t reaped = 0u;
        while (reaped < kReaperBatchMax) {
            volatile CQE *e = &cq[q.hw.head];
            if (!opt_coherent_) {
                nvmeInvCache(const_cast<CQE *>(e), sizeof(CQE));
            }
            const uint16_t st = __atomic_load_n(&e->status, __ATOMIC_ACQUIRE);
            if ((st & 1u) != q.hw.phase) {
                break;
            }
            if (opt_coherent_) {
                // Outer-Shareable DMA read barrier (dma_rmb): orders PCIe DMA payload & CQE fields after phase check
                __asm__ volatile("dmb oshld" ::: "memory");
            }
            CQE cqe{};
            cqe.cid = e->cid;
            cqe.status = st;
            q.reaperBatch[reaped++] = cqe;
            q.hw.head = (q.hw.head + 1u) % q.hw.entries;
            if (q.hw.head == 0u) {
                q.hw.phase ^= 1u;
            }
        }

        if (reaped > 0u) {
            // CQ Head Doorbell uses dsb osh so all prior CQE loads complete BEFORE controller may overwrite CQE slot
            bar_.w32_cq_db(doorbell(q.hw.qid, true), q.hw.head);
            uint32_t nDone = 0u;
            bool wakeSlot = false;

            IOLockLock(q.lock);
            for (uint32_t i = 0u; i < reaped; ++i) {
                const uint16_t cid = q.reaperBatch[i].cid;
                const int sc = (q.reaperBatch[i].status >> 1) & 0x7FFFu;
                if (cid >= q.pool.maxSlots || !q.slots[cid].inFlight) {
                    continue;
                }
                CmdSlot &sl = q.slots[cid];
                sl.inFlight = false;
                sl.quarantined = false;
                __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_RELEASE);
                const int16_t ri = sl.reqIdx;
                sl.reqIdx = -1;
                (void)q.pool.freeSlot(static_cast<int>(cid));
                wakeSlot = true;

                if (ri >= 0 && static_cast<uint32_t>(ri) < x1e_nvme::kMaxReqsPerQueue && q.reqs[ri].inUse) {
                    AsyncReq &r = q.reqs[ri];
                    if (sc != 0 && r.firstErr == kIOReturnSuccess) {
                        r.firstErr = kIOReturnIOError;
                    }
                    if (r.remainingCmds > 0u) {
                        r.remainingCmds--;
                    }
                    if (r.remainingCmds == 0u) {
                        q.reaperDone[nDone++] = DoneItem{
                            r.buffer, r.completion, r.firstErr, r.totalBytes, r.totalCmds, r.write
                        };
                        r.buffer = nullptr;
                        r.inUse = false;
                        (void)q.pool.freeReq(static_cast<int>(ri));
                    }
                }
            }
            if (wakeSlot && q.slotWaiters > 0u) {
                IOLockWakeup(q.lock, &q.slotWaitEvent, false);
            }
            IOLockUnlock(q.lock);

            if (nDone > 0u) {
                complete_done_batch(q.reaperDone, nDone);
            }
            busySpins = 0u;
            idleSpins = 0u;
            continue;
        }

        const bool hasInFlight = (__atomic_load_n(&q.inFlight, __ATOMIC_ACQUIRE) > 0u);
        const bool irqOn = (__atomic_load_n(&irq_attached_, __ATOMIC_ACQUIRE) != 0u);
        const x1e_nvme::ReaperWaitAction act = x1e_nvme::computeReaperWait(hasInFlight, irqOn, busySpins, idleSpins);

        if (hasInFlight) {
            idleSpins = 0u;
            busySpins++;
        } else {
            busySpins = 0u;
            idleSpins++;
        }

        switch (act.kind) {
        case x1e_nvme::ReaperWaitKind::kYield:
            __asm__ volatile("yield" ::: "memory");
            break;
        case x1e_nvme::ReaperWaitKind::kDelayUs:
            IODelay(act.param);
            break;
        case x1e_nvme::ReaperWaitKind::kSleepIrq: {
            assert_wait_timeout(reinterpret_cast<event_t>(&q.wakeEvent), THREAD_UNINT, act.param, NSEC_PER_MSEC);
            __atomic_store_n(&q.reaperSleeping, 1u, __ATOMIC_SEQ_CST);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            // Re-check epoch and CQ head before sleeping to prevent lost-wakeup race
            if (irq_epoch_.changedSince(seenIrqEpoch) ||
                __atomic_load_n(&q.reaperRun, __ATOMIC_ACQUIRE) == 0u ||
                __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) != 0u ||
                ((__atomic_load_n(&cq[q.hw.head].status, __ATOMIC_ACQUIRE) & 1u) == q.hw.phase)) {
                __atomic_store_n(&q.reaperSleeping, 0u, __ATOMIC_RELEASE);
                clear_wait(current_thread(), THREAD_AWAKENED);
            } else {
                thread_block(THREAD_CONTINUE_NULL);
                __atomic_store_n(&q.reaperSleeping, 0u, __ATOMIC_RELEASE);
            }
            // Run periodic CSTS / 30s timeout health check in IRQ mode as well
            check_queue_health(q, lastHealthNs);
            break;
        }
        case x1e_nvme::ReaperWaitKind::kSleepMs: {
            IOSleep(act.param);
            check_queue_health(q, lastHealthNs);
            break;
        }
        case x1e_nvme::ReaperWaitKind::kBlockIdle: {
            // Unconditional sleep when idle -> 0 Hz periodic wakeups
            assert_wait(reinterpret_cast<event_t>(&q.wakeEvent), THREAD_UNINT);
            __atomic_store_n(&q.reaperSleeping, 1u, __ATOMIC_SEQ_CST);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(&q.inFlight, __ATOMIC_ACQUIRE) > 0u ||
                __atomic_load_n(&q.reaperRun, __ATOMIC_ACQUIRE) == 0u ||
                __atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) != 0u) {
                __atomic_store_n(&q.reaperSleeping, 0u, __ATOMIC_RELEASE);
                clear_wait(current_thread(), THREAD_AWAKENED);
                idleSpins = 0u;
            } else {
                thread_block(THREAD_CONTINUE_NULL);
                __atomic_store_n(&q.reaperSleeping, 0u, __ATOMIC_RELEASE);
                idleSpins = 0u;
            }
            break;
        }
        }
    }
    // Only abort & release DMA buffers if stop() confirmed hardware DMA has stopped
    abort_queue_inflight(q, kIOReturnAborted);
}

bool
X1ENVMeBlock::adopt_controller()
{
    Mapping rp, ssd;
    DMA ident;
    bool ok = false;
    bool irqReady = false;

    if (!rp.map_io(kEcamRootPort, 0x1000) || !ssd.map_io(kEcamSSD, 0x1000)) {
        IOLog("[x1e-nvme] cannot map ECAM\n");
        goto out;
    }
    {
        const uint32_t ssd_id = ssd.r32(0);
        if (ssd_id == 0xffffffffu || ssd_id == 0) {
            IOLog("[x1e-nvme] no SSD behind PCIe6 root port\n");
            goto out;
        }
        const uint16_t rp_cmd = rp.r16(4), ssd_cmd = ssd.r16(4);
        if ((rp_cmd & 0x6) != 0x6) {
            rp.w16(4, rp_cmd | 0x6);
        }
        if ((ssd_cmd & 0x6) != 0x6) {
            ssd.w16(4, ssd_cmd | 0x6);
        }
        const uint64_t bar0 = ((uint64_t)ssd.r32(0x14) << 32) | (ssd.r32(0x10) & ~0xfULL);
        if (!bar0 || !bar_.map_io(bar0, 0x4000)) {
            IOLog("[x1e-nvme] cannot map BAR0 0x%llx\n", bar0);
            goto out;
        }
    }
    {
        const uint64_t cap = bar_.r64(kCAP);
        dstrd_ = (uint32_t)((cap >> 32) & 0xf);
        timeout_ms_ = (uint32_t)((cap >> 24) & 0xff) * 500u;
        if (timeout_ms_ == 0) {
            timeout_ms_ = 500;
        }
        const unsigned mqes = (unsigned)(cap & 0xffff) + 1;
        const unsigned mpsmin = (unsigned)((cap >> 48) & 0xf);
        if (mpsmin != 0 || mqes < kIOEntries) {
            IOLog("[x1e-nvme] unsupported CAP=0x%016llx\n", cap);
            goto out;
        }
        async_io_entries_ = (mqes < x1e_nvme::kAsyncIoEntries) ? mqes : x1e_nvme::kAsyncIoEntries;
        max_slots_per_q_ = (async_io_entries_ > 1u) ? (async_io_entries_ - 1u) : 1u;
        if (max_slots_per_q_ > x1e_nvme::kMaxSlotsPerQueue) {
            max_slots_per_q_ = x1e_nvme::kMaxSlotsPerQueue;
        }
    }

    if (!admin_.sq.alloc(kPageSize) || !admin_.cq.alloc(kPageSize) ||
        !io_.sq.alloc(kPageSize) || !io_.cq.alloc(kPageSize) ||
        !bounce_.alloc(kBounceBytes) || !prp_list_.alloc(kPageSize) ||
        !dsm_buf_.alloc(kPageSize) || !ident.alloc(kPageSize)) {
        IOLog("[x1e-nvme] DMA allocation failed\n");
        goto out;
    }

    bar_.w32(kCC, bar_.r32(kCC) & ~1u);
    if (!wait_ready(false)) {
        goto out;
    }
    admin_.entries = kAdminEntries;
    admin_.qid = 0;
    bar_.w32(kAQA, ((kAdminEntries - 1) << 16) | (kAdminEntries - 1));
    bar_.w64(kASQ, admin_.sq.pa);
    bar_.w64(kACQ, admin_.cq.pa);
    bar_.w32(kCC, (4u << 20) | (6u << 16) | 1u);
    if (!wait_ready(true)) {
        goto out;
    }

    // Identify Controller
    {
        SQE c = {};
        c.cdw0 = x1e_nvme::kAdminOpcIdentify;
        c.prp1 = ident.pa;
        c.cdw10 = 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        __builtin_arm_dsb(0xf);
        const uint8_t *id = static_cast<const uint8_t *>(ident.va);
        copy_trimmed(product_, sizeof(product_), id + 24, 40);
        copy_trimmed(revision_, sizeof(revision_), id + 64, 8);
        mdts_ = id[77];
        oncs_ = OSReadLittleInt16(id, 520);
        vwc_present_ = (id[525] & x1e_nvme::kVwcPresentBit) != 0u;
        hmb_caps_ = x1e_nvme::parseHmbCaps(id, kPageSize);
        IOLog("[x1e-nvme] Identify: mdts=%u oncs=%#x vwc=%u hmpre=%u hmmin=%u\n",
              unsigned(mdts_), unsigned(oncs_), vwc_present_ ? 1u : 0u,
              hmb_caps_.hmpre, hmb_caps_.hmmin);
    }

    // Probe real Volatile Write Cache state via Get Features FID 0x06.
    // If VWC is present, default conservatively to enabled=1 unless GetFeatures explicitly reports 0.
    if (vwc_present_) {
        __atomic_store_n(&vwc_enabled_, 1u, __ATOMIC_RELEASE);
        SQE gf = {};
        gf.cdw0 = x1e_nvme::kAdminOpcGetFeatures;
        gf.cdw10 = x1e_nvme::kFidVolatileWrCache;
        uint32_t dw0 = 0u;
        if (submit(admin_, gf, &dw0) == 0) {
            __atomic_store_n(&vwc_enabled_, (dw0 & 1u) ? 1u : 0u, __ATOMIC_RELEASE);
        }
        IOLog("[x1e-nvme] VWC: present=1 enabled=%u\n",
              unsigned(__atomic_load_n(&vwc_enabled_, __ATOMIC_ACQUIRE)));
    } else {
        __atomic_store_n(&vwc_enabled_, 0u, __ATOMIC_RELEASE);
    }

    // Identify Namespace 1
    {
        bzero(ident.va, kPageSize);
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        SQE c = {};
        c.cdw0 = x1e_nvme::kAdminOpcIdentify;
        c.nsid = 1;
        c.prp1 = ident.pa;
        c.cdw10 = 0;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        __builtin_arm_dsb(0xf);
        const uint8_t *ns = static_cast<const uint8_t *>(ident.va);
        blocks_ = OSReadLittleInt64(ns, 0);
        const unsigned flbas = ns[26] & 0xf;
        const unsigned lbads = ns[128 + 4 * flbas + 2];
        // Validate lbads strictly in [9..12] (512..4096 B) BEFORE shift to avoid UB
        if (blocks_ == 0 || lbads < 9u || lbads > 12u) {
            IOLog("[x1e-nvme] invalid NS1 geometry: blocks=%llu lbads=%u\n", blocks_, lbads);
            goto out;
        }
        block_size_ = 1ULL << lbads;
    }

    max_cmd_blks_ = x1e_nvme::calcMaxCmdBlks(mdts_, kPageSize, block_size_, x1e_nvme::kMaxPrpPages);

    // Enable Host Memory Buffer (FID 0x0D) before creating I/O queues
    setup_hmb_locked();

    // Phase 1 of optional PCIe6a DWC iMSI setup (MASK0=0xFFFFFFFF; armcpu_spi_attach deferred until queues_ ready)
    irqReady = prepare_pcie6_msi(ssd);

    // Request up to 5 I/O queue pairs (4 async + 1 dedicated sync/klog/panic queue).
    // Only allocate async queues & reapers when both opt_mq_ and opt_coherent_ are enabled.
    {
        const bool wantAsync = opt_mq_ && opt_coherent_;
        uint32_t controllerAvail = 1u;
        if (wantAsync) {
            const uint32_t wantQueues = x1e_nvme::kMaxAsyncQueues + 1u;
            uint32_t qdw0 = 0u;
            SQE nq = {};
            nq.cdw0 = x1e_nvme::kAdminOpcSetFeatures;
            nq.cdw10 = x1e_nvme::kFidNumberOfQueues;
            nq.cdw11 = ((wantQueues - 1u) << 16) | (wantQueues - 1u);
            if (submit(admin_, nq, &qdw0) == 0) {
                const uint32_t nsqa = (qdw0 & 0xFFFFu) + 1u;
                const uint32_t ncqa = ((qdw0 >> 16) & 0xFFFFu) + 1u;
                controllerAvail = (nsqa < ncqa) ? nsqa : ncqa;
            }
        }
        const x1e_nvme::QueueTopology topo = x1e_nvme::planQueueTopology(wantAsync, controllerAvail);

        // Create async I/O queues (QID 1 .. topo.asyncQueues) if MQ+coherent enabled
        uint32_t createdAsync = 0u;
        if (topo.asyncQueues > 0u) {
            IoQueueCtx *qs = static_cast<IoQueueCtx *>(IOMallocData(x1e_nvme::kMaxAsyncQueues * sizeof(IoQueueCtx)));
            if (qs) {
                bzero(qs, x1e_nvme::kMaxAsyncQueues * sizeof(IoQueueCtx));
                for (uint32_t qi = 0u; qi < x1e_nvme::kMaxAsyncQueues; ++qi) {
                    qs[qi].reaperExited = 1u;
                }
                for (uint32_t qi = 0u; qi < topo.asyncQueues; ++qi) {
                    IoQueueCtx &q = qs[qi];
                    q.owner = this;
                    q.qIdx = qi;
                    q.lock = IOLockAlloc();
                    q.hw.entries = async_io_entries_;
                    q.hw.qid = static_cast<uint16_t>(qi + 1u);
                    q.hw.phase = 1u;
                    if (!q.lock ||
                        !q.hw.sq.alloc(async_io_entries_ * sizeof(SQE)) ||
                        !q.hw.cq.alloc(async_io_entries_ * sizeof(CQE)) ||
                        !q.prpPool.alloc(max_slots_per_q_ * kPageSize)) {
                        q.prpPool.release();
                        q.hw.release();
                        if (q.lock) { IOLockFree(q.lock); q.lock = nullptr; }
                        break;
                    }
                    SQE c = {};
                    c.cdw0 = x1e_nvme::kAdminOpcCreateCq;
                    c.prp1 = q.hw.cq.pa;
                    c.cdw10 = ((async_io_entries_ - 1u) << 16) | uint32_t(q.hw.qid);
                    c.cdw11 = irqReady ? ((0u << 16) | (1u << 1) | 1u) : 1u; // PC=1, optional IEN=1 IV=0
                    if (submit(admin_, c, nullptr) != 0) {
                        q.prpPool.release();
                        q.hw.release();
                        IOLockFree(q.lock);
                        q.lock = nullptr;
                        break;
                    }
                    c = {};
                    c.cdw0 = x1e_nvme::kAdminOpcCreateSq;
                    c.prp1 = q.hw.sq.pa;
                    c.cdw10 = ((async_io_entries_ - 1u) << 16) | uint32_t(q.hw.qid);
                    c.cdw11 = (uint32_t(q.hw.qid) << 16) | 1u;
                    if (submit(admin_, c, nullptr) != 0) {
                        // Immediately Delete I/O CQ (opcode 0x04) so syncQid never collides with an orphan CQ
                        SQE delCq = {};
                        delCq.cdw0 = x1e_nvme::kAdminOpcDeleteCq;
                        delCq.cdw10 = uint32_t(q.hw.qid);
                        (void)submit(admin_, delCq, nullptr);
                        q.prpPool.release();
                        q.hw.release();
                        IOLockFree(q.lock);
                        q.lock = nullptr;
                        break;
                    }
                    q.pool.init(max_slots_per_q_, x1e_nvme::kMaxReqsPerQueue);
                    createdAsync++;
                }
                __atomic_store_n(&queues_, qs, __ATOMIC_RELEASE);
            }
        }
        __atomic_store_n(&num_async_queues_, createdAsync, __ATOMIC_RELEASE);

        // Phase 2 of opt-in PCIe6a IRQ: attach GIC SPI strictly AFTER queues_ & num_async_queues_ are published
        if (irqReady) {
            if (createdAsync > 0u) {
                (void)attach_pcie6_irq();
            } else {
                dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
                dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
                dbi_.release();
                msi_page_.release();
            }
        }

        // Create dedicated synchronous/klog/panic I/O queue (never polled by async reapers)
        const uint16_t syncQid = static_cast<uint16_t>(createdAsync + 1u);
        io_.entries = kIOEntries;
        io_.qid = syncQid;
        io_.phase = 1u;
        SQE c = {};
        c.cdw0 = x1e_nvme::kAdminOpcCreateCq;
        c.prp1 = io_.cq.pa;
        c.cdw10 = ((kIOEntries - 1u) << 16) | uint32_t(syncQid);
        c.cdw11 = 1u; // PC=1, IEN=0 (always synchronously polled, panic-safe)
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        c = {};
        c.cdw0 = x1e_nvme::kAdminOpcCreateSq;
        c.prp1 = io_.sq.pa;
        c.cdw10 = ((kIOEntries - 1u) << 16) | uint32_t(syncQid);
        c.cdw11 = (uint32_t(syncQid) << 16) | 1u;
        if (submit(admin_, c, nullptr) != 0) {
            SQE delCq = {};
            delCq.cdw0 = x1e_nvme::kAdminOpcDeleteCq;
            delCq.cdw10 = uint32_t(syncQid);
            (void)submit(admin_, delCq, nullptr);
            goto out;
        }
        __atomic_store_n(&sync_queue_ready_, 1u, __ATOMIC_RELEASE);
    }

    discover_apfs_write_whitelist();
    IOLog("[x1e-nvme] X1ENVMeBlock ready (%s): \"%s\" fw \"%s\", %llu x %llu B (%llu MiB) "
          "mq=%u(%ux%u,slots=%u,sync_qid=%u) maxCmd=%lluKiB zc=%u hmb=%u trim=%u irq=%u\n",
          write_enabled_ ? "APFS-WHITELIST-RW" : "READ-ONLY",
          product_, revision_, blocks_, block_size_, (blocks_ * block_size_) >> 20,
          opt_mq_ ? 1u : 0u, __atomic_load_n(&num_async_queues_, __ATOMIC_ACQUIRE),
          async_io_entries_, max_slots_per_q_,
          unsigned(io_.qid),
          static_cast<unsigned long long>((static_cast<uint64_t>(max_cmd_blks_) * block_size_) >> 10),
          use_zero_copy_ ? 1u : 0u,
          unsigned(__atomic_load_n(&hmb_enabled_, __ATOMIC_ACQUIRE)),
          (opt_trim_ && write_enabled_ && (oncs_ & x1e_nvme::kOncsDsmBit)) ? 1u : 0u,
          unsigned(__atomic_load_n(&irq_attached_, __ATOMIC_ACQUIRE)));
    ok = true;

out:
    if (!ok && bar_.base) {
        // Stop controller DMA (CC.EN=0 -> wait CSTS.RDY==0) BEFORE free() releases any queue DMA
        if (__atomic_load_n(&irq_attached_, __ATOMIC_ACQUIRE) != 0u) {
            if (dbi_.base) {
                dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
                dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
            }
            __atomic_store_n(&irq_attached_, 0u, __ATOMIC_RELEASE);
        }
        (void)quiesce_controller_dma_locked();
    }
    ident.release();
    ssd.release();
    rp.release();
    return ok;
}

void
X1ENVMeBlock::discover_apfs_write_whitelist()
{
    // Apple APFS GPT partition type GUID: 7C3457EF-0000-11AA-AA11-00306543ECAC
    static const uint8_t kAppleApfsGuid[16] = {
        0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
        0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
    };
    // Apple iBootSystemContainer (iSC / xART) GUID: 69646961-6700-11AA-AA11-00306543ECAC
    static const uint8_t kAppleIscGuid[16] = {
        0x61, 0x69, 0x64, 0x69, 0x00, 0x67, 0xAA, 0x11,
        0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
    };
    // Hard safety bounds: the gap between the last non-Apple partition and the next one (config/machine.env)
    constexpr uint64_t kSafeGapFirst = X1E_NVME_SAFE_FIRST;
    constexpr uint64_t kSafeGapLast  = X1E_NVME_SAFE_LAST;
    static_assert(kSafeGapFirst < kSafeGapLast, "X1E_NVME_SAFE_FIRST must be below X1E_NVME_SAFE_LAST");
    static_assert(kLogRingFirstLba >= kSafeGapFirst && kLogRingFirstLba + 1024 - 1 <= kSafeGapLast,
                  "log ring must sit inside the safe gap");

    if (block_size_ != 512) {
        return;
    }
    if (rw_blocks_locked(false, 1, 1) != 0) {
        return;
    }
    const uint8_t *hdr = static_cast<const uint8_t *>(bounce_.va);
    if (memcmp(hdr, "EFI PART", 8) != 0) {
        return;
    }
    const uint64_t part_lba = OSReadLittleInt64(hdr, 72);
    const uint32_t num_entries = OSReadLittleInt32(hdr, 80);
    const uint32_t entry_sz = OSReadLittleInt32(hdr, 84);
    if (entry_sz != 128 || part_lba < 2 || num_entries == 0) {
        return;
    }

    const uint32_t scan_entries = num_entries < 32 ? num_entries : 32;
    const uint32_t scan_lbas = (scan_entries * 128 + 511) / 512;
    if (rw_blocks_locked(false, part_lba, scan_lbas) != 0) {
        return;
    }

    const uint8_t *pe = static_cast<const uint8_t *>(bounce_.va);
    write_range_count_ = 0;
    has_isc_range_ = false;
    isc_first_lba_ = 0;
    isc_last_lba_ = 0;
    for (uint32_t i = 0; i < scan_entries; i++) {
        const uint8_t *e = pe + i * 128;
        const bool is_apfs = (memcmp(e, kAppleApfsGuid, 16) == 0);
        const bool is_isc  = (memcmp(e, kAppleIscGuid, 16) == 0);
        if (!is_apfs && !is_isc) {
            continue;
        }
        const uint64_t first = OSReadLittleInt64(e, 32);
        const uint64_t last = OSReadLittleInt64(e, 40);
        if (first >= kSafeGapFirst && last <= kSafeGapLast && last > first && write_range_count_ < 2) {
            write_ranges_[write_range_count_].first_lba = first;
            write_ranges_[write_range_count_].last_lba = last;
            write_range_count_++;
            if (is_isc) {
                isc_first_lba_ = first;
                isc_last_lba_ = last;
                has_isc_range_ = true;
            }
            IOLog("[x1e-nvme] write whitelist[%u] (%s): LBA %llu..%llu (%llu MiB)\n",
                  write_range_count_ - 1, is_apfs ? "APFS" : "iSC",
                  first, last, ((last - first + 1) * block_size_) >> 20);
        }
    }

    write_enabled_ = (write_range_count_ > 0);
    if (!write_enabled_) {
        IOLog("[x1e-nvme] write whitelist DISABLED (no qualifying Apple partitions); staying READ-ONLY\n");
    }
}

int
X1ENVMeBlock::rw_blocks_locked(bool write, uint64_t lba, uint32_t nblks, bool panic_ctx, bool fua)
{
    const IOByteCount bytes = (IOByteCount)nblks * block_size_;
    const unsigned pages = (unsigned)((bytes + kPageSize - 1) / kPageSize);

    if (write) {
        // Defense-in-depth: enforce LBA whitelist directly before issuing NVMe Write
        if (!is_write_allowed(lba, nblks)) {
            return -2;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)bounce_.va, bytes);
        __builtin_arm_dsb(0xf);
    }

    uint64_t prp2 = 0ULL;
    if (pages == 2) {
        prp2 = bounce_.pa + kPageSize;
    } else if (pages > 2) {
        uint64_t *prp = static_cast<uint64_t *>(prp_list_.va);
        for (unsigned i = 1; i < pages; i++) {
            prp[i - 1] = bounce_.pa + (uint64_t)i * kPageSize;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)prp_list_.va, (pages - 1) * sizeof(uint64_t));
        __builtin_arm_dsb(0xf);
        prp2 = prp_list_.pa;
    }
    const SQE c = x1e_nvme::buildRwSqe(write, fua, 1u, 0u, lba, nblks, bounce_.pa, prp2);

    int st = submit(io_, c, nullptr, panic_ctx);
    if (st == 0) {
        if (!write) {
            IOFlushProcessorCache(kernel_task, (IOVirtualAddress)bounce_.va, bytes);
            __builtin_arm_dsb(0xf);
            __atomic_add_fetch(&read_ops_, 1ULL, __ATOMIC_RELAXED);
        } else {
            __atomic_add_fetch(&write_ops_, 1ULL, __ATOMIC_RELAXED);
        }
    }
    return st;
}

IOReturn
X1ENVMeBlock::setWriteCacheState(bool enable)
{
    if (!write_enabled_) {
        return kIOReturnNotWritable;
    }
    if (!vwc_present_) {
        return kIOReturnUnsupported;
    }
    if (!drain_gate_.tryEnter()) {
        return kIOReturnNotReady;
    }
    IOLockLock(io_lock_);
    SQE c = {};
    c.cdw0 = x1e_nvme::kAdminOpcSetFeatures;
    c.cdw10 = x1e_nvme::kFidVolatileWrCache;
    c.cdw11 = enable ? 1u : 0u;
    const int st = submit(admin_, c, nullptr);
    if (st == 0) {
        __atomic_store_n(&vwc_enabled_, enable ? 1u : 0u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(io_lock_);
    drain_gate_.leave();
    return (st == 0) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn
X1ENVMeBlock::doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions)
{
    if (!write_enabled_) {
        return kIOReturnSuccess;
    }
    if (!drain_gate_.tryEnter()) {
        return kIOReturnNotReady;
    }
    IOLockLock(io_lock_);
    SQE c = {};
    c.cdw0 = x1e_nvme::kIoOpcFlush; // NVMe Flush (applies to entire namespace 1)
    c.nsid = 1;
    const int st = submit(io_, c, nullptr);
    IOLockUnlock(io_lock_);
    drain_gate_.leave();
    return (st == 0) ? kIOReturnSuccess : kIOReturnIOError;
}

x1e_nvme::WritePolicy
X1ENVMeBlock::snapshot_write_policy() const
{
    x1e_nvme::WritePolicy pol{};
    pol.writeEnabled = write_enabled_;
    pol.writeRangeCount = write_range_count_;
    for (unsigned i = 0u; i < write_range_count_ && i < 2u; ++i) {
        pol.writeRanges[i].firstLba = write_ranges_[i].first_lba;
        pol.writeRanges[i].lastLba = write_ranges_[i].last_lba;
    }
    pol.hasIscRange = has_isc_range_;
    pol.iscFirstLba = isc_first_lba_;
    pol.iscLastLba = isc_last_lba_;
    pol.logRingFirstLba = kLogRingFirstLba;
    pol.totalBlocks = blocks_;
    return pol;
}

IOReturn
X1ENVMeBlock::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount,
                      IOStorageUnmapOptions options)
{
    if (!opt_trim_ || !(oncs_ & x1e_nvme::kOncsDsmBit)) {
        return kIOReturnUnsupported;
    }
    if (!write_enabled_) {
        __atomic_add_fetch(&trim_rejected_, 1ULL, __ATOMIC_RELAXED);
        return kIOReturnNotPermitted;
    }
    if ((options & kIOStorageUnmapOptionWhole) != 0u) {
        __atomic_add_fetch(&trim_rejected_, 1ULL, __ATOMIC_RELAXED);
        IOLog("[x1e-nvme] BLOCKED whole-disk doUnmap (kIOStorageUnmapOptionWhole)\n");
        return kIOReturnNotPermitted;
    }
    if (extentsCount == 0u) {
        return kIOReturnSuccess;
    }
    if (!extents) {
        __atomic_add_fetch(&trim_rejected_, 1ULL, __ATOMIC_RELAXED);
        return kIOReturnBadArgument;
    }

    // Pre-flight validation: EVERY extent must pass is_host_write_allowed()
    // (strictly inside APFS/iSC whitelist AND strictly below the reserved iSC tail) before
    // any NVMe Dataset Management command is issued.
    uint64_t totalUnmapBlks = 0ULL;
    bool anyNonZero = false;
    for (UInt32 i = 0u; i < extentsCount; ++i) {
        const UInt64 lba = extents[i].blockStart;
        const UInt64 cnt = extents[i].blockCount;
        if (cnt == 0ULL) {
            continue;
        }
        anyNonZero = true;
        if (lba >= blocks_ || cnt > blocks_ - lba) {
            __atomic_add_fetch(&trim_rejected_, 1ULL, __ATOMIC_RELAXED);
            return kIOReturnBadArgument;
        }
        if (!is_host_write_allowed(lba, cnt)) {
            __atomic_add_fetch(&trim_rejected_, 1ULL, __ATOMIC_RELAXED);
            IOLog("[x1e-nvme] BLOCKED out-of-whitelist TRIM: lba=%llu nblks=%llu\n",
                  static_cast<unsigned long long>(lba), static_cast<unsigned long long>(cnt));
            return kIOReturnNotPermitted;
        }
        totalUnmapBlks += cnt;
    }
    if (!anyNonZero) {
        return kIOReturnSuccess;
    }

    if (!drain_gate_.tryEnter()) {
        return kIOReturnNotReady;
    }
    const x1e_nvme::WritePolicy policy = snapshot_write_policy();
    static_assert(sizeof(IOBlockStorageDeviceExtent) == sizeof(x1e_nvme::UnmapExtent) &&
                  offsetof(IOBlockStorageDeviceExtent, blockStart) == offsetof(x1e_nvme::UnmapExtent, blockStart) &&
                  offsetof(IOBlockStorageDeviceExtent, blockCount) == offsetof(x1e_nvme::UnmapExtent, blockCount),
                  "IOBlockStorageDeviceExtent layout");
    const auto *coreExtents = reinterpret_cast<const x1e_nvme::UnmapExtent *>(extents);
    x1e_nvme::DsmCursor cursor{};

    IOReturn ret = kIOReturnSuccess;
    IOLockLock(io_lock_);
    for (;;) {
        const int nRanges = x1e_nvme::encodeNextDsmBatch(
            policy, coreExtents, extentsCount, cursor,
            static_cast<uint8_t *>(dsm_buf_.va), kPageSize, x1e_nvme::kDsmMaxRangesPerCmd);
        if (nRanges < 0) {
            __atomic_add_fetch(&trim_rejected_, 1ULL, __ATOMIC_RELAXED);
            ret = kIOReturnNotPermitted;
            break;
        }
        if (nRanges == 0) {
            break;
        }
        nvmeCleanCache(dsm_buf_.va, static_cast<size_t>(nRanges) * sizeof(x1e_nvme::DsmRange));
        const SQE cmd = x1e_nvme::buildDsmDeallocateSqe(1u, dsm_buf_.pa, static_cast<uint32_t>(nRanges));
        const int st = submit(io_, cmd, nullptr);
        if (st != 0) {
            ret = kIOReturnIOError;
            break;
        }
    }
    IOLockUnlock(io_lock_);
    drain_gate_.leave();

    if (ret == kIOReturnSuccess) {
        __atomic_add_fetch(&trim_ops_, 1ULL, __ATOMIC_RELAXED);
        __atomic_add_fetch(&trim_blks_, totalUnmapBlks, __ATOMIC_RELAXED);
    }
    return ret;
}

bool
X1ENVMeBlock::is_host_write_allowed(uint64_t lba, uint64_t nblks) const
{
    if (!is_write_allowed(lba, nblks)) {
        return false;
    }
    if (has_isc_range_) {
        // Isolate OS/APFS host writes & TRIM strictly below the reserved iSC tail slack
        // [kLogRingFirstLba .. isc_last_lba_] so kernel log ring sectors are never overwritten.
        const uint64_t end = lba + nblks - 1ULL;
        const bool overlapsIsc = !(end < isc_first_lba_ || lba > isc_last_lba_);
        if (overlapsIsc && end >= kLogRingFirstLba) {
            return false;
        }
    }
    return true;
}

bool
X1ENVMeBlock::validate_prp_segments(IOMemoryDescriptor *buffer, IOByteCount total_bytes,
                                    uint32_t max_cmd_bytes) const
{
    IOByteCount done = 0u;
    while (done < total_bytes) {
        const IOByteCount rem = total_bytes - done;
        const IOByteCount cmdBytes = (rem < max_cmd_bytes) ? rem : max_cmd_bytes;
        uint64_t off = done;
        uint64_t need = cmdBytes;
        uint32_t pages = 0u;
        while (need > 0ULL) {
            IOByteCount segLen = 0u;
            const addr64_t segPa = buffer->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
            // Enforce NVMe 1.4 §4.3 4-byte Dword alignment on PRP1 and overflow-free 48-bit end check
            if (segPa == 0ULL || segLen == 0u || (segPa & 3ULL) != 0ULL || segPa > x1e_nvme::kMaxDmaPhysAddr) {
                return false;
            }
            if (pages > 0u && (segPa & x1e_nvme::kPageMask) != 0ULL) {
                return false;
            }
            const uint64_t take = (segLen < need) ? static_cast<uint64_t>(segLen) : need;
            if ((take - 1ULL) > (x1e_nvme::kMaxDmaPhysAddr - segPa)) {
                return false;
            }
            if (take < need && (((segPa + take) & x1e_nvme::kPageMask) != 0ULL)) {
                return false;
            }
            const uint64_t firstOff = segPa & x1e_nvme::kPageMask;
            const uint64_t segPages = (firstOff + take + x1e_nvme::kPageSize - 1ULL) / x1e_nvme::kPageSize;
            if (segPages > x1e_nvme::kMaxPrpPages - pages) {
                return false;
            }
            pages += static_cast<uint32_t>(segPages);
            off += take;
            need -= take;
        }
        done += cmdBytes;
    }
    return true;
}

bool
X1ENVMeBlock::submit_async_zero_copy(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                                     bool write, bool fua, IOStorageCompletion *completion)
{
    const uint32_t maxCmdBlks = max_cmd_blks_;
    const uint64_t numCmds64 = (nblks + maxCmdBlks - 1ULL) / maxCmdBlks;
    if (numCmds64 == 0ULL || numCmds64 > x1e_nvme::kMaxReqCmds || numCmds64 > max_slots_per_q_) {
        return false;
    }
    const IOByteCount totalBytes = static_cast<IOByteCount>(nblks * block_size_);
    const uint32_t maxCmdBytes = maxCmdBlks * static_cast<uint32_t>(block_size_);

    // Sticky-Q0 overflow routing skipping any quarantined/dead async queues
    const int qi = select_live_async_queue();
    if (qi < 0) {
        return false;
    }
    IoQueueCtx *qs = __atomic_load_n(&queues_, __ATOMIC_ACQUIRE);
    IoQueueCtx &q = qs[qi];

    // Fast single-command path (covers all 4K random & <= MDTS/1 MiB transfers with 1 lock acquisition)
    if (numCmds64 == 1ULL) {
        IOLockLock(q.lock);
        while (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) == 0u &&
               __atomic_load_n(&q.dead, __ATOMIC_ACQUIRE) == 0u &&
               (q.pool.availableReqs() == 0u || q.pool.availableSlots() == 0u)) {
            q.slotWaiters++;
            uint64_t deadline = 0ULL;
            clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
            (void)IOLockSleepDeadline(q.lock, &q.slotWaitEvent, deadline, THREAD_UNINT);
            q.slotWaiters--;
        }
        if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&q.dead, __ATOMIC_ACQUIRE) != 0u) {
            IOLockUnlock(q.lock);
            return false;
        }
        const int reqIdx = q.pool.allocReq();
        const int slotId = q.pool.allocSlot();
        if (reqIdx < 0 || slotId < 0) {
            if (slotId >= 0) (void)q.pool.freeSlot(slotId);
            if (reqIdx >= 0) (void)q.pool.freeReq(reqIdx);
            IOLockUnlock(q.lock);
            return false;
        }

        uint64_t *slotPrpVa = reinterpret_cast<uint64_t *>(
            static_cast<uint8_t *>(q.prpPool.va) + static_cast<size_t>(slotId) * kPageSize);
        const uint64_t slotPrpPa = q.prpPool.pa + static_cast<uint64_t>(slotId) * kPageSize;
        const x1e_nvme::PrpBuildResult prp = x1e_nvme::buildPrpDirect(
            0ULL, totalBytes, slotPrpPa, slotPrpVa, x1e_nvme::kMaxPrpPages,
            [buffer](uint64_t off, x1e_nvme::PhysSeg &out) -> bool {
                IOByteCount segLen = 0u;
                const addr64_t pa = buffer->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
                out.pa = static_cast<uint64_t>(pa);
                out.len = static_cast<uint64_t>(segLen);
                return pa != 0ULL && segLen != 0u;
            });
        if (!prp.ok) {
            (void)q.pool.freeSlot(slotId);
            (void)q.pool.freeReq(reqIdx);
            if (q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
            IOLockUnlock(q.lock);
            return false;
        }
        if (prp.prpCount > 2u && !opt_coherent_) {
            nvmeCleanCache(slotPrpVa, (prp.prpCount - 1u) * sizeof(uint64_t));
        }

        buffer->retain();
        AsyncReq &r = q.reqs[reqIdx];
        r.buffer = buffer;
        r.completion = completion ? *completion : IOStorageCompletion{};
        r.totalBytes = totalBytes;
        r.remainingCmds = 1u;
        r.totalCmds = 1u;
        r.firstErr = kIOReturnSuccess;
        r.write = write;
        r.inUse = true;

        q.slots[slotId].reqIdx = static_cast<int16_t>(reqIdx);
        q.slots[slotId].inFlight = true;
        q.slots[slotId].quarantined = false;
        q.slots[slotId].submitNs = nvmeNowNs();

        SQE *sq = static_cast<SQE *>(q.hw.sq.va);
        sq[q.hw.tail] = x1e_nvme::buildRwSqe(
            write, fua, 1u, static_cast<uint16_t>(slotId), block, static_cast<uint32_t>(nblks),
            prp.prp1, prp.prp2);
        if (!opt_coherent_) {
            nvmeCleanCache(&sq[q.hw.tail], sizeof(SQE));
        }
        q.hw.tail = (q.hw.tail + 1u) % q.hw.entries;
        __atomic_add_fetch(&q.inFlight, 1u, __ATOMIC_RELEASE);
        bar_.w32_sq_db(doorbell(q.hw.qid, false), q.hw.tail);
        IOLockUnlock(q.lock);
        wake_reaper(q);
        return true;
    }

    // Multi-command path (2 .. 32 commands): pre-validate PRP layout before reserving slots
    // so we never leave half-submitted commands if any segment requires bounce fallback.
    if (!validate_prp_segments(buffer, totalBytes, maxCmdBytes)) {
        return false;
    }

    const uint32_t numCmds = static_cast<uint32_t>(numCmds64);
    int slotIds[x1e_nvme::kMaxReqCmds];
    for (uint32_t k = 0u; k < numCmds; ++k) {
        slotIds[k] = -1;
    }

    IOLockLock(q.lock);
    while (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&q.dead, __ATOMIC_ACQUIRE) == 0u &&
           (q.pool.availableReqs() == 0u || q.pool.availableSlots() < numCmds)) {
        q.slotWaiters++;
        uint64_t deadline = 0ULL;
        clock_interval_to_deadline(10u, kMillisecondScale, &deadline);
        (void)IOLockSleepDeadline(q.lock, &q.slotWaitEvent, deadline, THREAD_UNINT);
        q.slotWaiters--;
    }
    if (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&q.dead, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(q.lock);
        return false;
    }
    const int reqIdx = q.pool.allocReq();
    bool allocOk = (reqIdx >= 0);
    for (uint32_t k = 0u; allocOk && k < numCmds; ++k) {
        slotIds[k] = q.pool.allocSlot();
        if (slotIds[k] < 0) {
            allocOk = false;
        }
    }
    if (!allocOk) {
        for (uint32_t k = 0u; k < numCmds; ++k) {
            if (slotIds[k] >= 0) (void)q.pool.freeSlot(slotIds[k]);
        }
        if (reqIdx >= 0) (void)q.pool.freeReq(reqIdx);
        IOLockUnlock(q.lock);
        return false;
    }

    buffer->retain();
    AsyncReq &r = q.reqs[reqIdx];
    r.buffer = buffer;
    r.completion = completion ? *completion : IOStorageCompletion{};
    r.totalBytes = totalBytes;
    r.remainingCmds = numCmds;
    r.totalCmds = numCmds;
    r.firstErr = kIOReturnSuccess;
    r.write = write;
    r.inUse = true;
    IOLockUnlock(q.lock);

    // Build and submit in tiny batches of 4 SQEs (256 B on stack) with early-submit on cmd 0.
    // Every flushBatch() re-checks stopping_ || q.dead under q.lock, cleanly freeing unsubmitted
    // slots and completing once after unlocking if remainingCmds hits 0.
    SQE batchSqes[4];
    int batchSlots[4];
    uint32_t batchLen = 0u;
    uint32_t submittedCount = 0u;
    IOByteCount done = 0u;
    UInt64 curLba = block;
    UInt64 rem = nblks;

    auto cancelTailAndFinish = [&](IOReturn err, bool allowBounceFallback) -> bool {
        IOLockLock(q.lock);
        const uint32_t unsubmitted = numCmds - submittedCount;
        for (uint32_t u = submittedCount; u < numCmds; ++u) {
            (void)q.pool.freeSlot(slotIds[u]);
        }
        AsyncReq &rr = q.reqs[reqIdx];
        if (submittedCount == 0u && allowBounceFallback) {
            rr.buffer = nullptr;
            rr.inUse = false;
            (void)q.pool.freeReq(reqIdx);
            if (q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
            IOLockUnlock(q.lock);
            buffer->release();
            return false;
        }
        if (rr.firstErr == kIOReturnSuccess) {
            rr.firstErr = err;
        }
        if (rr.remainingCmds >= unsubmitted) {
            rr.remainingCmds -= unsubmitted;
        } else {
            rr.remainingCmds = 0u;
        }
        DoneItem doneItem{};
        bool completeNow = false;
        if (rr.remainingCmds == 0u) {
            doneItem = DoneItem{ rr.buffer, rr.completion, rr.firstErr, 0u, 0u, rr.write };
            rr.buffer = nullptr;
            rr.inUse = false;
            (void)q.pool.freeReq(reqIdx);
            completeNow = true;
        }
        if (q.slotWaiters > 0u) IOLockWakeup(q.lock, &q.slotWaitEvent, false);
        IOLockUnlock(q.lock);
        if (completeNow) {
            complete_done_batch(&doneItem, 1u);
        }
        return true;
    };

    auto flushBatch = [&]() -> int {
        if (batchLen == 0u) return 0;
        const uint64_t nowNs = nvmeNowNs();
        IOLockLock(q.lock);
        const bool isStopping = (__atomic_load_n(&stopping_, __ATOMIC_ACQUIRE) != 0u);
        const bool isDead = (__atomic_load_n(&q.dead, __ATOMIC_ACQUIRE) != 0u);
        if (isStopping || isDead) {
            IOLockUnlock(q.lock);
            batchLen = 0u;
            const IOReturn err = isStopping ? kIOReturnAborted : kIOReturnIOError;
            const bool handled = cancelTailAndFinish(err, isDead && !isStopping);
            return handled ? 1 : -1;
        }
        SQE *sq = static_cast<SQE *>(q.hw.sq.va);
        for (uint32_t b = 0u; b < batchLen; ++b) {
            const int s = batchSlots[b];
            q.slots[s].reqIdx = static_cast<int16_t>(reqIdx);
            q.slots[s].inFlight = true;
            q.slots[s].quarantined = false;
            q.slots[s].submitNs = nowNs;
            sq[q.hw.tail] = batchSqes[b];
            if (!opt_coherent_) {
                nvmeCleanCache(&sq[q.hw.tail], sizeof(SQE));
            }
            q.hw.tail = (q.hw.tail + 1u) % q.hw.entries;
        }
        __atomic_add_fetch(&q.inFlight, batchLen, __ATOMIC_RELEASE);
        bar_.w32_sq_db(doorbell(q.hw.qid, false), q.hw.tail);
        submittedCount += batchLen;
        IOLockUnlock(q.lock);
        wake_reaper(q);
        batchLen = 0u;
        return 0;
    };

    for (uint32_t k = 0u; k < numCmds; ++k) {
        const uint32_t cmdBlks = (rem < maxCmdBlks) ? static_cast<uint32_t>(rem) : maxCmdBlks;
        const uint32_t cmdBytes = cmdBlks * static_cast<uint32_t>(block_size_);
        uint64_t *slotPrpVa = reinterpret_cast<uint64_t *>(
            static_cast<uint8_t *>(q.prpPool.va) + static_cast<size_t>(slotIds[k]) * kPageSize);
        const uint64_t slotPrpPa = q.prpPool.pa + static_cast<uint64_t>(slotIds[k]) * kPageSize;

        const x1e_nvme::PrpBuildResult prp = x1e_nvme::buildPrpDirect(
            done, cmdBytes, slotPrpPa, slotPrpVa, x1e_nvme::kMaxPrpPages,
            [buffer](uint64_t off, x1e_nvme::PhysSeg &out) -> bool {
                IOByteCount segLen = 0u;
                const addr64_t pa = buffer->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
                out.pa = static_cast<uint64_t>(pa);
                out.len = static_cast<uint64_t>(segLen);
                return pa != 0ULL && segLen != 0u;
            });
        if (!prp.ok) {
            const int fRes = flushBatch();
            if (fRes != 0) {
                return (fRes > 0);
            }
            return cancelTailAndFinish(kIOReturnIOError, false);
        }
        if (prp.prpCount > 2u && !opt_coherent_) {
            nvmeCleanCache(slotPrpVa, (prp.prpCount - 1u) * sizeof(uint64_t));
        }

        batchSlots[batchLen] = slotIds[k];
        batchSqes[batchLen] = x1e_nvme::buildRwSqe(
            write, fua, 1u, static_cast<uint16_t>(slotIds[k]), curLba, cmdBlks, prp.prp1, prp.prp2);
        batchLen++;
        curLba += cmdBlks;
        rem -= cmdBlks;
        done += cmdBytes;

        if (k == 0u || batchLen == 4u) {
            const int fRes = flushBatch();
            if (fRes != 0) {
                return (fRes > 0);
            }
        }
    }
    const int finalRes = flushBatch();
    return (finalRes >= 0);
}

IOReturn
X1ENVMeBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                               IOStorageAttributes *attributes, IOStorageCompletion *completion)
{
    if (!buffer || nblks == 0 || block >= blocks_ || nblks > blocks_ - block) {
        IOStorage::complete(completion, kIOReturnBadArgument, 0);
        return kIOReturnSuccess;
    }

    const bool write = (buffer->getDirection() == kIODirectionOut);
    if (write) {
        if (!is_host_write_allowed(block, nblks)) {
            if (!write_warned_) {
                write_warned_ = true;
                IOLog("[x1e-nvme] BLOCKED out-of-whitelist write: lba=%llu nblks=%llu\n", block, nblks);
            }
            IOStorage::complete(completion, kIOReturnNotWritable, 0);
            return kIOReturnSuccess;
        }
    }

    const bool fua = (attributes != nullptr) &&
                     ((attributes->options & kIOStorageOptionForceUnitAccess) != 0);
    if (fua) {
        __atomic_add_fetch(&fua_ops_, 1ULL, __ATOMIC_RELAXED);
    }

    if (!drain_gate_.tryEnter()) {
        IOStorage::complete(completion, kIOReturnNotReady, 0);
        return kIOReturnSuccess;
    }

    IOReturn status = buffer->prepare();
    if (status != kIOReturnSuccess) {
        drain_gate_.leave();
        IOStorage::complete(completion, status, 0);
        return kIOReturnSuccess;
    }

    // Fast path: Zero-copy Scatter-Gather PRP across up to 4 independent async I/O queues (QD=64)
    if (use_zero_copy_ && __atomic_load_n(&num_async_queues_, __ATOMIC_ACQUIRE) > 0u &&
        __atomic_load_n(&queues_, __ATOMIC_ACQUIRE) != nullptr && max_slots_per_q_ >= 4u) {
        if (submit_async_zero_copy(buffer, block, nblks, write, fua, completion)) {
            maybe_arm_klog_timer();
            drain_gate_.leave();
            return kIOReturnSuccess;
        }
    }

    // Safe bounce fallback path (unaligned buffers, >32 commands, quarantined queues, or x1e-nvme-mq=0)
    const UInt64 max_chunk_blks = bounce_max_blks();
    const IOByteCount total = (IOByteCount)(nblks * block_size_);
    IOByteCount done = 0;

    IOLockLock(io_lock_);
    const uint32_t csts = bar_.r32(kCSTS);
    if (csts == 0xffffffffu || (csts & kCSTS_CFS) || !(csts & kCSTS_RDY)) {
        IOLog("[x1e-nvme] controller not ready on I/O (CSTS=0x%08x)\n", csts);
        status = kIOReturnIOError;
    } else {
        UInt64 cur_lba = block;
        UInt64 rem = nblks;
        while (rem > 0) {
            const uint32_t chunk = (uint32_t)(rem < max_chunk_blks ? rem : max_chunk_blks);
            const IOByteCount bytes = (IOByteCount)(chunk * block_size_);
            if (write && buffer->readBytes(done, bounce_.va, bytes) != bytes) {
                status = kIOReturnIOError;
                break;
            }
            const int st = rw_blocks_locked(write, cur_lba, chunk, false, fua);
            if (st != 0) {
                IOLog("[x1e-nvme] %s failed lba=%llu nblks=%u st=%d CSTS=0x%08x\n",
                      write ? "WRITE" : "READ", cur_lba, chunk, st, bar_.r32(kCSTS));
                status = (st == -2) ? kIOReturnNotWritable : kIOReturnIOError;
                break;
            }
            if (!write && buffer->writeBytes(done, bounce_.va, bytes) != bytes) {
                status = kIOReturnIOError;
                break;
            }
            __atomic_add_fetch(&bounce_ops_, 1ULL, __ATOMIC_RELAXED);
            cur_lba += chunk;
            rem -= chunk;
            done += bytes;
        }
    }
    IOLockUnlock(io_lock_);
    buffer->complete();
    maybe_arm_klog_timer();
    drain_gate_.leave();

    IOStorage::complete(completion, status, (status == kIOReturnSuccess) ? total : done);
    return kIOReturnSuccess;
}

void
X1ENVMeBlock::set_max_xfer_properties(bool write, uint32_t mib)
{
    if (block_size_ == 0u) {
        return;
    }
    uint64_t xfer = static_cast<uint64_t>(x1e_nvme::kMaxReqCmds) *
                    static_cast<uint64_t>(max_cmd_blks_) * block_size_;
    if (xfer > x1e_nvme::kMaxXferBytes) {
        xfer = x1e_nvme::kMaxXferBytes;
    }
    if (xfer > (static_cast<uint64_t>(mib) << 20)) {
        xfer = static_cast<uint64_t>(mib) << 20;
    }
    if (xfer < (1ULL << 20)) {
        xfer = 1ULL << 20;
    }
    setProperty(write ? kIOMaximumBlockCountWriteKey : kIOMaximumBlockCountReadKey, xfer / block_size_, 64);
    setProperty(write ? kIOMaximumByteCountWriteKey : kIOMaximumByteCountReadKey, xfer, 64);
    setProperty(write ? kIOMaximumSegmentCountWriteKey : kIOMaximumSegmentCountReadKey, xfer / kPageSize, 64);
    setProperty(write ? kIOMaximumSegmentByteCountWriteKey : kIOMaximumSegmentByteCountReadKey, xfer, 64);
}

void
X1ENVMeBlock::publishAfterBSD(void *arg, wait_result_t)
{
    auto *self = static_cast<X1ENVMeBlock *>(arg);
    OSDictionary *match = IOService::resourceMatching("IOBSD");
    IOService *bsd = match ? IOService::waitForMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(bsd);
    self->registerService();
    IOLog("[x1e-nvme] X1ENVMeBlock published to IOStorageFamily after IOBSD\n");
    self->release();

    uint32_t grow = 0;
    if (PE_parse_boot_argn("x1e-apfs-grow", &grow, sizeof(grow)) && grow != 0) {
        IOSleep(25000);
        IOService *target = nullptr;
        for (int attempt = 0; attempt < 20 && !target; attempt++) {
            OSDictionary *m = IOService::serviceMatching("AppleAPFSContainer");
            OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
            OSSafeReleaseNULL(m);
            if (it) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *svc = OSDynamicCast(IOService, o);
                    OSString *uuid = svc ? OSDynamicCast(OSString, svc->getProperty("UUID")) : nullptr;
                    if (uuid && uuid->isEqualTo(X1E_APFS_CONTAINER_UUID)) {
                        svc->retain();
                        target = svc;
                        break;
                    }
                }
                it->release();
            }
            if (!target) {
                IOSleep(1000);
            }
        }
        if (!target) {
            IOLog("[x1e-nvme] apfs-grow: main AppleAPFSContainer not found\n");
        } else {
            OSNumber *cur_num = OSDynamicCast(OSNumber, target->getProperty("Size"));
            uint64_t cur_sz = cur_num ? cur_num->unsigned64BitValue() : 0;
            if (cur_sz >= 800000000000ULL) {
                IOLog("[x1e-nvme] apfs-grow: container already %llu B, skipping\n", cur_sz);
            } else {
                IOUserClient *uc = nullptr;
                IOReturn kr = target->newUserClient(kernel_task, (void *)kernel_task, 0, nullptr, &uc);
                if (kr != kIOReturnSuccess || !uc) {
                    IOLog("[x1e-nvme] apfs-grow: newUserClient failed kr=0x%x\n", kr);
                } else {
                    uint64_t in_size = 0;
                    uint8_t out_buf[16] = {};
                    IOExternalMethodArguments args = {};
                    args.version = kIOExternalMethodArgumentsCurrentVersion;
                    args.selector = 2;
                    args.structureInput = &in_size;
                    args.structureInputSize = sizeof(in_size);
                    args.structureOutput = out_buf;
                    args.structureOutputSize = sizeof(out_buf);

                    IOReturn mkr;
                    if (auto *uc22 = OSDynamicCast(IOUserClient2022, uc)) {
                        mkr = uc22->externalMethod(2, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&args));
                    } else {
                        mkr = uc->externalMethod(2, &args);
                    }
                    int32_t apfs_err = *reinterpret_cast<int32_t *>(out_buf);
                    uint64_t new_sz = OSReadLittleInt64(out_buf, 8);
                    IOLog("[x1e-nvme] apfs-grow: resize(0) mkr=0x%x apfs_err=%d (0x%x) old=%llu new=%llu\n",
                        mkr, apfs_err, (uint32_t)apfs_err, cur_sz, new_sz);
                    uc->clientClose();
                    uc->release();
                }
            }
            target->release();
        }
        x1e_klog_flush_now();
    }

    thread_terminate(current_thread());
}

bool
X1ENVMeBlock::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider)) {
        return false;
    }

    // Parse escape-hatch boot-args before adopting controller
    uint32_t argVal = 0u;
    if (PE_parse_boot_argn("x1e-nvme-mq", &argVal, sizeof(argVal))) {
        opt_mq_ = (argVal != 0u);
    }
    if (PE_parse_boot_argn("x1e-nvme-hmb", &argVal, sizeof(argVal))) {
        opt_hmb_ = (argVal != 0u);
    }
    if (PE_parse_boot_argn("x1e-nvme-trim", &argVal, sizeof(argVal))) {
        opt_trim_ = (argVal != 0u);
    }
    if (PE_parse_boot_argn("x1e-nvme-coherent", &argVal, sizeof(argVal))) {
        opt_coherent_ = (argVal != 0u);
    }
    use_zero_copy_ = opt_mq_ && opt_coherent_;

    // PCIe6a GICv3 SPI is strictly opt-in (default off: adaptive micro-poll + 0 Hz idle sleep):
    //   x1e-nvme-irq=<spi> (2..987) or x1e-nvme-irq=1 x1e-nvme-irq-spi=<spi>: enable DWC iMSI
    uint32_t irqArg = 0u;
    if (PE_parse_boot_argn("x1e-nvme-irq", &irqArg, sizeof(irqArg))) {
        if (irqArg >= 2u && irqArg <= 987u) {
            opt_irq_spi_ = irqArg;
        } else if (irqArg == 1u) {
            uint32_t spiArg = 0u;
            if (PE_parse_boot_argn("x1e-nvme-irq-spi", &spiArg, sizeof(spiArg)) &&
                spiArg >= 2u && spiArg <= 987u) {
                opt_irq_spi_ = spiArg;
            } else {
                IOLog("[x1e-nvme] x1e-nvme-irq=1 ignored: pass x1e-nvme-irq-spi=<spi> to enable DWC iMSI\n");
            }
        }
    }

    io_lock_ = IOLockAlloc();
    if (!io_lock_ || !adopt_controller()) {
        return false;
    }

    // Start async completion reaper threads (one per active async queue)
    IoQueueCtx *qs = __atomic_load_n(&queues_, __ATOMIC_ACQUIRE);
    const uint32_t nq = __atomic_load_n(&num_async_queues_, __ATOMIC_ACQUIRE);
    if (qs && nq > 0u) {
        uint32_t started = 0u;
        for (uint32_t qi = 0u; qi < nq; ++qi) {
            IoQueueCtx &q = qs[qi];
            __atomic_store_n(&q.reaperRun, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&q.reaperExited, 0u, __ATOMIC_RELEASE);
            thread_t th = THREAD_NULL;
            if (kernel_thread_start(&X1ENVMeBlock::cqReaperEntry, &q, &th) != KERN_SUCCESS || th == THREAD_NULL) {
                __atomic_store_n(&q.reaperRun, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&q.reaperExited, 1u, __ATOMIC_RELEASE);
                break;
            }
            thread_deallocate(th);
            started++;
        }
        if (started < nq) {
            // Gracefully stop partially started reapers and fall back to single-queue sync mode
            for (uint32_t j = 0u; j < started; ++j) {
                __atomic_store_n(&qs[j].reaperRun, 0u, __ATOMIC_RELEASE);
                wake_reaper(qs[j]);
                for (unsigned t = 0u; t < 200u && __atomic_load_n(&qs[j].reaperExited, __ATOMIC_ACQUIRE) == 0u; ++t) {
                    IOSleep(5u);
                }
            }
            __atomic_store_n(&num_async_queues_, 0u, __ATOMIC_RELEASE);
            use_zero_copy_ = false;
            IOLog("[x1e-nvme] async reaper thread start failed -> falling back to single-queue sync mode\n");
        }
    }

    setup_klog_ring();
    if (!s_instance_) {
        s_instance_ = this;
    }
    if (!gNvmeSysctlRegistered) {
        sysctl_register_oid(&sysctl__debug_x1e_nvme_stats);
        gNvmeSysctlRegistered = true;
    }

    // Native Apple IOBlockStorageDevice properties (Virtual Interface / Internal / Solid State / Unmap / MaxXfer).
    // MUST stay kIOPropertyPhysicalInterconnectTypeVirtual ("Virtual Interface"):
    // com.apple.filesystems.apfs::_nx_is_virtual() checks strstr(Physical Interconnect, "Virtual Interface");
    // advertising "PCI" makes _nx_is_virtual() return 0, forcing iBoot ARV _apfs_find_named_root_snapshot_xid()
    // and panicking at apfs_vfsops.c:2921 ("The global payload bytes pointer is NULL") under DarwinBoot.
    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSDictionary *device = OSDictionary::withCapacity(4);
    if (protocol && device) {
        OSString *bus = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
        OSString *loc = OSString::withCString(kIOPropertyInternalKey);
        OSString *prod = OSString::withCString(product_);
        OSString *vend = OSString::withCString(vendor_);
        OSString *rev = OSString::withCString(revision_);
        OSString *med = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
        if (bus) protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, bus);
        if (loc) protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, loc);
        if (prod) device->setObject(kIOPropertyProductNameKey, prod);
        if (vend) device->setObject(kIOPropertyVendorNameKey, vend);
        if (rev) device->setObject(kIOPropertyProductRevisionLevelKey, rev);
        if (med) device->setObject(kIOPropertyMediumTypeKey, med);
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        setProperty(kIOPropertyDeviceCharacteristicsKey, device);
        OSSafeReleaseNULL(bus);
        OSSafeReleaseNULL(loc);
        OSSafeReleaseNULL(prod);
        OSSafeReleaseNULL(vend);
        OSSafeReleaseNULL(rev);
        OSSafeReleaseNULL(med);
    }
    OSSafeReleaseNULL(protocol);
    OSSafeReleaseNULL(device);

    if (opt_trim_ && write_enabled_ && (oncs_ & x1e_nvme::kOncsDsmBit)) {
        if (OSDictionary *features = OSDictionary::withCapacity(1)) {
            features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
            setProperty(kIOStorageFeaturesKey, features);
            features->release();
        }
    }

    if (use_zero_copy_ && __atomic_load_n(&num_async_queues_, __ATOMIC_ACQUIRE) > 0u) {
        set_max_xfer_properties(false, x1e_nvme::kDefaultReadXferMiB);
        set_max_xfer_properties(true, x1e_nvme::kDefaultWriteXferMiB);
        setProperty(kIOMaximumSegmentAddressableBitCountKey, 48ULL, 32);
        // Advertise NVMe 1.4 §4.3 4-byte Dword minimum segment alignment to IOStorageFamily
        setProperty(kIOMinimumSegmentAlignmentByteCountKey, 4ULL, 64);
    }

    thread_t thread;
    retain();
    if (kernel_thread_start(&X1ENVMeBlock::publishAfterBSD, this, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        release();
        registerService();
    }
    return true;
}

void
X1ENVMeBlock::stop(IOService *provider)
{
    __atomic_store_n(&stopping_, 1u, __ATOMIC_RELEASE);
    drain_gate_.beginDrain();
    if (log_timer_) {
        log_timer_->cancelTimeout();
        __atomic_store_n(&klog_timer_armed_, 0u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&irq_attached_, __ATOMIC_ACQUIRE) != 0u) {
        if (dbi_.base) {
            dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
            dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
        }
        __atomic_store_n(&irq_attached_, 0u, __ATOMIC_RELEASE);
    }
    // Quiesce controller DMA (CC.EN=0 -> CSTS.RDY==0) BEFORE stopping reapers and releasing descriptors
    if (io_lock_) {
        IOLockLock(io_lock_);
        (void)quiesce_controller_dma_locked();
        IOLockUnlock(io_lock_);
    }
    IoQueueCtx *qs = __atomic_load_n(&queues_, __ATOMIC_ACQUIRE);
    const uint32_t nq = __atomic_load_n(&num_async_queues_, __ATOMIC_ACQUIRE);
    if (qs) {
        for (uint32_t qi = 0u; qi < nq; ++qi) {
            __atomic_store_n(&qs[qi].reaperRun, 0u, __ATOMIC_RELEASE);
            wake_reaper(qs[qi]);
            if (qs[qi].lock) {
                IOLockLock(qs[qi].lock);
                IOLockWakeup(qs[qi].lock, &qs[qi].slotWaitEvent, false);
                IOLockUnlock(qs[qi].lock);
            }
        }
        for (uint32_t qi = 0u; qi < nq; ++qi) {
            for (unsigned i = 0u; i < 400u && __atomic_load_n(&qs[qi].reaperExited, __ATOMIC_ACQUIRE) == 0u; ++i) {
                IOSleep(5u);
            }
        }
    }
    drain_gate_.markStopped();
    IOBlockStorageDevice::stop(provider);
}

void
X1ENVMeBlock::free()
{
    if (s_instance_ == this) {
        x1e_klog_flush_fn = nullptr;
        s_instance_ = nullptr;
    }
    if (hmb_owner_ && gNvmeHmbPool) {
        if (__atomic_load_n(&hmb_enabled_, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_store_n(&gNvmeHmbPool->owner, 0u, __ATOMIC_RELEASE);
        }
        // Never release global HMB physical chunks while controller might still DMA
        hmb_owner_ = false;
    }
    __atomic_store_n(&num_async_queues_, 0u, __ATOMIC_RELEASE);
    if (IoQueueCtx *qs = __atomic_exchange_n(&queues_, nullptr, __ATOMIC_ACQ_REL)) {
        for (uint32_t qi = 0u; qi < x1e_nvme::kMaxAsyncQueues; ++qi) {
            qs[qi].prpPool.release();
            qs[qi].hw.release();
            if (qs[qi].lock) {
                IOLockFree(qs[qi].lock);
                qs[qi].lock = nullptr;
            }
        }
        IOFreeData(qs, x1e_nvme::kMaxAsyncQueues * sizeof(IoQueueCtx));
    }
    if (log_timer_) {
        if (log_wl_) {
            log_wl_->removeEventSource(log_timer_);
        }
        log_timer_->release();
        log_timer_ = nullptr;
    }
    if (log_wl_) {
        log_wl_->release();
        log_wl_ = nullptr;
    }
    if (__atomic_load_n(&irq_attached_, __ATOMIC_ACQUIRE) != 0u) {
        if (dbi_.base) {
            dbi_.w32(x1e_nvme::kDwcMsiMask0, 0xFFFFFFFFu);
            dbi_.w32(x1e_nvme::kDwcMsiEn0, 0u);
        }
        __atomic_store_n(&irq_attached_, 0u, __ATOMIC_RELEASE);
    }
    dsm_buf_.release();
    bounce_.release();
    prp_list_.release();
    io_.release();
    admin_.release();
    msi_page_.release();
    dbi_.release();
    bar_.release();
    if (io_lock_) {
        IOLockFree(io_lock_);
        io_lock_ = nullptr;
    }
    IOBlockStorageDevice::free();
}

extern "C" {
kern_return_t x1e_nvme_block_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_nvme_block_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
