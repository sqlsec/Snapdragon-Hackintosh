// Clean-room NVMe IOBlockStorageDevice for the Yoga Slim 7x (X1E80100), stage 2.2b.
// Written from the NVMe Base Specification and Apple IOStorageFamily headers; no Linux/Windows driver code.
//
// Safety: Hardware-enforced LBA write whitelist. On startup, the driver reads the GPT and searches for
// Apple APFS (7C3457EF-0000-11AA-AA11-00306543ECAC) and iSC (69646961-6700-11AA-AA11-00306543ECAC) partitions
// strictly inside the safe gap [X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST] (the free space you carved out for macOS,
// set per machine in config/machine.env and passed in by tools/stage1-kc/build-kc-x1e.sh).
// Only writes whose [lba, lba+nblks-1] fall 100% inside those Apple partitions are permitted; every other write
// (MBR/GPT/Windows/ESP/WINRE/etc.) is rejected with kIOReturnNotWritable. If the check fails, the disk stays RO.
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

#include "X1EPrevKlog.h"
#include "../native-aes/X1EEanStore.h"
#include "../native-display/X1EPlatformShared.h"

extern "C" {
extern char x1e_klog_early[16384];
extern char * volatile x1e_klog_buf;
extern volatile uint32_t x1e_klog_cap;
extern volatile uint32_t x1e_klog_pos;
extern void (* volatile x1e_klog_flush_fn)(void);
extern "C" void x1e_klog_flush_now(void);
}

namespace {
constexpr uint64_t kEcamRootPort = 0x70000000ULL;   // PCIe segment 6, bus 0
constexpr uint64_t kEcamSSD = 0x70100000ULL;        // PCIe segment 6, bus 1, dev 0, fn 0
constexpr unsigned kAdminEntries = 16;
constexpr unsigned kIOEntries = 32;
constexpr uint16_t kIOQueueID = 1;
constexpr IOByteCount kPageSize = 4096;
constexpr IOByteCount kBounceBytes = 128 * 1024;    // 32 contiguous 4 KiB pages per NVMe read

// NVMe controller registers (NVMe Base Spec)
constexpr uint32_t kCAP = 0x00, kCC = 0x14, kCSTS = 0x1c;
constexpr uint32_t kAQA = 0x24, kASQ = 0x28, kACQ = 0x30;
constexpr uint32_t kCSTS_RDY = 1u, kCSTS_CFS = 2u;

struct SQE {
    uint32_t cdw0;
    uint32_t nsid;
    uint32_t cdw2, cdw3;
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
static_assert(sizeof(SQE) == 64, "SQE");

struct CQE {
    uint32_t dw0, dw1;
    uint16_t sqhd, sqid;
    uint16_t cid, status;
};
static_assert(sizeof(CQE) == 16, "CQE");

struct DMA {
    IOBufferMemoryDescriptor *md = nullptr;
    void *va = nullptr;
    uint64_t pa = 0;
    IOByteCount size = 0;

    bool alloc(IOByteCount bytes) {
        md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            bytes, 0x0000FFFFFFFFF000ULL);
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
    void w16(uint32_t off, uint16_t v) const { *reinterpret_cast<volatile uint16_t *>(base + off) = v; __builtin_arm_dsb(0xf); }
    uint64_t r64(uint32_t off) const { return (uint64_t)r32(off) | ((uint64_t)r32(off + 4) << 32); }
    void w64(uint32_t off, uint64_t v) const { w32(off, (uint32_t)v); w32(off + 4, (uint32_t)(v >> 32)); }

    void release() {
        if (map) { map->release(); map = nullptr; }
        if (md) { md->release(); md = nullptr; }
        base = nullptr;
    }
};

struct Queue {
    DMA sq, cq;
    unsigned entries = 0, tail = 0, head = 0;
    uint16_t phase = 1, qid = 0, next_cid = 1;

    void release() {
        sq.release();
        cq.release();
    }
};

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
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return write_enabled_ ? kIOReturnSuccess : kIOReturnNotWritable; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

private:
    Mapping bar_;
    uint32_t dstrd_ = 0;
    uint32_t timeout_ms_ = 5000;
    Queue admin_, io_;
    DMA bounce_, prp_list_;
    IOLock *io_lock_ = nullptr;
    UInt64 blocks_ = 0;
    UInt64 block_size_ = 512;
    uint64_t read_ops_ = 0;
    uint64_t write_ops_ = 0;
    struct WriteRange {
        uint64_t first_lba = 0;
        uint64_t last_lba = 0;
    };
    WriteRange write_ranges_[2] = {};
    unsigned write_range_count_ = 0;
    uint64_t isc_first_lba_ = 0;
    uint64_t isc_last_lba_ = 0;
    bool has_isc_range_ = false;
    bool ean_store_ready_ = false;
    bool nvram_store_ready_ = false;
    bool write_enabled_ = false;
    bool write_warned_ = false;
    char vendor_[16] = "WD";
    char product_[48] = "WD PC SN740";
    char revision_[16] = "1.0";
    char info_[4] = "";

