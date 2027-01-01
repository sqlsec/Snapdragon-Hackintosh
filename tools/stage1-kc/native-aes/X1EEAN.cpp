// SPDX-License-Identifier: APSL-2.0
// Bare-metal X1E80100 persistent AppleNVMeEAN backing store (adapted from XnuEAN, APSL-2.0).
// Provides an AppleNVMeEAN backing store for AppleVirtualPlatformXART backed by encrypted,
// HMAC-SHA256 authenticated dual-slot A/B storage in the trailing 512 KiB of the iSC partition
// (via X1ENVMeBlock's X1EPlatformShared raw-slot callbacks), and publishes
// AppleVirtualPlatformSealedRegisters after AppleKeyStore starts.
//
// Exported AppleVirtIOStorage symbol audit (macOS 27.3 26C62):
//   - AppleVirtIOStorage exports only the 4 hooked AppleNVMeEAN methods below
//     (eanGetSize, eanRead, eanWrite, eanSwap) and AppleVirtualPlatform exports
//     sealedRegisterUpdate. IONVMeFamily's eanErase/syncEAN are NOT exported by
//     AppleVirtIOStorage, so we intentionally hook only the 4 verified symbols.

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/aes.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wextern-c-compat"
#include <libkern/crypto/crypto_internal.h>
#pragma clang diagnostic pop
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <sys/errno.h>
#include <sys/random.h>
#include <sys/sysctl.h>

#include "../native-display/X1EPlatformShared.h"
#include "X1EEanStore.h"

extern "C" uint64_t xnuKvtophys(vm_offset_t va) __asm("_kvtophys");
extern "C" void xnuPhysWriteWord(uint64_t paddr, unsigned int data) __asm("_ml_phys_write_word_64");
extern "C" void xnuInvalidateIcache(vm_offset_t va, size_t length) __asm("_InvalidatePoU_IcacheRegion");

extern "C" void appleEanGetSize(void) __asm("__ZN12AppleNVMeEAN10eanGetSizeEj");
extern "C" void appleEanRead(void) __asm("__ZN12AppleNVMeEAN7eanReadEjPvj");
extern "C" void appleEanWrite(void) __asm("__ZN12AppleNVMeEAN8eanWriteEjPvj");
extern "C" void appleEanSwap(void) __asm("__ZN12AppleNVMeEAN7eanSwapEjj");
extern "C" void appleSealedRegisterUpdate(void) __asm("__ZN35AppleVirtualPlatformSealedRegisters20sealedRegisterUpdateEPKhyS1_m");

namespace {

// Lock hierarchy (strictly enforced to prevent deadlocks):
//   1. gPersistLock (outer): serializes gSlotBuf, gPlainBuf, gPersist, and NVMe slot I/O.
//   2. gStateLock   (inner): protects gStore and gDirtySeq (RAM-only, microsecond critical sections).
//   3. X1ENVMeBlock::io_lock_ (innermost, inside eanReadSlotFn/eanWriteSlotFn): NEVER held under gStateLock.
IOLock *gStateLock = nullptr;
IOLock *gPersistLock = nullptr;

x1e_ean::StoreState gStore;
x1e_ean::StoreState gLoadTempStore; // Protected exclusively by gPersistLock (eliminates stack StoreState)
x1e_ean::PersistController gPersist;
uint8_t *gSlotBuf = nullptr;   // 256 KiB heap buffer (protected by gPersistLock)
uint8_t *gPlainBuf = nullptr;  // ~256 KiB heap scratch buffer (protected by gPersistLock, scrubbed on use)
uint64_t gDirtySeq = 0;        // Protected by gStateLock

// Lock-free atomic telemetry mirrors for read-only debug.x1e_ean_stats sysctl
// (so sysctl never stalls on gPersistLock / NVMe I/O).
volatile uint32_t gStatPersist = 0;
volatile uint32_t gStatNvmeReady = 0;
volatile uint32_t gStatLoaded = 0;
volatile int32_t  gStatActiveSlot = -1;
volatile uint64_t gStatGen = 0;
volatile uint64_t gStatWrites = 0;
volatile uint64_t gStatFlushes = 0;
volatile uint64_t gStatSleepSyncs = 0;
volatile uint32_t gStatDirty = 0;
volatile int32_t  gStatLastErr = 0;
bool gSysctlRegistered = false;

void *kernelEanAlloc(size_t bytes)
{
    return IOMallocData(bytes ? bytes : 1u);
}

void kernelEanFree(void *ptr, size_t bytes)
{
    if (ptr) {
        IOFreeData(ptr, bytes ? bytes : 1u);
    }
}

int kernelAes256Ctr(const uint8_t key[32], const uint8_t iv[16],
                    const uint8_t *in, uint8_t *out, size_t len, void *)
{
    if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt) {
        return -1;
    }
    static const uint8_t kZeroIv[16] = {};
    aes_encrypt_ctx encCtx;
    int rc = aes_encrypt_key(key, 32, &encCtx);
    if (rc != 0) {
        x1e_ean::secureZero(&encCtx, sizeof(encCtx));
        return rc;
    }

