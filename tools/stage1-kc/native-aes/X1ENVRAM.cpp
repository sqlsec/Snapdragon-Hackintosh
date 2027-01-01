// SPDX-License-Identifier: APSL-2.0
//
// X1ENVRAM.cpp: Clean-room IONVRAMController for Snapdragon X Elite (X1E80100).
// Backs IODTNVRAM (including com.apple.System.fp-state for FairPlayIOKit/adid and
// fmm-mobileme-token-FMM) with domain-separated, HKDF+AES-256-CTR+HMAC-SHA256
// dual-slot A/B storage in iSC tail slack [kLogRingFirstLba + 896 .. +1023]
// (2 x 32 KiB, strictly disjoint from klog ring and X1EEAN slots).
//
// Boot-hydrate & lock contract (verified against xnu-12377.121.6 + 0054 patch):
//   - X1ENVRAM loads and decrypts the highest-generation encrypted CHRP bank from iSC A/B
//     slots on a short-lived background thread (never blocking IOKit matching), validates the
//     CHRP header + Adler-32, stages it in RAM gBankBuf, releases gPersistLock, and then calls
//     IONVRAMController::registerService() under a gHydrating guard.
//   - Synchronously inside registerService(), IODTNVRAM::registerNVRAMController() ->
//     IONVRAMCHRPHandler::setController() (0054-x1e-iodtnvram-controller-reload.patch) reads
//     gBankBuf via X1ENVRAM::read() (RAM-only under gStateLock, zero NVMe I/O), natively
//     decodes entries via XNU convertPropToObject(), atomically merges only missing non-denied
//     variables under NVRAMWRITELOCK(_variableLock) (preserving live boot-args and existing
//     variables without touching runtime verifyPermission()), and publishes read-only zero-value
//     diagnostic metadata back on this controller for debug.x1e_nvram_stats.
//   - Lock hierarchy: gPersistLock (outer) -> gStateLock (RAM-only) / X1ENVMeBlock::io_lock_.
//     gStateLock NEVER spans NVMe I/O; read()/write()/sync() NEVER call back into IODTNVRAM.

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/nvram/IONVRAMController.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/aes.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wextern-c-compat"
#include <libkern/crypto/crypto_internal.h>
#pragma clang diagnostic pop
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/random.h>
#include <sys/sysctl.h>

#include "../native-display/X1EPlatformShared.h"
#include "X1ENvramStore.h"