    static void publishAfterBSD(void *arg, wait_result_t);
    static void logTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void panicFlushLog(void);
    static IOReturn sleepWakeHandler(void *target, void *refCon, UInt32 messageType,
                                     IOService *provider, void *messageArgument, vm_size_t argSize);
    static int eanReadSlotBridge(uint32_t slotIndex, void *buf, uint32_t bytes);
    static int eanWriteSlotBridge(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush);
    static int nvramReadSlotBridge(uint32_t slotIndex, void *buf, uint32_t bytes);
    static int nvramWriteSlotBridge(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush);
    void setup_klog_ring();
    void setup_ean_store();
    int eanReadSlot(uint32_t slotIndex, void *buf, uint32_t bytes);
    int eanWriteSlot(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush);
    int nvramReadSlot(uint32_t slotIndex, void *buf, uint32_t bytes);
    int nvramWriteSlot(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush);
    void flush_klog(bool panic_ctx);
    IOWorkLoop *log_wl_ = nullptr;
    IOTimerEventSource *log_timer_ = nullptr;
    IONotifier *sleep_notifier_ = nullptr;
    X1EPlatformShared *shared_ = nullptr;
    volatile uint32_t suspended_ = 0;
    uint8_t *klog_page_ = nullptr;
    uint32_t klog_seq_ = 0;
    uint32_t klog_last_pos_ = 0;
    bool klog_ready_ = false;
    static X1ENVMeBlock *s_instance_;
    friend void x1e_klog_flush_now(void);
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
    bool wait_ready(bool ready);
    uint32_t doorbell(uint16_t qid, bool cq) const { return 0x1000u + (2u * qid + (cq ? 1u : 0u)) * (4u << dstrd_); }
    int submit(Queue &q, SQE cmd, uint32_t *dw0_out);
    bool adopt_controller();
    void discover_apfs_write_whitelist();
    int rw_blocks_locked(bool write, uint64_t lba, uint32_t nblks);
};

OSDefineMetaClassAndStructors(X1ENVMeBlock, IOBlockStorageDevice)

X1ENVMeBlock *X1ENVMeBlock::s_instance_ = nullptr;

// Per-machine disk layout (config/machine.env -> -D flags). The build refuses to run without them.
#if !defined(X1E_NVME_SAFE_FIRST) || !defined(X1E_NVME_SAFE_LAST) || !defined(X1E_NVME_LOG_RING_LBA) || !defined(X1E_APFS_CONTAINER_UUID)
#error "X1E_NVME_SAFE_FIRST / X1E_NVME_SAFE_LAST / X1E_NVME_LOG_RING_LBA / X1E_APFS_CONTAINER_UUID must be set (config/machine.env)"
#endif

namespace {
constexpr uint64_t kLogRingFirstLba = X1E_NVME_LOG_RING_LBA;  // last 1 MiB of the iSC partition (tail slack after the 500 MiB container)
constexpr uint32_t kLogRingTotalBytes = x1e_prev_klog::kDefaultRingBytes;   // 896 LBAs = 448 KiB (7x prev_klog 64 KiB tail cap)
constexpr uint32_t kLogRingTotalBlks = kLogRingTotalBytes / 512u;
constexpr uint32_t kLogRingHdrBytes = x1e_prev_klog::kHdrBytes;
constexpr uint32_t kLogRingBodyCap = kLogRingTotalBytes - kLogRingHdrBytes;

// Disjoint partitioning of the 1 MiB iSC tail slack strictly after the 500 MiB APFS iSC container:
//   [isc_last - 2047 .. isc_last - 1152] = klog ring    (448 KiB, 896 LBAs)
//   [isc_last - 1151 .. isc_last - 1088] = NVRAM Slot A ( 32 KiB,  64 LBAs)
//   [isc_last - 1087 .. isc_last - 1024] = NVRAM Slot B ( 32 KiB,  64 LBAs)
//   [isc_last - 1023 .. isc_last -  512] = EAN Slot A   (256 KiB, 512 LBAs)
//   [isc_last -  511 .. isc_last       ] = EAN Slot B   (256 KiB, 512 LBAs)
constexpr uint64_t kNvramStoreFirstLba = kLogRingFirstLba + kLogRingTotalBlks;
constexpr uint32_t kNvramStoreSlotBytes = 32u * 1024u;
constexpr uint32_t kNvramStoreSlotBlks = kNvramStoreSlotBytes / 512u;
constexpr uint32_t kNvramStoreSlotCount = 2u;
constexpr uint32_t kNvramStoreTotalBlks = kNvramStoreSlotBlks * kNvramStoreSlotCount;

constexpr uint64_t kEanStoreFirstLba = kLogRingFirstLba + 1024ULL;
constexpr uint32_t kEanStoreSlotBytes = 256u * 1024u;
constexpr uint32_t kEanStoreSlotBlks = kEanStoreSlotBytes / 512u;
constexpr uint32_t kEanStoreSlotCount = 2u;
constexpr uint32_t kEanStoreTotalBlks = kEanStoreSlotBlks * kEanStoreSlotCount;
constexpr uint32_t kEanChunkBytes = 32u * 1024u; // 64 LBAs = 32 KiB per NVMe transfer (MDTS-safe)
static_assert(kLogRingTotalBlks == 896u,
              "klog ring must occupy exactly 896 LBAs (448 KiB)");
static_assert(kNvramStoreFirstLba == kLogRingFirstLba + 896ULL,
              "NVRAM store must start immediately after the 448 KiB klog ring");
static_assert(kNvramStoreFirstLba + kNvramStoreTotalBlks == kEanStoreFirstLba,
              "NVRAM A/B slots must end immediately before the EAN store");
static_assert(kEanStoreFirstLba == kLogRingFirstLba + 1024ULL,
              "EAN store base LBA must remain fixed at kLogRingFirstLba + 1024");
static_assert(kLogRingTotalBlks + kNvramStoreTotalBlks + kEanStoreTotalBlks == 2048u,
              "iSC tail regions must sum to exactly 2048 LBAs (1 MiB)");
static_assert(kNvramStoreSlotBytes <= kEanChunkBytes,
              "NVRAM slot transfer must fit within MDTS-safe chunk size");
static_assert(kEanChunkBytes <= kBounceBytes && (kEanChunkBytes % kPageSize) == 0u,
              "EAN chunk size must fit inside DMA bounce buffer and be page-aligned");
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
            log_timer_->setTimeoutMS(3000);
        }
    }
}