    uint8_t ctr[16];
    uint8_t ks[16];
    memcpy(ctr, iv, sizeof(ctr));
    for (size_t off = 0; off < len; off += 16u) {
        rc = aes_encrypt_cbc(ctr, kZeroIv, 1u, ks, &encCtx);
        if (rc != 0) {
            break;
        }
        const size_t chunk = (len - off < 16u) ? (len - off) : 16u;
        for (size_t i = 0; i < chunk; ++i) {
            out[off + i] = static_cast<uint8_t>(in[off + i] ^ ks[i]);
        }
        for (int i = 15; i >= 0; --i) {
            if (++ctr[i] != 0) {
                break;
            }
        }
    }
    x1e_ean::secureZero(&encCtx, sizeof(encCtx));
    x1e_ean::secureZero(ctr, sizeof(ctr));
    x1e_ean::secureZero(ks, sizeof(ks));
    return rc;
}

int kernelRandomBytes(uint8_t *out, size_t len, void *)
{
    if (!out && len > 0) {
        return -1;
    }
    if (len > 0) {
        read_random(out, static_cast<u_int>(len));
    }
    return 0;
}

int kernelReadSlot(uint32_t slotIndex, void *buf, uint32_t bytes, void *)
{
    X1EPlatformShared *shared = x1ePlatformShared();
    if (!shared) {
        return ENODEV;
    }
    auto fn = __atomic_load_n(&shared->eanReadSlotFn, __ATOMIC_ACQUIRE);
    if (!fn) {
        return ENODEV;
    }
    return fn(slotIndex, buf, bytes);
}

int kernelWriteSlot(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush, void *)
{
    X1EPlatformShared *shared = x1ePlatformShared();
    if (!shared) {
        return ENODEV;
    }
    auto fn = __atomic_load_n(&shared->eanWriteSlotFn, __ATOMIC_ACQUIRE);
    if (!fn) {
        return ENODEV;
    }
    return fn(slotIndex, buf, bytes, flush);
}

size_t readDtPropBytes(IORegistryEntry *entry, const char *name,
                       uint8_t *outBuf, size_t cap, bool trimTrailingNul)
{
    if (!entry || !name || !outBuf || cap == 0) {
        return 0;
    }
    OSObject *obj = entry->copyProperty(name);
    if (!obj) {
        return 0;
    }
    size_t len = 0;
    if (OSData *data = OSDynamicCast(OSData, obj)) {
        const size_t rawLen = data->getLength();
        const uint8_t *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
        if (bytes && rawLen > 0) {
            len = (rawLen < cap) ? rawLen : cap;
            memcpy(outBuf, bytes, len);
        }
    } else if (OSString *str = OSDynamicCast(OSString, obj)) {
        const char *cstr = str->getCStringNoCopy();
        if (cstr) {
            const size_t rawLen = strlen(cstr);
            len = (rawLen < cap) ? rawLen : cap;
            memcpy(outBuf, cstr, len);
        }
    }
    OSSafeReleaseNULL(obj);
    if (trimTrailingNul) {
        while (len > 0 && outBuf[len - 1] == 0) {
            --len;
        }
    }
    return len;
}