namespace {

// Lock hierarchy:
//   1. gPersistLock (outer): serializes gSlotBuf, gPlainBuf, gPersist, NVMe slot I/O.
//   2. gStateLock   (inner): protects gBankBuf, gBankLen, gCurrentBank, gActiveBank, gDirtySeq,
//      gStatRejKeysCsv (RAM-only).
//   3. X1ENVMeBlock::io_lock_ (innermost inside nvramReadSlotFn/nvramWriteSlotFn): NEVER under gStateLock.
//   loadHydrateAndRegister() releases gPersistLock BEFORE calling IONVRAMController::registerService()
//   so lock order remains strictly one-way (IODTNVRAM::_controllerLock -> gStateLock / _variableLock,
//   and IODTNVRAM -> gPersistLock -> gStateLock / io_lock_).
constexpr uint32_t kMaxLogicalBanks = 2u;

IOLock *gStateLock = nullptr;
IOLock *gPersistLock = nullptr;

x1e_nvram::PersistController gPersist;
uint8_t *gBankBuf = nullptr;    // 16 KiB live RAM bank shadow (protected by gStateLock)
uint32_t gBankLen = 0;          // Active bank byte length (protected by gStateLock)
uint32_t gCurrentBank = 0;      // Selected bank index 0..kMaxLogicalBanks-1 (protected by gStateLock)
uint32_t gActiveBank = 0;       // Bank index currently holding live gBankBuf (protected by gStateLock)
uint64_t gDirtySeq = 0;         // Monotonic write counter (protected by gStateLock)

uint8_t *gSlotBuf = nullptr;    // 32 KiB encrypted A/B slot buffer (protected by gPersistLock)
uint8_t *gPlainBuf = nullptr;   // 16 KiB plaintext snapshot buffer (protected by gPersistLock)

volatile uint32_t gHydrating = 0;

// Lock-free atomic telemetry mirrors for read-only debug.x1e_nvram_stats sysctl.
volatile uint32_t gStatPersist = 0;
volatile uint32_t gStatNvmeReady = 0;
volatile uint32_t gStatLoaded = 0;
volatile int32_t  gStatActiveSlot = -1;
volatile uint64_t gStatGen = 0;
volatile uint32_t gStatBytes = 0;
volatile uint64_t gStatWrites = 0;
volatile uint64_t gStatFlushes = 0;
volatile uint64_t gStatSleepSyncs = 0;
volatile uint64_t gStatShutdownSyncs = 0;
volatile uint32_t gStatHydrateFail = 0;
volatile uint32_t gStatHydrateReload = 0;
volatile uint32_t gStatHydrateExist = 0;
volatile uint32_t gStatDirty = 0;
volatile int32_t  gStatLastErr = 0;
char gStatRejKeysCsv[x1e_nvram::kRejKeysCsvCap] = "none"; // protected by gStateLock (RAM-only)
bool gSysctlRegistered = false;

int nvramAes256Ctr(const uint8_t key[32], const uint8_t iv[16],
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

int nvramRandomBytes(uint8_t *out, size_t len, void *)
{
    if (!out && len > 0) {
        return -1;
    }
    if (len > 0) {
        read_random(out, static_cast<u_int>(len));
    }
    return 0;
}

int nvramReadSlot(uint32_t slotIndex, void *buf, uint32_t bytes, void *)
{
    X1EPlatformShared *shared = x1ePlatformShared();
    if (!shared) {
        return ENODEV;
    }
    auto fn = __atomic_load_n(&shared->nvramReadSlotFn, __ATOMIC_ACQUIRE);
    if (!fn) {
        return ENODEV;
    }
    return fn(slotIndex, buf, bytes);
}

int nvramWriteSlot(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush, void *)
{
    X1EPlatformShared *shared = x1ePlatformShared();
    if (!shared) {
        return ENODEV;
    }
    auto fn = __atomic_load_n(&shared->nvramWriteSlotFn, __ATOMIC_ACQUIRE);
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

__attribute__((noinline)) uint32_t deriveNvramKeysFromDT(x1e_nvram::DerivedKeys &outKeys)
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

    x1e_nvram::DeviceKeyInput in;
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

    x1e_nvram::deriveDeviceKeys(in, outKeys);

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

bool isNvramBackendReady()
{
    if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt) {
        return false;
    }
    X1EPlatformShared *shared = x1ePlatformShared();
    if (!shared) {
        return false;
    }
    return __atomic_load_n(&shared->nvramReadSlotFn, __ATOMIC_ACQUIRE) != nullptr &&
           __atomic_load_n(&shared->nvramWriteSlotFn, __ATOMIC_ACQUIRE) != nullptr;
}

void publishAtomicStatsLocked(uint64_t latestDirtySeq, uint32_t liveBankBytes)
{
    const x1e_nvram::PersistStats st = gPersist.stats();
    __atomic_store_n(&gStatPersist, st.persistEnabled ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatNvmeReady, st.nvmeReady ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatLoaded, st.loaded ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatActiveSlot, st.activeSlot, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatGen, st.generation, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatBytes, liveBankBytes, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatWrites, st.writes, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatFlushes, st.flushes, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatSleepSyncs, st.sleepSyncs, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatShutdownSyncs, st.shutdownSyncs, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatHydrateFail, st.hydrateFailedKeys, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatHydrateReload, st.hydrateReloaded, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatHydrateExist, st.hydrateExistingSkipped, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatDirty,
                     (st.nvmeReady && latestDirtySeq != gPersist.flushedSeq()) ? 1u : 0u,
                     __ATOMIC_RELEASE);
    __atomic_store_n(&gStatLastErr, st.lastErr, __ATOMIC_RELEASE);
}

void seedInitialBankFromChosen()
{
    if (!gBankBuf) {
        return;
    }
    memset(gBankBuf, 0, x1e_nvram::kMaxBankBytes);
    gBankLen = x1e_nvram::kDefaultBankBytes;
    gCurrentBank = 0u;
    gActiveBank = 0u;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSObject *obj = chosen->copyProperty("nvram-proxy-data");
        if (OSData *data = OSDynamicCast(OSData, obj)) {
            const uint32_t len = static_cast<uint32_t>(data->getLength());
            if (len >= 32u && len <= x1e_nvram::kMaxBankBytes && data->getBytesNoCopy()) {
                memcpy(gBankBuf, data->getBytesNoCopy(), len);
                gBankLen = len;
            }
        }
        OSSafeReleaseNULL(obj);
        chosen->release();
    }
}

uint32_t readU32Prop(IORegistryEntry *entry, const char *name)
{
    if (!entry || !name) {
        return 0u;
    }
    OSObject *obj = entry->copyProperty(name);
    uint32_t val = 0u;
    if (OSNumber *num = OSDynamicCast(OSNumber, obj)) {
        val = num->unsigned32BitValue();
    } else if (OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
        val = b->getValue() ? 1u : 0u;
    }
    OSSafeReleaseNULL(obj);
    return val;
}

void readRejKeysProp(IORegistryEntry *entry, const char *name, x1e_nvram::RejectedKeyLog &outLog)
{
    outLog.reset();
    if (!entry || !name) {
        return;
    }
    OSObject *obj = entry->copyProperty(name);
    if (OSString *str = OSDynamicCast(OSString, obj)) {
        outLog.recordFromCsv(str->getCStringNoCopy());
    }
    OSSafeReleaseNULL(obj);
}

void flushNvramToNvme(x1e_nvram::SyncTrigger trigger)
{
    if (!gPersistLock || !gStateLock || !gSlotBuf || !gPlainBuf || !gBankBuf) {
        return;
    }
    if (__atomic_load_n(&gStatNvmeReady, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }

    IOLockLock(gPersistLock);
    for (unsigned attempt = 0; attempt < 4u; ++attempt) {
        uint64_t snapSeq = 0;
        uint32_t snapBytes = 0;
        bool needFlush = false;

        IOLockLock(gStateLock);
        snapSeq = gDirtySeq;
        if (snapSeq != gPersist.flushedSeq() && gBankLen >= 32u && gBankLen <= x1e_nvram::kMaxBankBytes) {
            needFlush = true;
            snapBytes = gBankLen;
            memcpy(gPlainBuf, gBankBuf, snapBytes);
        }
        IOLockUnlock(gStateLock);

        if (!needFlush) {
            __atomic_store_n(&gStatDirty, 0u, __ATOMIC_RELEASE);
            break;
        }
        // Never persist an erased (0xFF) or partially-written CHRP image to iSC A/B slots.
        if (!x1e_nvram::validateChrpBankHeader(gPlainBuf, snapBytes)) {
            x1e_ean::secureZero(gPlainBuf, snapBytes);
            __atomic_store_n(&gStatLastErr, EINVAL, __ATOMIC_RELEASE);
            break;
        }

        // gStateLock is NOT held here; NVMe I/O runs strictly under gPersistLock -> io_lock_.
        const int rc = gPersist.commitBankWithTrigger(gPlainBuf, snapBytes, snapSeq, trigger);
        x1e_ean::secureZero(gPlainBuf, snapBytes);

        IOLockLock(gStateLock);
        const uint64_t latestSeq = gDirtySeq;
        const uint32_t curBytes = gBankLen;
        IOLockUnlock(gStateLock);
        publishAtomicStatsLocked(latestSeq, curBytes);

        if (rc != 0) {
            if (rc != EBUSY) {
                IOLog("[x1e-nvram] slot persist failed (err=%d gen=%llu)\n",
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

void nvramPreSleepSyncBridge(void)
{
    flushNvramToNvme(x1e_nvram::SyncTrigger::kSleep);
}

void nvramPostWakeSyncBridge(void)
{
    flushNvramToNvme(x1e_nvram::SyncTrigger::kSleep);
}

inline void nvramAckPriorityPower(void *messageArgument)
{
    // registerPrioritySleepWakeInterest delivers IOPowerStateChangeNotification* via
    // IOServicePM::pmTellClientWithResponse(); setting returnValue=0 acknowledges
    // synchronously without passing the stack pointer to acknowledgeSleepWakeNotification().
    if (IOPowerStateChangeNotification *notify =
            static_cast<IOPowerStateChangeNotification *>(messageArgument)) {
        notify->returnValue = 0;
    }
}

IOReturn nvramPriorityPowerInterest(void *, void *, UInt32 messageType, IOService *,
                                    void *messageArgument, vm_size_t)
{
    switch (messageType) {
    case kIOMessageCanSystemSleep:
    case kIOMessageCanSystemPowerOff:
        nvramAckPriorityPower(messageArgument);
        return kIOReturnSuccess;
    case kIOMessageSystemWillSleep:
    case kIOMessageSystemWillPowerOff:
    case kIOMessageSystemWillRestart: {
        const bool isShutdown =
            (messageType == kIOMessageSystemWillPowerOff ||
             messageType == kIOMessageSystemWillRestart);
        if (__atomic_load_n(&gStatNvmeReady, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(&gHydrating, __ATOMIC_ACQUIRE) == 0u) {
            const uint64_t genBefore = __atomic_load_n(&gStatGen, __ATOMIC_ACQUIRE);
            const uint64_t shutBefore = __atomic_load_n(&gStatShutdownSyncs, __ATOMIC_ACQUIRE);
            // Pull any rate-limited in-memory dirty IODTNVRAM entries (such as FindMyMacd's
            // 40A0DDD2-...:fmm-mobileme-token) into X1ENVRAM before NVMe sleeps/powers off.
            // Lock order remains strictly one-way: IODTNVRAM -> gPersistLock -> gStateLock / io_lock_.
            (void)PESyncNVRAM();
            // Backstop: flush any remaining dirty gBankBuf (e.g. write() without sync() or prior EBUSY).
            flushNvramToNvme(isShutdown ? x1e_nvram::SyncTrigger::kShutdown
                                        : x1e_nvram::SyncTrigger::kSleep);
            if (isShutdown &&
                __atomic_load_n(&gStatGen, __ATOMIC_ACQUIRE) > genBefore &&
                __atomic_load_n(&gStatShutdownSyncs, __ATOMIC_ACQUIRE) == shutBefore &&
                gPersistLock && gStateLock) {
                IOLockLock(gPersistLock);
                gPersist.noteShutdownSync();
                IOLockLock(gStateLock);
                const uint64_t latestSeq = gDirtySeq;
                const uint32_t curBytes = gBankLen;
                IOLockUnlock(gStateLock);
                publishAtomicStatsLocked(latestSeq, curBytes);
                IOLockUnlock(gPersistLock);
            }
        }
        nvramAckPriorityPower(messageArgument);
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnSuccess;
    }
}

} // namespace

static int x1eNvramStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) {
        return EPERM;
    }
    constexpr size_t kStatsBufCap = 832u;
    char *buf = static_cast<char *>(IOMallocData(kStatsBufCap));
    if (!buf) {
        return ENOMEM;
    }
    memset(buf, 0, kStatsBufCap);
    int n = snprintf(buf, kStatsBufCap,
             "persist=%u nvme_ready=%u loaded=%u active_slot=%d gen=%llu bytes=%u writes=%llu flushes=%llu sleep_syncs=%llu dirty=%u last_err=%d shutdown_syncs=%llu hydrate_fail=%u hydrate_reload=%u hydrate_exist=%u rej_keys=",
             __atomic_load_n(&gStatPersist, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatNvmeReady, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatLoaded, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatActiveSlot, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gStatGen, __ATOMIC_ACQUIRE)),
             __atomic_load_n(&gStatBytes, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gStatWrites, __ATOMIC_ACQUIRE)),
             static_cast<unsigned long long>(__atomic_load_n(&gStatFlushes, __ATOMIC_ACQUIRE)),
             static_cast<unsigned long long>(__atomic_load_n(&gStatSleepSyncs, __ATOMIC_ACQUIRE)),
             __atomic_load_n(&gStatDirty, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatLastErr, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gStatShutdownSyncs, __ATOMIC_ACQUIRE)),
             __atomic_load_n(&gStatHydrateFail, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatHydrateReload, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gStatHydrateExist, __ATOMIC_ACQUIRE));
    size_t pos = 0u;
    if (n > 0) {
        pos = (static_cast<size_t>(n) < kStatsBufCap) ? static_cast<size_t>(n) : (kStatsBufCap - 1u);
    }
    if (pos + 2u < kStatsBufCap) {
        const size_t avail = kStatsBufCap - pos - 2u; // leave room for '\n' + '\0'
        if (gStateLock) {
            IOLockLock(gStateLock);
            const size_t rLen = strlen(gStatRejKeysCsv);
            const size_t copyLen = (rLen < avail) ? rLen : avail;
            memcpy(buf + pos, gStatRejKeysCsv, copyLen);
            pos += copyLen;
            IOLockUnlock(gStateLock);
        } else {
            static const char kNone[] = "none";
            const size_t copyLen = (sizeof(kNone) - 1u < avail) ? (sizeof(kNone) - 1u) : avail;
            memcpy(buf + pos, kNone, copyLen);
            pos += copyLen;
        }
        buf[pos++] = '\n';
        buf[pos] = '\0';
    }
    const int rc = SYSCTL_OUT(req, buf, pos + 1u);
    IOFreeData(buf, kStatsBufCap);
    return rc;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_nvram_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, x1eNvramStatsSysctl, "A",
                  "X1E persistent IODTNVRAM backing store telemetry (read-only metadata)");

template <typename T>
struct X1eIsVoid {
    static constexpr bool value = false;
};

template <>
struct X1eIsVoid<void> {
    static constexpr bool value = true;
};

// Compatibility across XNU trees: older Darwin 25 XNU headers declare
// `virtual void sync(void)`, whereas macOS 27.3 SDK declares `virtual IOReturn sync(void)`.
using NvramSyncRet = decltype(static_cast<IONVRAMController *>(nullptr)->sync());

class X1ENVRAM : public IONVRAMController {
    OSDeclareDefaultStructors(X1ENVRAM)

    IONotifier *fPowerNotifier = nullptr;

    static void waitAndPublishNvram(void *arg, wait_result_t);
    void loadHydrateAndRegister(bool backendReady);

public:
    bool start(IOService *provider) override;
    void free() override;

    IOReturn select(uint32_t bank) override;
    IOReturn eraseBank(void) override;
    NvramSyncRet sync(void) override;
    IOReturn read(IOByteCount offset, UInt8 *buffer, IOByteCount length) override;
    IOReturn write(IOByteCount offset, UInt8 *buffer, IOByteCount length) override;
};

OSDefineMetaClassAndStructors(X1ENVRAM, IONVRAMController)

IOReturn X1ENVRAM::select(uint32_t bank)
{
    if (!gStateLock) {
        return kIOReturnNotReady;
    }
    if (bank >= kMaxLogicalBanks) {
        return kIOReturnBadArgument;
    }
    IOLockLock(gStateLock);
    gCurrentBank = bank;
    IOLockUnlock(gStateLock);
    return kIOReturnSuccess;
}

IOReturn X1ENVRAM::eraseBank(void)
{
    if (!gStateLock || !gBankBuf) {
        return kIOReturnNotReady;
    }
    if (__atomic_load_n(&gHydrating, __ATOMIC_ACQUIRE) != 0u) {
        return kIOReturnSuccess;
    }
    IOLockLock(gStateLock);
    // In 2-bank mode, erasing the inactive bank leaves gBankBuf (active bank) intact
    // until write() targets the newly selected bank; in 1-bank mode gCurrentBank==gActiveBank==0.
    if (gCurrentBank == gActiveBank) {
        memset(gBankBuf, 0xff, x1e_nvram::kMaxBankBytes);
    }
    IOLockUnlock(gStateLock);
    return kIOReturnSuccess;
}

IOReturn X1ENVRAM::read(IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
    if (!gStateLock || !gBankBuf) {
        return kIOReturnNotReady;
    }
    if (!buffer || offset > x1e_nvram::kMaxBankBytes ||
        length > x1e_nvram::kMaxBankBytes - offset) {
        return kIOReturnBadArgument;
    }
    IOLockLock(gStateLock);
    if (length > 0) {
        if (gCurrentBank == gActiveBank) {
            memcpy(buffer, gBankBuf + offset, length);
        } else {
            // Unpopulated peer bank reads as erased (0xFF) so findCurrentBank picks gActiveBank.
            memset(buffer, 0xff, length);
        }
    }
    IOLockUnlock(gStateLock);
    return kIOReturnSuccess;
}

IOReturn X1ENVRAM::write(IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
    if (!gStateLock || !gBankBuf) {
        return kIOReturnNotReady;
    }
    if (!buffer || offset > x1e_nvram::kMaxBankBytes ||
        length > x1e_nvram::kMaxBankBytes - offset) {
        return kIOReturnBadArgument;
    }
    if (__atomic_load_n(&gHydrating, __ATOMIC_ACQUIRE) != 0u) {
        return kIOReturnSuccess;
    }
    IOLockLock(gStateLock);
    if (length > 0) {
        if (gCurrentBank != gActiveBank) {
            memset(gBankBuf, 0xff, x1e_nvram::kMaxBankBytes);
            gBankLen = 0u;
            gActiveBank = gCurrentBank;
        }
        memcpy(gBankBuf + offset, buffer, length);
        const uint32_t endPos = static_cast<uint32_t>(offset + length);
        if (offset == 0 && length >= 32u) {
            gBankLen = endPos;
        } else if (endPos > gBankLen) {
            gBankLen = endPos;
        }
        ++gDirtySeq;
        if (__atomic_load_n(&gStatNvmeReady, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&gStatDirty, 1u, __ATOMIC_RELEASE);
        }
    }
    IOLockUnlock(gStateLock);
    return kIOReturnSuccess;
}

template <typename R>
static inline R nvramSyncSuccess()
{
    if constexpr (!X1eIsVoid<R>::value) {
        return static_cast<R>(kIOReturnSuccess);
    }
}

NvramSyncRet X1ENVRAM::sync(void)
{
    if (__atomic_load_n(&gHydrating, __ATOMIC_ACQUIRE) == 0u) {
        flushNvramToNvme(x1e_nvram::SyncTrigger::kNormal);
    }
    return nvramSyncSuccess<NvramSyncRet>();
}

void X1ENVRAM::loadHydrateAndRegister(bool backendReady)
{
    bool persistActive = false;
    bool restored = false;
    bool validChrp = false;
    uint32_t loadedBytes = 0;
    x1e_nvram::SlotStatus st[x1e_nvram::kSlotCount] = {
        x1e_nvram::SlotStatus::kBadMagic,
        x1e_nvram::SlotStatus::kBadMagic,
    };

    if (backendReady) {
        uint8_t *loadedBank = static_cast<uint8_t *>(IOMallocData(x1e_nvram::kMaxBankBytes));

        IOLockLock(gPersistLock);
        x1e_nvram::SlotIoOps ioOps{};
        ioOps.readSlot = &nvramReadSlot;
        ioOps.writeSlot = &nvramWriteSlot;
        gPersist.setIo(ioOps);

        if (loadedBank) {
            restored = gPersist.loadBestSlot(loadedBank, x1e_nvram::kMaxBankBytes, loadedBytes, st);
        }
        persistActive = gPersist.isNvmeReady();

        if (restored && loadedBank && x1e_nvram::validateChrpBankHeader(loadedBank, loadedBytes)) {
            validChrp = true;
            IOLockLock(gStateLock);
            memcpy(gBankBuf, loadedBank, loadedBytes);
            gBankLen = loadedBytes;
            gCurrentBank = 0u;
            gActiveBank = 0u;
            IOLockUnlock(gStateLock);
        }
        IOLockUnlock(gPersistLock);

        if (loadedBank) {
            x1e_ean::secureZero(loadedBank, x1e_nvram::kMaxBankBytes);
            IOFreeData(loadedBank, x1e_nvram::kMaxBankBytes);
        }
    }

    // Release gPersistLock BEFORE calling IONVRAMController::registerService() so lock order
    // remains strictly one-way: IODTNVRAM::_controllerLock -> gStateLock (RAM-only read()) /
    // _variableLock. Synchronously inside registerService(), 0054's IONVRAMCHRPHandler::setController()
    // reads the staged CHRP bank from gBankBuf via read() and natively merges missing variables
    // via XNU convertPropToObject() + setVariableInternal() under _variableLock.
    __atomic_store_n(&gHydrating, 1u, __ATOMIC_RELEASE);
    IONVRAMController::registerService();
    __atomic_store_n(&gHydrating, 0u, __ATOMIC_RELEASE);

    const uint32_t hydrateReloaded = readU32Prop(this, "X1ENvramReloaded");
    const uint32_t actualHydrated = readU32Prop(this, "X1ENvramHydrated");
    const uint32_t totalSkipped = readU32Prop(this, "X1ENvramHydrateSkipped");
    const uint32_t hydrateExistSkipped = readU32Prop(this, "X1ENvramHydrateExist");
    const uint32_t hydrateFailed = readU32Prop(this, "X1ENvramHydrateFailed");

    x1e_nvram::RejectedKeyLog *rejLog = static_cast<x1e_nvram::RejectedKeyLog *>(
        IOMallocData(sizeof(x1e_nvram::RejectedKeyLog)));
    if (rejLog) {
        readRejKeysProp(this, "X1ENvramHydrateRejKeys", *rejLog);
    }

    IOLockLock(gPersistLock);
    gPersist.noteHydrateCounts(
        actualHydrated,
        totalSkipped,
        hydrateFailed,
        hydrateReloaded,
        hydrateExistSkipped);
    IOLockLock(gStateLock);
    if (rejLog) {
        rejLog->formatCsv(gStatRejKeysCsv, sizeof(gStatRejKeysCsv));
    } else {
        memcpy(gStatRejKeysCsv, "none", 5u);
    }
    const uint64_t curSeq = gDirtySeq;
    const uint32_t curBytes = gBankLen;
    IOLockUnlock(gStateLock);
    publishAtomicStatsLocked(curSeq, curBytes);

    const int32_t activeSlot = gPersist.activeSlot();
    const uint64_t gen = gPersist.generation();
    IOLockUnlock(gPersistLock);

    if (rejLog) {
        x1e_ean::secureZero(rejLog, sizeof(x1e_nvram::RejectedKeyLog));
        IOFreeData(rejLog, sizeof(x1e_nvram::RejectedKeyLog));
    }

    if (persistActive) {
        if (X1EPlatformShared *shared = x1ePlatformShared()) {
            __atomic_store_n(&shared->nvramPreSleepSyncFn, &nvramPreSleepSyncBridge, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->nvramPostWakeSyncFn, &nvramPostWakeSyncBridge, __ATOMIC_RELEASE);
        }
        if (!fPowerNotifier) {
            fPowerNotifier = registerPrioritySleepWakeInterest(nvramPriorityPowerInterest, this, nullptr);
        }
    }

    if (backendReady) {
        IOLog("[x1e-nvram] persistent load done: restored=%u valid_chrp=%u nvme_ready=%u active_slot=%d gen=%llu bytes=%u reload=%u hydrated=%u skipped=%u hydrate_exist=%u hydrate_fail=%u slot_st=(%d,%d)\n",
              restored ? 1u : 0u,
              validChrp ? 1u : 0u,
              persistActive ? 1u : 0u,
              activeSlot,
              static_cast<unsigned long long>(gen),
              curBytes,
              hydrateReloaded,
              actualHydrated,
              totalSkipped,
              hydrateExistSkipped,
              hydrateFailed,
              static_cast<int>(st[0]),
              static_cast<int>(st[1]));
    }
    IOLog("[x1e-nvram] IONVRAMController registered (%s, shutdown_hook=%u)\n",
          persistActive ? "iSC A/B persistent NVRAM" : "in-memory fallback NVRAM",
          fPowerNotifier ? 1u : 0u);
}

void X1ENVRAM::waitAndPublishNvram(void *arg, wait_result_t)
{
    X1ENVRAM *self = static_cast<X1ENVRAM *>(arg);
    constexpr uint32_t kPollStepMs = 5u;
    constexpr uint32_t kMaxWaitMs = 5000u;
    bool ready = isNvramBackendReady();
    for (uint32_t waited = 0; !ready && waited < kMaxWaitMs; waited += kPollStepMs) {
        IOSleep(kPollStepMs);
        ready = isNvramBackendReady();
    }
    if (!ready) {
        IOLog("[x1e-nvram] backend wait timed out after %u ms (nvme/corecrypto); falling back to in-memory NVRAM\n",
              kMaxWaitMs);
    }
    self->loadHydrateAndRegister(ready);
    self->release();
    thread_terminate(current_thread());
}

bool X1ENVRAM::start(IOService *provider)
{
    if (!IONVRAMController::start(provider)) {
        return false;
    }

    gStateLock = IOLockAlloc();
    gPersistLock = IOLockAlloc();
    gBankBuf = static_cast<uint8_t *>(IOMallocData(x1e_nvram::kMaxBankBytes));
    if (!gStateLock || !gPersistLock || !gBankBuf) {
        return false;
    }
    seedInitialBankFromChosen();

    uint32_t persistArg = 1u;
    (void)PE_parse_boot_argn("x1e-nvram-persist", &persistArg, sizeof(persistArg));
    const bool persistEnabled = (persistArg != 0u);

    if (persistEnabled) {
        gSlotBuf = static_cast<uint8_t *>(IOMallocData(x1e_nvram::kSlotBytes));
        gPlainBuf = static_cast<uint8_t *>(IOMallocData(x1e_nvram::kMaxBankBytes));
        if (!gSlotBuf || !gPlainBuf) {
            IOLog("[x1e-nvram] persist buffer allocation failed; falling back to in-memory NVRAM\n");
            if (gSlotBuf) { IOFreeData(gSlotBuf, x1e_nvram::kSlotBytes); gSlotBuf = nullptr; }
            if (gPlainBuf) { IOFreeData(gPlainBuf, x1e_nvram::kMaxBankBytes); gPlainBuf = nullptr; }
        }
    }

    const bool usePersist = persistEnabled && gSlotBuf && gPlainBuf;
    x1e_nvram::DerivedKeys keys;
    const uint32_t bindingMask = usePersist ? deriveNvramKeysFromDT(keys) : 0u;
    x1e_nvram::CryptoOps cryptoOps{};
    cryptoOps.aes256Ctr = &nvramAes256Ctr;
    cryptoOps.randomBytes = &nvramRandomBytes;
    x1e_nvram::SlotIoOps emptyIo{};
    gPersist.init(keys, cryptoOps, emptyIo, gSlotBuf, gPlainBuf, usePersist);
    x1e_ean::secureZero(&keys, sizeof(keys));

    if (!gSysctlRegistered) {
        sysctl_register_oid(&sysctl__debug_x1e_nvram_stats);
        gSysctlRegistered = true;
    }

    if (!usePersist) {
        IOLog("[x1e-nvram] persistence disabled (boot-arg x1e-nvram-persist=%u); registering in-memory NVRAM\n",
              persistArg);
        loadHydrateAndRegister(false);
        return true;
    }

    IOLog("[x1e-nvram] KDF initialized (binding_mask=0x%x)\n", bindingMask);

    // Non-blocking IOKit start contract: never IOSleep() on the matching thread.
    if (isNvramBackendReady()) {
        loadHydrateAndRegister(true);
    } else {
        thread_t thread;
        retain();
        if (kernel_thread_start(&X1ENVRAM::waitAndPublishNvram, this, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
        } else {
            release();
            IOLog("[x1e-nvram] waitAndPublishNvram thread spawn failed; falling back to in-memory NVRAM\n");
            loadHydrateAndRegister(false);
        }
    }
    return true;
}

void X1ENVRAM::free()
{
    if (fPowerNotifier) {
        fPowerNotifier->remove();
        fPowerNotifier = nullptr;
    }
    if (X1EPlatformShared *shared = x1ePlatformShared()) {
        __atomic_store_n(&shared->nvramPreSleepSyncFn, nullptr, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->nvramPostWakeSyncFn, nullptr, __ATOMIC_RELEASE);
    }
    if (gSysctlRegistered) {
        sysctl_unregister_oid(&sysctl__debug_x1e_nvram_stats);
        gSysctlRegistered = false;
    }
    x1e_ean::secureZero(gStatRejKeysCsv, sizeof(gStatRejKeysCsv));
    gPersist.scrubKeys();
    if (gBankBuf) {
        x1e_ean::secureZero(gBankBuf, x1e_nvram::kMaxBankBytes);
        IOFreeData(gBankBuf, x1e_nvram::kMaxBankBytes);
        gBankBuf = nullptr;
    }
    if (gSlotBuf) {
        x1e_ean::secureZero(gSlotBuf, x1e_nvram::kSlotBytes);
        IOFreeData(gSlotBuf, x1e_nvram::kSlotBytes);
        gSlotBuf = nullptr;
    }
    if (gPlainBuf) {
        x1e_ean::secureZero(gPlainBuf, x1e_nvram::kMaxBankBytes);
        IOFreeData(gPlainBuf, x1e_nvram::kMaxBankBytes);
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
    IONVRAMController::free();
}