void
X1ENVMeBlock::setup_ean_store()
{
    constexpr uint64_t kIscMinSectors = 501ULL * 2048ULL;
    constexpr uint64_t kIscContainerSectors = 500ULL * 2048ULL;
    const uint64_t eanLastLba = kEanStoreFirstLba + kEanStoreTotalBlks - 1ULL;
    const uint64_t nvramLastLba = kNvramStoreFirstLba + kNvramStoreTotalBlks - 1ULL;
    const bool geomOk =
        has_isc_range_ &&
        block_size_ == 512 &&
        bounce_.va != nullptr &&
        (isc_last_lba_ - isc_first_lba_ + 1ULL) >= kIscMinSectors &&
        kLogRingFirstLba >= isc_first_lba_ + kIscContainerSectors &&
        kNvramStoreFirstLba >= kLogRingFirstLba + kLogRingTotalBlks &&
        nvramLastLba < kEanStoreFirstLba &&
        eanLastLba <= isc_last_lba_ &&
        is_write_allowed(kNvramStoreFirstLba, kNvramStoreTotalBlks) &&
        is_write_allowed(kEanStoreFirstLba, kEanStoreTotalBlks);

    if (!geomOk) {
        ean_store_ready_ = false;
        nvram_store_ready_ = false;
        IOLog("[x1e-nvme] EAN/NVRAM persistent stores disabled (has_isc=%u bs=%llu nvram=%llu..%llu ean=%llu..%llu isc=%llu..%llu)\n",
              has_isc_range_ ? 1u : 0u, block_size_, kNvramStoreFirstLba, nvramLastLba,
              kEanStoreFirstLba, eanLastLba, isc_first_lba_, isc_last_lba_);
        return;
    }

    // Verify iSC APFS container superblock ('NXSB') at isc_first_lba_ strictly ends
    // before kLogRingFirstLba so neither klog, NVRAM, nor EAN slots can ever overlap APFS blocks.
    bool nxsbOk = false;
    bool sawNxsb = false;
    uint64_t nxsbEndLba = 0;
    int nxsbReadSt = -1;
    IOLockLock(io_lock_);
    nxsbReadSt = rw_blocks_locked(false, isc_first_lba_, 1);
    if (nxsbReadSt == 0) {
        nxsbOk = x1e_ean::validateIscNxsbEndBefore(
            static_cast<const uint8_t *>(bounce_.va),
            isc_first_lba_, kLogRingFirstLba, &nxsbEndLba, &sawNxsb);
    }
    IOLockUnlock(io_lock_);
    if (nxsbReadSt != 0 || !nxsbOk) {
        ean_store_ready_ = false;
        nvram_store_ready_ = false;
        IOLog("[x1e-nvme] EAN/NVRAM persistent stores disabled (iSC NXSB check failed: read=%d saw_nxsb=%u end=%llu tail=%llu)\n",
              nxsbReadSt, sawNxsb ? 1u : 0u, nxsbEndLba, kLogRingFirstLba);
        return;
    }

    ean_store_ready_ = true;
    nvram_store_ready_ = true;
    X1EPlatformShared *shared = __atomic_load_n(&shared_, __ATOMIC_ACQUIRE);
    if (!shared) {
        shared = x1ePlatformSharedInit();
        if (shared) {
            __atomic_store_n(&shared_, shared, __ATOMIC_RELEASE);
        }
    }
    if (shared) {
        __atomic_store_n(&shared->eanReadSlotFn, &X1ENVMeBlock::eanReadSlotBridge, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->eanWriteSlotFn, &X1ENVMeBlock::eanWriteSlotBridge, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->nvramReadSlotFn, &X1ENVMeBlock::nvramReadSlotBridge, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->nvramWriteSlotFn, &X1ENVMeBlock::nvramWriteSlotBridge, __ATOMIC_RELEASE);
        IOLog("[x1e-nvme] persistent stores ready: NVRAM LBA %llu..%llu (2x32 KiB), EAN LBA %llu..%llu (2x256 KiB) inside iSC %llu..%llu\n",
              kNvramStoreFirstLba, nvramLastLba, kEanStoreFirstLba, eanLastLba, isc_first_lba_, isc_last_lba_);
    } else {
        IOLog("[x1e-nvme] EAN/NVRAM persistent store geometry OK but X1EPlatformShared unavailable\n");
    }
}

int
X1ENVMeBlock::eanReadSlotBridge(uint32_t slotIndex, void *buf, uint32_t bytes)
{
    X1ENVMeBlock *self = s_instance_;
    if (!self) {
        return ENODEV;
    }
    return self->eanReadSlot(slotIndex, buf, bytes);
}