__attribute__((noinline)) uint32_t deriveDeviceKeysFromDT(x1e_ean::DerivedKeys &outKeys)
{
    uint8_t ecid[32] = {};
    uint8_t serial[64] = {};
    uint8_t mlb[64] = {};
    uint8_t bootUuid[64] = {};
    size_t ecidLen = 0, serialLen = 0, mlbLen = 0, bootUuidLen = 0;

    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        ecidLen = readDtPropBytes(chosen, "unique-chip-id", ecid, sizeof(ecid), false);
        mlbLen = readDtPropBytes(chosen, "mlb-serial-number", mlb, sizeof(mlb), true);
        bootUuidLen = readDtPropBytes(chosen, "boot-uuid", bootUuid, sizeof(bootUuid), true);
        chosen->release();
    }
    if (IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane)) {
        serialLen = readDtPropBytes(root, "serial-number", serial, sizeof(serial), true);
        if (mlbLen == 0) {
            mlbLen = readDtPropBytes(root, "mlb-serial-number", mlb, sizeof(mlb), true);
        }
        root->release();
    }

#ifdef X1E_APFS_CONTAINER_UUID
    static const char kApfsUuid[] = X1E_APFS_CONTAINER_UUID;
#else
    static const char kApfsUuid[] = "";
#endif
    const size_t apfsUuidLen = strlen(kApfsUuid);

    x1e_ean::DeviceKeyInput in;
    in.ecid = ecid;
    in.ecidLen = ecidLen;
    in.serial = serial;
    in.serialLen = serialLen;
    in.mlb = mlb;
    in.mlbLen = mlbLen;
    in.bootUuid = bootUuid;
    in.bootUuidLen = bootUuidLen;
    in.apfsUuid = reinterpret_cast<const uint8_t *>(kApfsUuid);
    in.apfsUuidLen = apfsUuidLen;

    x1e_ean::deriveDeviceKeys(in, outKeys);

    const uint32_t mask =
        (ecidLen ? (1u << 0) : 0u) |
        (serialLen ? (1u << 1) : 0u) |
        (mlbLen ? (1u << 2) : 0u) |
        (bootUuidLen ? (1u << 3) : 0u) |
        (apfsUuidLen ? (1u << 4) : 0u);

    x1e_ean::secureZero(ecid, sizeof(ecid));
    x1e_ean::secureZero(serial, sizeof(serial));
    x1e_ean::secureZero(mlb, sizeof(mlb));
    x1e_ean::secureZero(bootUuid, sizeof(bootUuid));
    return mask;
}

bool isPersistBackendReady()
{
    if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt) {
        return false;
    }
    X1EPlatformShared *shared = x1ePlatformShared();
    if (!shared) {
        return false;
    }
    return __atomic_load_n(&shared->eanReadSlotFn, __ATOMIC_ACQUIRE) != nullptr &&
           __atomic_load_n(&shared->eanWriteSlotFn, __ATOMIC_ACQUIRE) != nullptr;
}

// Caller must hold gPersistLock (does not touch gStore; entries/bytes are read under gStateLock in sysctl).
void publishAtomicStatsLocked(uint64_t latestDirtySeq)
{
    const x1e_ean::PersistStats st = gPersist.stats();
    __atomic_store_n(&gStatPersist, st.persistEnabled ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatNvmeReady, st.nvmeReady ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatLoaded, st.loaded ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatActiveSlot, st.activeSlot, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatGen, st.generation, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatWrites, st.writes, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatFlushes, st.flushes, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatSleepSyncs, st.sleepSyncs, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatDirty,
                     (st.nvmeReady && latestDirtySeq != gPersist.flushedSeq()) ? 1u : 0u,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&gStatLastErr, st.lastErr, __ATOMIC_RELEASE);
}

void flushEanToNvme(bool isSleepSync)
{
    if (!gPersistLock || !gStateLock || !gSlotBuf || !gPlainBuf) {
        return;
    }
    if (__atomic_load_n(&gStatNvmeReady, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }

    IOLockLock(gPersistLock);
    for (unsigned attempt = 0; attempt < 4u; ++attempt) {
        uint64_t snapSeq = 0;
        uint32_t snapEntries = 0;
        uint32_t snapBytes = 0;
        bool needFlush = false;
        bool packOk = false;

        IOLockLock(gStateLock);
        snapSeq = gDirtySeq;
        if (snapSeq != gPersist.flushedSeq()) {
            needFlush = true;
            packOk = gStore.pack(gPlainBuf, x1e_ean::kMaxPayloadBytes, snapEntries, snapBytes);
        }
        IOLockUnlock(gStateLock);

        if (!needFlush) {
            __atomic_store_n(&gStatDirty, 0u, __ATOMIC_RELEASE);
            break;
        }
        if (!packOk) {
            x1e_ean::secureZero(gPlainBuf, x1e_ean::kMaxPayloadBytes);
            __atomic_store_n(&gStatLastErr, -3, __ATOMIC_RELEASE);
            break;
        }

        // gStateLock is NOT held here; NVMe I/O runs solely under gPersistLock -> io_lock_.
        const int rc = gPersist.commitSnapshot(snapSeq, snapEntries, snapBytes, isSleepSync);

        IOLockLock(gStateLock);
        const uint64_t latestSeq = gDirtySeq;
        IOLockUnlock(gStateLock);
        publishAtomicStatsLocked(latestSeq);

        if (rc != 0) {
            if (rc != EBUSY) {
                IOLog("[x1e-ean] slot persist failed (err=%d gen=%llu)\n",
                      rc, static_cast<unsigned long long>(gPersist.generation()));
            }
            break;
        }
        if (latestSeq == gPersist.flushedSeq()) {
            break;
        }
    }
    IOLockUnlock(gPersistLock);
}

void eanPreSleepSyncBridge(void)
{
    flushEanToNvme(true);
}

void eanPostWakeSyncBridge(void)
{
    flushEanToNvme(true);
}

} // namespace

static int x1eEanStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) {
        return EPERM;
    }
    uint32_t entries = 0;
    uint32_t payloadBytes = 0;
    if (gStateLock) {
        IOLockLock(gStateLock);
        entries = gStore.entryCount();
        payloadBytes = gStore.packedPayloadBytes();
        IOLockUnlock(gStateLock);
    }

    char buf[256] = {};
    snprintf(buf, sizeof(buf),
             "persist=%u nvme_ready=%u loaded=%u active_slot=%d gen=%llu entries=%u payload_bytes=%u writes=%llu flushes=%llu sleep_syncs=%llu dirty=%u last_err=%d\n",
             __atomic_load_n(&gStatPersist, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatNvmeReady, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatLoaded, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatActiveSlot, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gStatGen, __ATOMIC_ACQUIRE)),
             entries,
             payloadBytes,
             static_cast<unsigned long long>(__atomic_load_n(&gStatWrites, __ATOMIC_ACQUIRE)),
             static_cast<unsigned long long>(__atomic_load_n(&gStatFlushes, __ATOMIC_ACQUIRE)),
             static_cast<unsigned long long>(__atomic_load_n(&gStatSleepSyncs, __ATOMIC_ACQUIRE)),
             __atomic_load_n(&gStatDirty, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatLastErr, __ATOMIC_ACQUIRE));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ean_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, x1eEanStatsSysctl, "A",
                  "X1E persistent AppleNVMeEAN backing store telemetry (read-only metadata)");

extern "C" uint32_t x1e_ean_get_size(void *, uint32_t key)
{
    if (!gStateLock) {
        return 0;
    }
    IOLockLock(gStateLock);
    const uint32_t size = gStore.getSize(key);
    IOLockUnlock(gStateLock);
    return size;
}

extern "C" IOReturn x1e_ean_read(void *, uint32_t key, void *buffer, uint32_t length)
{
    if (!gStateLock) {
        return kIOReturnNotReady;
    }
    IOLockLock(gStateLock);
    const int rc = gStore.read(key, buffer, length);
    IOLockUnlock(gStateLock);
    if (rc == 0) {
        return kIOReturnSuccess;
    }
    return (rc == -2) ? kIOReturnBadArgument : kIOReturnNotFound;
}