int
X1ENVMeBlock::eanWriteSlotBridge(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush)
{
    X1ENVMeBlock *self = s_instance_;
    if (!self) {
        return ENODEV;
    }
    return self->eanWriteSlot(slotIndex, buf, bytes, flush);
}

int
X1ENVMeBlock::nvramReadSlotBridge(uint32_t slotIndex, void *buf, uint32_t bytes)
{
    X1ENVMeBlock *self = s_instance_;
    if (!self) {
        return ENODEV;
    }
    return self->nvramReadSlot(slotIndex, buf, bytes);
}

int
X1ENVMeBlock::nvramWriteSlotBridge(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush)
{
    X1ENVMeBlock *self = s_instance_;
    if (!self) {
        return ENODEV;
    }
    return self->nvramWriteSlot(slotIndex, buf, bytes, flush);
}

int
X1ENVMeBlock::eanReadSlot(uint32_t slotIndex, void *buf, uint32_t bytes)
{
    if (!ean_store_ready_ || !io_lock_ || !bounce_.va) {
        return ENODEV;
    }
    if (!buf || slotIndex >= kEanStoreSlotCount || bytes == 0u ||
        bytes > kEanStoreSlotBytes || (bytes % 512u) != 0u) {
        return EINVAL;
    }
    const uint64_t slotLba = kEanStoreFirstLba + static_cast<uint64_t>(slotIndex) * kEanStoreSlotBlks;
    const uint32_t totalBlks = bytes / 512u;
    if (!has_isc_range_ || slotLba < isc_first_lba_ || slotLba + totalBlks - 1ULL > isc_last_lba_) {
        return EACCES;
    }
    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        return EBUSY;
    }

    IOLockLock(io_lock_);
    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(io_lock_);
        return EBUSY;
    }
    const uint32_t csts = bar_.r32(kCSTS);
    if (csts == 0xffffffffu || (csts & kCSTS_CFS) || !(csts & kCSTS_RDY)) {
        IOLockUnlock(io_lock_);
        return EIO;
    }

    const uint32_t chunkBlksMax = kEanChunkBytes / 512u;
    uint8_t *dst = static_cast<uint8_t *>(buf);
    uint32_t doneBlks = 0;
    int err = 0;
    while (doneBlks < totalBlks) {
        const uint32_t rem = totalBlks - doneBlks;
        const uint32_t chunk = (rem < chunkBlksMax) ? rem : chunkBlksMax;
        const uint32_t chunkBytes = chunk * 512u;
        const int st = rw_blocks_locked(false, slotLba + doneBlks, chunk);
        if (st != 0) {
            err = EIO;
            break;
        }
        memcpy(dst + static_cast<size_t>(doneBlks) * 512u, bounce_.va, chunkBytes);
        doneBlks += chunk;
    }
    IOLockUnlock(io_lock_);
    return err;
}

int
X1ENVMeBlock::eanWriteSlot(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush)
{
    if (!ean_store_ready_ || !io_lock_ || !bounce_.va) {
        return ENODEV;
    }
    if (!buf || slotIndex >= kEanStoreSlotCount || bytes == 0u ||
        bytes > kEanStoreSlotBytes || (bytes % 512u) != 0u) {
        return EINVAL;
    }
    const uint64_t slotLba = kEanStoreFirstLba + static_cast<uint64_t>(slotIndex) * kEanStoreSlotBlks;
    const uint32_t totalBlks = bytes / 512u;
    if (!has_isc_range_ || slotLba < isc_first_lba_ || slotLba + totalBlks - 1ULL > isc_last_lba_) {
        return EACCES;
    }
    if (!is_write_allowed(slotLba, totalBlks)) {
        return EROFS;
    }
    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        return EBUSY;
    }

    IOLockLock(io_lock_);
    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(io_lock_);
        return EBUSY;
    }
    const uint32_t csts = bar_.r32(kCSTS);
    if (csts == 0xffffffffu || (csts & kCSTS_CFS) || !(csts & kCSTS_RDY)) {
        IOLockUnlock(io_lock_);
        return EIO;
    }

    const uint32_t chunkBlksMax = kEanChunkBytes / 512u;
    const uint8_t *src = static_cast<const uint8_t *>(buf);
    uint32_t doneBlks = 0;
    int err = 0;
    while (doneBlks < totalBlks) {
        const uint32_t rem = totalBlks - doneBlks;
        const uint32_t chunk = (rem < chunkBlksMax) ? rem : chunkBlksMax;
        const uint32_t chunkBytes = chunk * 512u;
        memcpy(bounce_.va, src + static_cast<size_t>(doneBlks) * 512u, chunkBytes);
        const int st = rw_blocks_locked(true, slotLba + doneBlks, chunk);
        if (st != 0) {
            err = (st == -2) ? EROFS : EIO;
            break;
        }
        doneBlks += chunk;
    }
    if (err == 0 && flush) {
        SQE fl = {};
        fl.cdw0 = 0x00; // Explicit NVMe Flush after final EAN slot chunk
        fl.nsid = 1;
        if (submit(io_, fl, nullptr) != 0) {
            err = EIO;
        }
    }
    IOLockUnlock(io_lock_);
    return err;
}

int
X1ENVMeBlock::nvramReadSlot(uint32_t slotIndex, void *buf, uint32_t bytes)
{
    if (!nvram_store_ready_ || !io_lock_ || !bounce_.va) {
        return ENODEV;
    }
    if (!buf || slotIndex >= kNvramStoreSlotCount || bytes == 0u ||
        bytes > kNvramStoreSlotBytes || (bytes % 512u) != 0u) {
        return EINVAL;
    }
    const uint64_t slotLba = kNvramStoreFirstLba + static_cast<uint64_t>(slotIndex) * kNvramStoreSlotBlks;
    const uint32_t totalBlks = bytes / 512u;
    if (!has_isc_range_ || slotLba < kNvramStoreFirstLba || slotLba + totalBlks > kEanStoreFirstLba ||
        slotLba + totalBlks - 1ULL > isc_last_lba_) {
        return EACCES;
    }
    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        return EBUSY;
    }

    IOLockLock(io_lock_);
    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(io_lock_);
        return EBUSY;
    }
    const uint32_t csts = bar_.r32(kCSTS);
    if (csts == 0xffffffffu || (csts & kCSTS_CFS) || !(csts & kCSTS_RDY)) {
        IOLockUnlock(io_lock_);
        return EIO;
    }

    const uint32_t chunkBlksMax = kEanChunkBytes / 512u;
    uint8_t *dst = static_cast<uint8_t *>(buf);
    uint32_t doneBlks = 0;
    int err = 0;
    while (doneBlks < totalBlks) {
        const uint32_t rem = totalBlks - doneBlks;
        const uint32_t chunk = (rem < chunkBlksMax) ? rem : chunkBlksMax;
        const uint32_t chunkBytes = chunk * 512u;
        const int st = rw_blocks_locked(false, slotLba + doneBlks, chunk);
        if (st != 0) {
            err = EIO;
            break;
        }
        memcpy(dst + static_cast<size_t>(doneBlks) * 512u, bounce_.va, chunkBytes);
        doneBlks += chunk;
    }
    IOLockUnlock(io_lock_);
    return err;
}

int
X1ENVMeBlock::nvramWriteSlot(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush)
{
    if (!nvram_store_ready_ || !io_lock_ || !bounce_.va) {
        return ENODEV;
    }
    if (!buf || slotIndex >= kNvramStoreSlotCount || bytes == 0u ||
        bytes > kNvramStoreSlotBytes || (bytes % 512u) != 0u) {
        return EINVAL;
    }
    const uint64_t slotLba = kNvramStoreFirstLba + static_cast<uint64_t>(slotIndex) * kNvramStoreSlotBlks;
    const uint32_t totalBlks = bytes / 512u;
    if (!has_isc_range_ || slotLba < kNvramStoreFirstLba || slotLba + totalBlks > kEanStoreFirstLba ||
        slotLba + totalBlks - 1ULL > isc_last_lba_) {
        return EACCES;
    }
    if (!is_write_allowed(slotLba, totalBlks)) {
        return EROFS;
    }
    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        return EBUSY;
    }

    IOLockLock(io_lock_);
    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(io_lock_);
        return EBUSY;
    }
    const uint32_t csts = bar_.r32(kCSTS);
    if (csts == 0xffffffffu || (csts & kCSTS_CFS) || !(csts & kCSTS_RDY)) {
        IOLockUnlock(io_lock_);
        return EIO;
    }

    const uint32_t chunkBlksMax = kEanChunkBytes / 512u;
    const uint8_t *src = static_cast<const uint8_t *>(buf);
    uint32_t doneBlks = 0;
    int err = 0;
    while (doneBlks < totalBlks) {
        const uint32_t rem = totalBlks - doneBlks;
        const uint32_t chunk = (rem < chunkBlksMax) ? rem : chunkBlksMax;
        const uint32_t chunkBytes = chunk * 512u;
        memcpy(bounce_.va, src + static_cast<size_t>(doneBlks) * 512u, chunkBytes);
        const int st = rw_blocks_locked(true, slotLba + doneBlks, chunk);
        if (st != 0) {
            err = (st == -2) ? EROFS : EIO;
            break;
        }
        doneBlks += chunk;
    }
    if (err == 0 && flush) {
        SQE fl = {};
        fl.cdw0 = 0x00; // Explicit NVMe Flush after final NVRAM slot chunk
        fl.nsid = 1;
        if (submit(io_, fl, nullptr) != 0) {
            err = EIO;
        }
    }
    IOLockUnlock(io_lock_);
    return err;
}