extern "C" IOReturn x1e_ean_write(void *, uint32_t key, void *buffer, uint32_t length)
{
    if (!gStateLock) {
        return kIOReturnNotReady;
    }
    if (length > x1e_ean::kMaxEntryBlob || (length > 0 && !buffer)) {
        return kIOReturnBadArgument;
    }

    IOLockLock(gStateLock);
    const int rc = gStore.write(key, buffer, length);
    if (rc == 0) {
        ++gDirtySeq;
        if (__atomic_load_n(&gStatNvmeReady, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&gStatDirty, 1u, __ATOMIC_RELEASE);
        }
    }
    IOLockUnlock(gStateLock);

    if (rc != 0) {
        if (rc == -2) return kIOReturnBadArgument;
        if (rc == -3) return kIOReturnNoSpace;
        return kIOReturnNoMemory;
    }

    // Persist outside gStateLock (gPersistLock -> io_lock_). If NVMe is sleeping (EBUSY),
    // RAM state remains authoritative and dirty stays latched for post-wake flush.
    flushEanToNvme(false);
    return kIOReturnSuccess;
}

extern "C" IOReturn x1e_ean_swap(void *, uint32_t a, uint32_t b)
{
    if (!gStateLock) {
        return kIOReturnNotReady;
    }
    IOLockLock(gStateLock);
    const bool changed = gStore.swap(a, b);
    if (changed) {
        ++gDirtySeq;
        if (__atomic_load_n(&gStatNvmeReady, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&gStatDirty, 1u, __ATOMIC_RELEASE);
        }
    }
    IOLockUnlock(gStateLock);

    if (changed) {
        flushEanToNvme(false);
    }
    return kIOReturnSuccess;
}

extern "C" uint32_t x1e_sealed_register_update(void *, const uint8_t *, uint64_t, const uint8_t *, size_t length)
{
    return length <= 512;
}

// The platform stand-in used by yzddmr6/onepluspad-2pro-macos (79fa7fe)
// documents this read-only MobileGestalt service contract. X1E uses an
// independent IOResources match and only its existing empty ADT record.
class AppleDiagnosticDataAccessReadOnly : public IOService {
    OSDeclareDefaultStructors(AppleDiagnosticDataAccessReadOnly)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(AppleDiagnosticDataAccessReadOnly, IOService)

bool AppleDiagnosticDataAccessReadOnly::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen)
        return false;
    OSObject *record = chosen->copyProperty("syscfg-v2-data");
    chosen->release();

    // build_x1e_adt.py supplies 24 erased bytes. Never expose a board's
    // populated SysCfg if another boot source provides a different value.
    OSData *data = OSDynamicCast(OSData, record);
    constexpr unsigned kEmptySize = 24;
    const uint8_t *bytes = data && data->getLength() == kEmptySize
        ? static_cast<const uint8_t *>(data->getBytesNoCopy()) : nullptr;
    bool empty = bytes != nullptr;
    for (unsigned i = 0; empty && i < kEmptySize; ++i)
        empty = bytes[i] == 0xff;

    const bool ready = empty && setProperty("AppleDiagnosticDataSysCfg", data);
    OSSafeReleaseNULL(record);
    if (!ready)
        return false;
    registerService();
    return true;
}

class X1EEAN : public IOService {
    OSDeclareDefaultStructors(X1EEAN)
    IOService *fEan = nullptr;
    IOService *fSealed = nullptr;
    bool fSealedHooked = false;
    static bool redirect(void (*from)(void), const void *to, const char *what);
    static void publishSealedRegisters(void *self, wait_result_t);
    static void waitAndPublishEan(void *self, wait_result_t);
    void loadFromNvmeAndRegisterEan(bool backendReady);
    void waitAndRegisterSealedRegisters();

public:
    bool start(IOService *provider) override;
    void free() override;
};

OSDefineMetaClassAndStructors(X1EEAN, IOService)

bool X1EEAN::redirect(void (*from)(void), const void *to, const char *what)
{
    uintptr_t src = (uintptr_t)ptrauth_strip((void *)from, ptrauth_key_function_pointer);
    uintptr_t dst = (uintptr_t)ptrauth_strip((void *)to, ptrauth_key_function_pointer);
    intptr_t delta = (intptr_t)(dst - src);
    if (delta & 3 || delta >= (1 << 27) || delta < -(1 << 27)) {
        IOLog("[x1e-ean] %s out of branch range (%p -> %p)\n", what, (void *)src, (void *)dst);
        return false;
    }
    uint64_t pa = xnuKvtophys(src);
    if (!pa)
        return false;
    xnuPhysWriteWord(pa, 0x14000000u | (((uint32_t)(delta >> 2)) & 0x03ffffffu));
    xnuInvalidateIcache(src, 4);
    return true;
}

void X1EEAN::loadFromNvmeAndRegisterEan(bool backendReady)
{
    bool persistActive = false;
    if (backendReady) {
        IOLockLock(gPersistLock);
        x1e_ean::SlotIoOps ioOps{};
        ioOps.readSlot = &kernelReadSlot;
        ioOps.writeSlot = &kernelWriteSlot;
        gPersist.setIo(ioOps);

        x1e_ean::Allocator alloc{ &kernelEanAlloc, &kernelEanFree };
        gLoadTempStore.init(alloc);
        x1e_ean::SlotStatus st[x1e_ean::kSlotCount] = {
            x1e_ean::SlotStatus::kBadMagic,
            x1e_ean::SlotStatus::kBadMagic,
        };
        const bool restored = gPersist.loadBestSlot(gLoadTempStore, st);
        persistActive = gPersist.isNvmeReady();

        IOLockLock(gStateLock);
        if (restored && gDirtySeq == 0) {
            gStore.adoptFrom(gLoadTempStore);
        } else {
            gLoadTempStore.clear();
        }
        const uint64_t curSeq = gDirtySeq;
        const uint32_t entries = gStore.entryCount();
        const uint32_t payloadBytes = gStore.packedPayloadBytes();
        IOLockUnlock(gStateLock);
        gLoadTempStore.clear();

        publishAtomicStatsLocked(curSeq);
        const int32_t activeSlot = gPersist.activeSlot();
        const uint64_t gen = gPersist.generation();
        IOLockUnlock(gPersistLock);

        if (persistActive) {
            if (X1EPlatformShared *shared = x1ePlatformShared()) {
                __atomic_store_n(&shared->eanPreSleepSyncFn, &eanPreSleepSyncBridge, __ATOMIC_RELEASE);
                __atomic_store_n(&shared->eanPostWakeSyncFn, &eanPostWakeSyncBridge, __ATOMIC_RELEASE);
            }
        }

        IOLog("[x1e-ean] persistent load done: restored=%u nvme_ready=%u active_slot=%d gen=%llu entries=%u bytes=%u slot_st=(%d,%d)\n",
              restored ? 1u : 0u,
              persistActive ? 1u : 0u,
              activeSlot,
              static_cast<unsigned long long>(gen),
              entries,
              payloadBytes,
              static_cast<int>(st[0]),
              static_cast<int>(st[1]));
    } else {
        IOLockLock(gPersistLock);
        publishAtomicStatsLocked(0);
        IOLockUnlock(gPersistLock);
    }

    if (fEan) {
        fEan->registerService();
        IOLog("[x1e-ean] AppleNVMeEAN registered (%s)\n",
              persistActive ? "iSC A/B persistent EAN" : "in-memory fallback EAN");
    }
}

void X1EEAN::waitAndRegisterSealedRegisters()
{
    OSDictionary *match = IOService::serviceMatching("AppleKeyStore");
    IOService *aks = match ? IOService::waitForMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(aks);
    OSObject *sealed = OSMetaClass::allocClassWithName("AppleVirtualPlatformSealedRegisters");
    fSealed = OSDynamicCast(IOService, sealed);
    if (fSealed && fSealed->init(nullptr) && fSealed->attach(this)) {
        fSealed->registerService();
        IOLog("[x1e-ean] AppleVirtualPlatformSealedRegisters registered (after AppleKeyStore)\n");
    } else {
        IOLog("[x1e-ean] cannot make AppleVirtualPlatformSealedRegisters (%p)\n", sealed);
        OSSafeReleaseNULL(sealed);
        fSealed = nullptr;
    }
}