IOReturn
X1ENVMeBlock::sleepWakeHandler(void *target, void *, UInt32 messageType,
                               IOService *, void *messageArgument, vm_size_t)
{
    auto *self = static_cast<X1ENVMeBlock *>(target);
    if (!self) {
        if (messageArgument) {
            acknowledgeSleepWakeNotification(messageArgument);
        }
        return kIOReturnSuccess;
    }

    switch (messageType) {
    case kIOMessageCanSystemSleep:
        if (messageArgument) {
            acknowledgeSleepWakeNotification(messageArgument);
        }
        return kIOReturnSuccess;
    case kIOMessageSystemWillSleep: {
        // Flush pending X1EEAN / X1ENVRAM updates BEFORE taking io_lock_ / latching suspended_.
        // Lock hierarchy: gPersistLock -> X1ENVMeBlock::io_lock_.
        if (X1EPlatformShared *shared = __atomic_load_n(&self->shared_, __ATOMIC_ACQUIRE)) {
            if (auto preSleepFn = __atomic_load_n(&shared->eanPreSleepSyncFn, __ATOMIC_ACQUIRE)) {
                preSleepFn();
            }
            if (auto nvramPreSleepFn = __atomic_load_n(&shared->nvramPreSleepSyncFn, __ATOMIC_ACQUIRE)) {
                nvramPreSleepFn();
            }
        }
        if (self->klog_ready_) {
            self->flush_klog(false);
        }
        if (self->io_lock_) {
            IOLockLock(self->io_lock_);
            __atomic_store_n(&self->suspended_, 1u, __ATOMIC_RELEASE);
            IOLockUnlock(self->io_lock_);
        } else {
            __atomic_store_n(&self->suspended_, 1u, __ATOMIC_RELEASE);
        }
        if (messageArgument) {
            acknowledgeSleepWakeNotification(messageArgument);
        }
        return kIOReturnSuccess;
    }
    case kIOMessageSystemWillPowerOn:
    case kIOMessageSystemWillNotSleep: {
        if (self->io_lock_) {
            IOLockLock(self->io_lock_);
            __atomic_store_n(&self->suspended_, 0u, __ATOMIC_RELEASE);
            IOLockUnlock(self->io_lock_);
        } else {
            __atomic_store_n(&self->suspended_, 0u, __ATOMIC_RELEASE);
        }
        // Flush any X1EEAN / X1ENVRAM updates deferred with EBUSY while NVMe was suspended.
        if (X1EPlatformShared *shared = __atomic_load_n(&self->shared_, __ATOMIC_ACQUIRE)) {
            if (auto postWakeFn = __atomic_load_n(&shared->eanPostWakeSyncFn, __ATOMIC_ACQUIRE)) {
                postWakeFn();
            }
            if (auto nvramPostWakeFn = __atomic_load_n(&shared->nvramPostWakeSyncFn, __ATOMIC_ACQUIRE)) {
                nvramPostWakeFn();
            }
        }
        if (messageArgument) {
            acknowledgeSleepWakeNotification(messageArgument);
        }
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnSuccess;
    }
}

void
X1ENVMeBlock::flush_klog(bool panic_ctx)
{
    if (!klog_ready_ || !klog_page_) {
        return;
    }
    if (!panic_ctx && __atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    const uint32_t cur_pos = x1e_klog_pos;
    if (!panic_ctx && cur_pos == klog_last_pos_) {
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

    const uint32_t max_chunk_blks = (uint32_t)(kBounceBytes / block_size_);
    const uint32_t total_blks = kLogRingTotalBytes / (uint32_t)block_size_;
    uint32_t done_blks = 0;
    while (done_blks < total_blks) {
        const uint32_t chunk = (total_blks - done_blks < max_chunk_blks) ? (total_blks - done_blks) : max_chunk_blks;
        const uint32_t bytes = chunk * (uint32_t)block_size_;
        memcpy(bounce_.va, klog_page_ + done_blks * block_size_, bytes);
        if (rw_blocks_locked(true, kLogRingFirstLba + done_blks, chunk) != 0) {
            break;
        }
        done_blks += chunk;
    }
    if (panic_ctx) {
        SQE fl = {};
        fl.cdw0 = 0x00;
        fl.nsid = 1;
        submit(io_, fl, nullptr);
    }
    klog_last_pos_ = cur_pos;
    if (!panic_ctx) {
        IOLockUnlock(io_lock_);
    }
}

void
X1ENVMeBlock::logTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *self = OSDynamicCast(X1ENVMeBlock, owner);
    if (self) {
        if (!__atomic_load_n(&self->shared_, __ATOMIC_ACQUIRE)) {
            if (X1EPlatformShared *sh = x1ePlatformShared())
                __atomic_store_n(&self->shared_, sh, __ATOMIC_RELEASE);
        }
        self->flush_klog(false);
        sender->setTimeoutMS(3000);
    }
}

// Stage 5 W4: synchronous flush for other native kexts' bring-up tracing (thread context only, takes io_lock_).
extern "C" void
x1e_klog_flush_now(void)
{
    if (X1ENVMeBlock::s_instance_) {
        X1ENVMeBlock::s_instance_->flush_klog(false);
    }
}

void
X1ENVMeBlock::panicFlushLog(void)
{
    if (s_instance_) {
        s_instance_->flush_klog(true);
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
X1ENVMeBlock::wait_ready(bool ready)
{
    for (uint32_t ms = 0; ms <= timeout_ms_; ms++) {
        const uint32_t csts = bar_.r32(kCSTS);
        if (csts == 0xffffffffu || (csts & kCSTS_CFS)) {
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
X1ENVMeBlock::submit(Queue &q, SQE cmd, uint32_t *dw0_out)
{
    const uint16_t cid = q.next_cid++;
    cmd.cdw0 |= (uint32_t)cid << 16;
    SQE *sq = static_cast<SQE *>(q.sq.va);
    sq[q.tail] = cmd;
    IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&sq[q.tail], sizeof(SQE));
    __builtin_arm_dsb(0xf);
    q.tail = (q.tail + 1) % q.entries;
    bar_.w32(doorbell(q.qid, false), q.tail);

    volatile CQE *cq = static_cast<volatile CQE *>(q.cq.va);
    for (uint32_t us = 0; us < 5000000; ) {
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&cq[q.head], sizeof(CQE));
        __builtin_arm_dsb(0xf);
        const uint16_t st = cq[q.head].status;
        if ((st & 1u) == q.phase) {
            const uint16_t got_cid = cq[q.head].cid;
            if (dw0_out) {
                *dw0_out = cq[q.head].dw0;
            }
            q.head = (q.head + 1) % q.entries;
            if (q.head == 0) {
                q.phase ^= 1;
            }
            bar_.w32(doorbell(q.qid, true), q.head);
            if (got_cid != cid) {
                IOLog("[x1e-nvme] completion cid %u != submitted %u\n", got_cid, cid);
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

bool
X1ENVMeBlock::adopt_controller()
{
    Mapping rp, ssd;
    DMA ident;
    bool ok = false;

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
        if (!bar0 || !bar_.map_io(bar0, 0x2000)) {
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
    }

    if (!admin_.sq.alloc(kPageSize) || !admin_.cq.alloc(kPageSize) ||
        !io_.sq.alloc(kPageSize) || !io_.cq.alloc(kPageSize) ||
        !bounce_.alloc(kBounceBytes) || !prp_list_.alloc(kPageSize) ||
        !ident.alloc(kPageSize)) {
        IOLog("[x1e-nvme] DMA allocation failed\n");
        goto out;
    }

    bar_.w32(kCC, bar_.r32(kCC) & ~1u);
    if (!wait_ready(false)) {
        goto out;
    }
    admin_.entries = kAdminEntries;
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
        c.cdw0 = 0x06;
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
    }

    // Identify Namespace 1
    {
        bzero(ident.va, kPageSize);
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        SQE c = {};
        c.cdw0 = 0x06;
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
        block_size_ = 1ULL << lbads;
        if (blocks_ == 0 || block_size_ < 512 || block_size_ > 4096) {
            IOLog("[x1e-nvme] invalid NS1 geometry: %llu x %llu\n", blocks_, block_size_);
            goto out;
        }
    }

    // Create IO CQ & SQ
    {
        io_.entries = kIOEntries;
        io_.qid = kIOQueueID;
        SQE c = {};
        c.cdw0 = 0x05;
        c.prp1 = io_.cq.pa;
        c.cdw10 = ((kIOEntries - 1) << 16) | kIOQueueID;
        c.cdw11 = 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        c = {};
        c.cdw0 = 0x01;
        c.prp1 = io_.sq.pa;
        c.cdw10 = ((kIOEntries - 1) << 16) | kIOQueueID;
        c.cdw11 = ((uint32_t)kIOQueueID << 16) | 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
    }

    discover_apfs_write_whitelist();
    IOLog("[x1e-nvme] X1ENVMeBlock ready (%s): \"%s\" fw \"%s\", %llu x %llu B (%llu MiB)\n",
        write_enabled_ ? "APFS-WHITELIST-RW" : "READ-ONLY",
        product_, revision_, blocks_, block_size_, (blocks_ * block_size_) >> 20);
    ok = true;

out:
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
    // Hard safety bounds: the gap between your last non-Apple partition and the next one (config/machine.env)
    constexpr uint64_t kSafeGapFirst = X1E_NVME_SAFE_FIRST;
    constexpr uint64_t kSafeGapLast  = X1E_NVME_SAFE_LAST;
    static_assert(kSafeGapFirst < kSafeGapLast, "X1E_NVME_SAFE_FIRST must be below X1E_NVME_SAFE_LAST");
    static_assert(kLogRingFirstLba >= kSafeGapFirst && kLogRingFirstLba + 1024 - 1 <= kSafeGapLast, "log ring must sit inside the safe gap");
    static_assert(kEanStoreFirstLba >= kSafeGapFirst &&
                  kEanStoreFirstLba + kEanStoreTotalBlks - 1ULL <= kSafeGapLast,
                  "EAN store must sit inside the safe gap");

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
X1ENVMeBlock::rw_blocks_locked(bool write, uint64_t lba, uint32_t nblks)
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

    SQE c = {};
    c.cdw0 = write ? 0x01u : 0x02u;   // NVMe Write (0x01) or Read (0x02)
    c.nsid = 1;
    c.prp1 = bounce_.pa;
    if (pages == 2) {
        c.prp2 = bounce_.pa + kPageSize;
    } else if (pages > 2) {
        uint64_t *prp = static_cast<uint64_t *>(prp_list_.va);
        for (unsigned i = 1; i < pages; i++) {
            prp[i - 1] = bounce_.pa + (uint64_t)i * kPageSize;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)prp_list_.va, (pages - 1) * sizeof(uint64_t));
        __builtin_arm_dsb(0xf);
        c.prp2 = prp_list_.pa;
    }
    c.cdw10 = (uint32_t)lba;
    c.cdw11 = (uint32_t)(lba >> 32);
    c.cdw12 = nblks - 1;

    int st = submit(io_, c, nullptr);
    if (st == 0) {
        if (!write) {
            IOFlushProcessorCache(kernel_task, (IOVirtualAddress)bounce_.va, bytes);
            __builtin_arm_dsb(0xf);
            read_ops_++;
        } else {
            write_ops_++;
        }
    }
    return st;
}

IOReturn
X1ENVMeBlock::doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions)
{
    if (!write_enabled_) {
        return kIOReturnSuccess;
    }
    IOLockLock(io_lock_);
    SQE c = {};
    c.cdw0 = 0x00;   // NVMe Flush
    c.nsid = 1;
    int st = submit(io_, c, nullptr);
    IOLockUnlock(io_lock_);
    return (st == 0) ? kIOReturnSuccess : kIOReturnIOError;
}

bool
X1ENVMeBlock::is_host_write_allowed(uint64_t lba, uint64_t nblks) const
{
    if (!is_write_allowed(lba, nblks)) {
        return false;
    }
    if (has_isc_range_) {
        // Isolate OS/APFS host writes strictly below the reserved 1 MiB iSC tail
        // [kLogRingFirstLba .. isc_last_lba_] (448 KiB klog + 64 KiB NVRAM A/B + 512 KiB EAN A/B).
        if (!x1e_ean::isHostIscWriteAllowed(lba, nblks, isc_first_lba_, isc_last_lba_, kLogRingFirstLba)) {
            return false;
        }
    }
    return true;
}

IOReturn
X1ENVMeBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                               IOStorageAttributes * /*attributes*/, IOStorageCompletion *completion)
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

    const UInt64 max_chunk_blks = kBounceBytes / block_size_;
    const IOByteCount total = (IOByteCount)(nblks * block_size_);
    IOByteCount done = 0;

    IOReturn status = buffer->prepare();
    if (status == kIOReturnSuccess) {
        IOLockLock(io_lock_);
        const uint32_t csts = bar_.r32(kCSTS);
        if (csts == 0xffffffffu || (csts & kCSTS_CFS) || !(csts & kCSTS_RDY)) {
            IOLog("[x1e-nvme] controller not ready on I/O (CSTS=0x%08x)\n", csts);
            IOLockUnlock(io_lock_);
            buffer->complete();
            IOStorage::complete(completion, kIOReturnIOError, 0);
            return kIOReturnSuccess;
        }
        UInt64 cur_lba = block;
        UInt64 rem = nblks;
        while (rem > 0) {
            const uint32_t chunk = (uint32_t)(rem < max_chunk_blks ? rem : max_chunk_blks);
            const IOByteCount bytes = (IOByteCount)(chunk * block_size_);
            if (write && buffer->readBytes(done, bounce_.va, bytes) != bytes) {
                status = kIOReturnIOError;
                break;
            }
            const int st = rw_blocks_locked(write, cur_lba, chunk);
            if (st != 0) {
                IOLog("[x1e-nvme] %s failed lba=%llu nblks=%u st=%d\n", write ? "WRITE" : "READ", cur_lba, chunk, st);
                status = (st == -2) ? kIOReturnNotWritable : kIOReturnIOError;
                break;
            }
            if (!write && buffer->writeBytes(done, bounce_.va, bytes) != bytes) {
                status = kIOReturnIOError;
                break;
            }
            cur_lba += chunk;
            rem -= chunk;
            done += bytes;
        }
        IOLockUnlock(io_lock_);
        buffer->complete();
    }

    IOStorage::complete(completion, status, (status == kIOReturnSuccess) ? total : done);
    return kIOReturnSuccess;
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
    io_lock_ = IOLockAlloc();
    if (!io_lock_ || !adopt_controller()) {
        return false;
    }
    if (X1EPlatformShared *shared = x1ePlatformSharedInit()) {
        __atomic_store_n(&shared_, shared, __ATOMIC_RELEASE);
    }
    setup_klog_ring();
    if (!s_instance_) {
        s_instance_ = this;
    }
    setup_ean_store();
    if (IOService::getPMRootDomain()) {
        sleep_notifier_ = registerPrioritySleepWakeInterest(&X1ENVMeBlock::sleepWakeHandler, this, nullptr);
    }

    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSDictionary *device = OSDictionary::withCapacity(2);
    if (protocol && device) {
        OSString *bus = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
        OSString *loc = OSString::withCString(kIOPropertyInternalKey);
        OSString *prod = OSString::withCString(product_);
        OSString *vend = OSString::withCString(vendor_);
        protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, bus);
        protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, loc);
        device->setObject(kIOPropertyProductNameKey, prod);
        device->setObject(kIOPropertyVendorNameKey, vend);
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        setProperty(kIOPropertyDeviceCharacteristicsKey, device);
        OSSafeReleaseNULL(bus);
        OSSafeReleaseNULL(loc);
        OSSafeReleaseNULL(prod);
        OSSafeReleaseNULL(vend);
    }
    OSSafeReleaseNULL(protocol);
    OSSafeReleaseNULL(device);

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
X1ENVMeBlock::free()
{
    if (sleep_notifier_) {
        sleep_notifier_->remove();
        sleep_notifier_ = nullptr;
    }
    if (s_instance_ == this) {
        if (X1EPlatformShared *shared = __atomic_load_n(&shared_, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&shared->eanReadSlotFn, nullptr, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->eanWriteSlotFn, nullptr, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->nvramReadSlotFn, nullptr, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->nvramWriteSlotFn, nullptr, __ATOMIC_RELEASE);
        }
        x1e_klog_flush_fn = nullptr;
        s_instance_ = nullptr;
    }
    bounce_.release();
    prp_list_.release();
    io_.release();
    admin_.release();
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