void X1EEAN::waitAndPublishEan(void *arg, wait_result_t)
{
    X1EEAN *self = static_cast<X1EEAN *>(arg);
    constexpr uint32_t kPollStepMs = 5u;
    constexpr uint32_t kMaxWaitMs = 5000u;
    bool ready = isPersistBackendReady();
    for (uint32_t waited = 0; !ready && waited < kMaxWaitMs; waited += kPollStepMs) {
        IOSleep(kPollStepMs);
        ready = isPersistBackendReady();
    }
    if (!ready) {
        IOLog("[x1e-ean] backend wait timed out after %u ms (nvme/corecrypto); falling back to in-memory EAN\n",
              kMaxWaitMs);
    }
    self->loadFromNvmeAndRegisterEan(ready);
    if (self->fSealedHooked) {
        self->waitAndRegisterSealedRegisters();
    }
    self->release();
    thread_terminate(current_thread());
}

void X1EEAN::publishSealedRegisters(void *arg, wait_result_t)
{
    X1EEAN *self = static_cast<X1EEAN *>(arg);
    self->waitAndRegisterSealedRegisters();
    self->release();
    thread_terminate(current_thread());
}

bool X1EEAN::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    gStateLock = IOLockAlloc();
    gPersistLock = IOLockAlloc();
    if (!gStateLock || !gPersistLock)
        return false;

    x1e_ean::Allocator alloc{ &kernelEanAlloc, &kernelEanFree };
    gStore.init(alloc);

    uint32_t persistArg = 1u;
    (void)PE_parse_boot_argn("x1e-ean-persist", &persistArg, sizeof(persistArg));
    const bool persistEnabled = (persistArg != 0u);

    if (persistEnabled) {
        gSlotBuf = static_cast<uint8_t *>(IOMallocData(x1e_ean::kSlotBytes));
        gPlainBuf = static_cast<uint8_t *>(IOMallocData(x1e_ean::kMaxPayloadBytes));
        if (!gSlotBuf || !gPlainBuf) {
            IOLog("[x1e-ean] persist buffer allocation failed; falling back to in-memory EAN\n");
            if (gSlotBuf) {
                IOFreeData(gSlotBuf, x1e_ean::kSlotBytes);
                gSlotBuf = nullptr;
            }
            if (gPlainBuf) {
                IOFreeData(gPlainBuf, x1e_ean::kMaxPayloadBytes);
                gPlainBuf = nullptr;
            }
        }
    }

    const bool usePersist = persistEnabled && gSlotBuf != nullptr && gPlainBuf != nullptr;
    x1e_ean::DerivedKeys keys;
    const uint32_t bindingMask = usePersist ? deriveDeviceKeysFromDT(keys) : 0u;
    x1e_ean::CryptoOps cryptoOps{};
    cryptoOps.aes256Ctr = &kernelAes256Ctr;
    cryptoOps.randomBytes = &kernelRandomBytes;
    x1e_ean::SlotIoOps emptyIo{};
    gPersist.init(alloc, keys, cryptoOps, emptyIo, gSlotBuf, gPlainBuf, usePersist);
    x1e_ean::secureZero(&keys, sizeof(keys));

    if (!redirect(appleEanGetSize, (const void *)&x1e_ean_get_size, "eanGetSize") ||
        !redirect(appleEanRead, (const void *)&x1e_ean_read, "eanRead") ||
        !redirect(appleEanWrite, (const void *)&x1e_ean_write, "eanWrite") ||
        !redirect(appleEanSwap, (const void *)&x1e_ean_swap, "eanSwap"))
        return false;

    fSealedHooked = redirect(appleSealedRegisterUpdate,
                             (const void *)&x1e_sealed_register_update,
                             "sealedRegisterUpdate");

    OSObject *object = OSMetaClass::allocClassWithName("AppleNVMeEAN");
    fEan = OSDynamicCast(IOService, object);
    if (!fEan || !fEan->init(nullptr) || !fEan->attach(this)) {
        IOLog("[x1e-ean] cannot make AppleNVMeEAN (%p)\n", object);
        OSSafeReleaseNULL(object);
        fEan = nullptr;
        return false;
    }
    fEan->setProperty("EmbeddedDeviceTypeEAN", kOSBooleanTrue);

    if (!gSysctlRegistered) {
        sysctl_register_oid(&sysctl__debug_x1e_ean_stats);
        gSysctlRegistered = true;
    }

    if (!usePersist) {
        IOLog("[x1e-ean] persistence disabled (boot-arg x1e-ean-persist=%u); registering in-memory EAN\n",
              persistArg);
        loadFromNvmeAndRegisterEan(false);
        if (fSealedHooked) {
            thread_t thread;
            retain();
            if (kernel_thread_start(&X1EEAN::publishSealedRegisters, this, &thread) == KERN_SUCCESS)
                thread_deallocate(thread);
            else
                release();
        }
        registerService();
        return true;
    }

    IOLog("[x1e-ean] KDF initialized (binding_mask=0x%x)\n", bindingMask);

    // Non-blocking IOKit start contract: never IOSleep() on the matching thread.
    // If X1ENVMeBlock + corecrypto are already ready, load synchronously and register fEan now;
    // otherwise defer fEan->registerService() to a short-lived kernel thread so AppleVirtualPlatformXART
    // still observes the restored store on its very first eanGetSize/eanRead.
    if (isPersistBackendReady()) {
        loadFromNvmeAndRegisterEan(true);
        if (fSealedHooked) {
            thread_t thread;
            retain();
            if (kernel_thread_start(&X1EEAN::publishSealedRegisters, this, &thread) == KERN_SUCCESS)
                thread_deallocate(thread);
            else
                release();
        }
    } else {
        thread_t thread;
        retain();
        if (kernel_thread_start(&X1EEAN::waitAndPublishEan, this, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
        } else {
            release();
            IOLog("[x1e-ean] waitAndPublishEan thread spawn failed; falling back to in-memory EAN\n");
            loadFromNvmeAndRegisterEan(false);
            if (fSealedHooked) {
                retain();
                if (kernel_thread_start(&X1EEAN::publishSealedRegisters, this, &thread) == KERN_SUCCESS)
                    thread_deallocate(thread);
                else
                    release();
            }
        }
    }

    registerService();
    return true;
}

void X1EEAN::free()
{
    if (X1EPlatformShared *shared = x1ePlatformShared()) {
        __atomic_store_n(&shared->eanPreSleepSyncFn, nullptr, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->eanPostWakeSyncFn, nullptr, __ATOMIC_RELEASE);
    }
    if (gSysctlRegistered) {
        sysctl_unregister_oid(&sysctl__debug_x1e_ean_stats);
        gSysctlRegistered = false;
    }
    gPersist.scrubKeys();
    gLoadTempStore.clear();
    gStore.clear();
    if (gSlotBuf) {
        x1e_ean::secureZero(gSlotBuf, x1e_ean::kSlotBytes);
        IOFreeData(gSlotBuf, x1e_ean::kSlotBytes);
        gSlotBuf = nullptr;
    }
    if (gPlainBuf) {
        x1e_ean::secureZero(gPlainBuf, x1e_ean::kMaxPayloadBytes);
        IOFreeData(gPlainBuf, x1e_ean::kMaxPayloadBytes);
        gPlainBuf = nullptr;
    }
    if (gPersistLock) {
        IOLockFree(gPersistLock);
        gPersistLock = nullptr;
    }
    if (gStateLock) {
        IOLockFree(gStateLock);
        gStateLock = nullptr;
    }
    OSSafeReleaseNULL(fSealed);
    OSSafeReleaseNULL(fEan);
    IOService::free();
}

extern "C" {
kern_return_t x1e_ean_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_ean_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
