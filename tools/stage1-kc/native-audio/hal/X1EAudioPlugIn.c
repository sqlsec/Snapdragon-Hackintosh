/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioPlugIn.c — macOS CoreAudio AudioServerPlugIn for Lenovo Yoga Slim 7x
 * (Snapdragon X Elite X1E80100 AudioReach: 4x WSA884x speakers + VA DMIC0/1).
 *
 * Adapted from UniXNU-sheng (hal/ShengAudioPlugIn.c, BSD-2-Clause-Patent).
 * Communicates with the in-kernel X1EAudio IOService via shared memory rings
 * defined in ../X1EAudioAbi.h.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "../X1EAudioAbi.h"

#ifndef X1E_AUDIO_HAL_TEST
#define HAL_IO_NOTIFY_PORT_CREATE(port)                          IONotificationPortCreate((port))
#define HAL_IO_NOTIFY_PORT_SET_QUEUE(np, q)                      IONotificationPortSetDispatchQueue((np), (q))
#define HAL_IO_NOTIFY_PORT_DESTROY(np)                           IONotificationPortDestroy((np))
#define HAL_IO_SERVICE_MATCHING(name)                            IOServiceMatching((name))
#define HAL_IO_ADD_MATCHING_NOTIFICATION(np, t, d, cb, rc, it)   IOServiceAddMatchingNotification((np), (t), (d), (cb), (rc), (it))
#define HAL_IO_ITERATOR_NEXT(it)                                 IOIteratorNext((it))
#define HAL_IO_OBJECT_RETAIN(obj)                                IOObjectRetain((obj))
#define HAL_IO_OBJECT_RELEASE(obj)                               IOObjectRelease((obj))
#define HAL_IO_OBJECT_IS_EQUAL(a, b)                             IOObjectIsEqualTo((a), (b))
#define HAL_IO_SERVICE_OPEN(svc, task, type, conn)               IOServiceOpen((svc), (task), (type), (conn))
#define HAL_IO_SERVICE_CLOSE(conn)                               IOServiceClose((conn))
#define HAL_IO_CONNECT_MAP_MEMORY64(c, t, task, addr, sz, opt)   IOConnectMapMemory64((c), (t), (task), (addr), (sz), (opt))
#define HAL_IO_CONNECT_UNMAP_MEMORY64(c, t, task, addr)          IOConnectUnmapMemory64((c), (t), (task), (addr))
#define HAL_IO_CONNECT_CALL_SCALAR(c, sel)                       IOConnectCallScalarMethod((c), (sel), NULL, 0, NULL, NULL)
#endif

enum {
    kPlugIn    = kAudioObjectPlugInObject,
    kDevice    = 2,
    kOutStream = 3,
    kInStream  = 4,
    kOutVolume = 5,
    kOutMute   = 6,
    kInVolume  = 7,
    kInMute    = 8,
};

#define kPlugInBundleID "com.x1e.audio.hal"
#define kDeviceUID      "X1EAudioDevice-YogaSlim7x"
#define kModelUID       "X1EAudioModel-X1E80100"

static const Float64 kRate       = X1E_AUDIO_RATE;
static const UInt32  kZeroPeriod = X1E_AUDIO_RING_FRAMES;
static const Float32 kMinDb      = -48.0f;

static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t          gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint              gRefs = 1;
static atomic_bool              gOnline = false;
static atomic_uint              gIoInFlight = 0;

static Boolean               gInitialized   = false;
static IONotificationPortRef gNotifyPort    = NULL;
static dispatch_queue_t      gNotifyQueue   = NULL;
static io_iterator_t         gPublishIter   = IO_OBJECT_NULL;
static io_iterator_t         gTerminateIter = IO_OBJECT_NULL;

static io_service_t      gService     = IO_OBJECT_NULL;
static io_connect_t      gConnect     = 0;
static mach_vm_address_t gControlAddr = 0;
static mach_vm_address_t gOutAddr     = 0;
static mach_vm_address_t gInAddr      = 0;
static X1EAudioControl  *gControl     = NULL;
static int16_t          *gOut         = NULL;
static int16_t          *gIn          = NULL;

static atomic_uint     gIoUsers           = 0;
static atomic_uint     gLeadFrames        = 2u * X1E_AUDIO_PERIOD_FRAMES;
static _Atomic Float32 gVolume            = 0.50f; /* Conservative default output volume */
static atomic_bool     gMuted             = false;
static _Atomic Float32 gInVolume          = 1.00f; /* Unity gain (0 dB) by default */
static atomic_bool     gInMuted           = false;
static Float64         gHostTicksPerFrame = 0.0;
static _Atomic uint64_t gZeroOrigin       = 0;
static _Atomic uint64_t gZeroSeed         = 0;

/* ---- Kernel service connection & IOKit hotplug -------------------------- */

static inline bool isDeviceOnline(void) {
    return atomic_load_explicit(&gOnline, memory_order_acquire);
}

static inline bool enterIoSection(void) {
    atomic_fetch_add_explicit(&gIoInFlight, 1u, memory_order_seq_cst);
    if (!atomic_load_explicit(&gOnline, memory_order_seq_cst)) {
        atomic_fetch_sub_explicit(&gIoInFlight, 1u, memory_order_seq_cst);
        return false;
    }
    return true;
}

static inline void leaveIoSection(void) {
    atomic_fetch_sub_explicit(&gIoInFlight, 1u, memory_order_seq_cst);
}

static void ensureHostTimebase(void) {
    if (gHostTicksPerFrame <= 0.0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        gHostTicksPerFrame = (1e9 / kRate) * (Float64)tb.denom / (Float64)tb.numer;
    }
}

static int mapMemType(io_connect_t conn, uint32_t type, mach_vm_address_t *outAddr) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t    size = 0;
    kern_return_t kr = HAL_IO_CONNECT_MAP_MEMORY64(conn, type, mach_task_self(), &addr, &size, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || addr == 0) {
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: IOConnectMapMemory64(type=%u) failed kr=0x%x", type, kr);
        return -1;
    }
    *outAddr = addr;
    return 0;
}

static void unmapSharedMemoryLocked(io_connect_t conn,
                                    mach_vm_address_t ctlAddr,
                                    mach_vm_address_t outAddr,
                                    mach_vm_address_t inAddr) {
    if (!conn) return;
    if (inAddr)  (void)HAL_IO_CONNECT_UNMAP_MEMORY64(conn, X1EAudioMemoryInput,   mach_task_self(), inAddr);
    if (outAddr) (void)HAL_IO_CONNECT_UNMAP_MEMORY64(conn, X1EAudioMemoryOutput,  mach_task_self(), outAddr);
    if (ctlAddr) (void)HAL_IO_CONNECT_UNMAP_MEMORY64(conn, X1EAudioMemoryControl, mach_task_self(), ctlAddr);
}

/*
 * Connect to an announced X1EAudio IOService while holding gLock.
 * Returns:
 *   1 if transitioned offline -> online,
 *   0 if already connected (idempotent),
 *  -1 on error (no partial handles/mappings leaked).
 */
static int connectToServiceLocked(io_service_t svc) {
    if (atomic_load_explicit(&gOnline, memory_order_relaxed) || gControl != NULL) {
        return 0;
    }
    if (svc == IO_OBJECT_NULL) {
        return -1;
    }
    io_connect_t conn = 0;
    kern_return_t kr = HAL_IO_SERVICE_OPEN(svc, mach_task_self(), 0, &conn);
    if (kr != KERN_SUCCESS || !conn) {
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: IOServiceOpen failed kr=0x%x", kr);
        return -1;
    }
    mach_vm_address_t ctlAddr = 0, outAddr = 0, inAddr = 0;
    if (mapMemType(conn, X1EAudioMemoryControl, &ctlAddr) ||
        mapMemType(conn, X1EAudioMemoryOutput,  &outAddr) ||
        mapMemType(conn, X1EAudioMemoryInput,   &inAddr)) {
        unmapSharedMemoryLocked(conn, ctlAddr, outAddr, inAddr);
        (void)HAL_IO_SERVICE_CLOSE(conn);
        return -1;
    }
    X1EAudioControl *c = (X1EAudioControl *)(uintptr_t)ctlAddr;
    if (c->magic != X1E_AUDIO_MAGIC || c->version != X1E_AUDIO_VERSION) {
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: ABI mismatch magic=0x%x ver=%u", c->magic, c->version);
        unmapSharedMemoryLocked(conn, ctlAddr, outAddr, inAddr);
        (void)HAL_IO_SERVICE_CLOSE(conn);
        return -1;
    }

    (void)HAL_IO_OBJECT_RETAIN(svc);
    gService     = svc;
    gConnect     = conn;
    gControlAddr = ctlAddr;
    gOutAddr     = outAddr;
    gInAddr      = inAddr;
    gControl     = c;
    gOut         = (int16_t *)(uintptr_t)outAddr;
    gIn          = (int16_t *)(uintptr_t)inAddr;
    atomic_store_explicit(&gLeadFrames,
                          c->lead_frames ? c->lead_frames : (2u * X1E_AUDIO_PERIOD_FRAMES),
                          memory_order_relaxed);
    if (c->ticks_per_frame_q32) {
        gHostTicksPerFrame = (Float64)c->ticks_per_frame_q32 / 4294967296.0;
    }
    X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
    diag->loads += 1;
    diag->volume_milli = (uint32_t)(atomic_load_explicit(&gVolume, memory_order_relaxed) * 1000.0f);

    /* Publish online state only after all shared memory pointers and metadata are ready. */
    atomic_store_explicit(&gOnline, true, memory_order_seq_cst);
    os_log(OS_LOG_DEFAULT, "X1EAudioHAL: connected to X1EAudio (rate=%u out=%u in=%u state=0x%x tpf=%.3f)",
           c->rate, c->out_channels, c->in_channels, c->state, gHostTicksPerFrame);
    return 1;
}

/*
 * Disconnect from the kernel audio service while holding gLock.
 * Waits for lock-free RT IO callbacks to drain before unmapping shared memory.
 * Returns true if transitioned online -> offline.
 */
static bool disconnectServiceLocked(void) {
    const bool wasOnline = atomic_exchange_explicit(&gOnline, false, memory_order_seq_cst);
    while (atomic_load_explicit(&gIoInFlight, memory_order_seq_cst) != 0u) {
        sched_yield();
    }
    atomic_store_explicit(&gIoUsers, 0u, memory_order_release);
    if (gConnect) {
        unmapSharedMemoryLocked(gConnect, gControlAddr, gOutAddr, gInAddr);
        (void)HAL_IO_SERVICE_CLOSE(gConnect);
        gConnect = 0;
    }
    gControlAddr = 0;
    gOutAddr     = 0;
    gInAddr      = 0;
    gControl     = NULL;
    gOut         = NULL;
    gIn          = NULL;
    atomic_store_explicit(&gLeadFrames, 2u * X1E_AUDIO_PERIOD_FRAMES, memory_order_relaxed);
    if (gService != IO_OBJECT_NULL) {
        (void)HAL_IO_OBJECT_RELEASE(gService);
        gService = IO_OBJECT_NULL;
    }
    if (wasOnline) {
        os_log(OS_LOG_DEFAULT, "X1EAudioHAL: disconnected from X1EAudio");
    }
    return wasOnline;
}

static void notifyDeviceListChanged(AudioServerPlugInHostRef host) {
    if (!host || !host->PropertiesChanged) return;
    static const AudioObjectPropertyAddress addrs[2] = {
        {
            kAudioPlugInPropertyDeviceList,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        },
        {
            kAudioObjectPropertyOwnedObjects,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        }
    };
    host->PropertiesChanged(host, kAudioObjectPlugInObject, 2, addrs);
}

static void drainPublishIterator(io_iterator_t iter, bool allowNotify) {
    bool becameOnline = false;
    AudioServerPlugInHostRef hostToNotify = NULL;
    io_service_t svc;
    while ((svc = HAL_IO_ITERATOR_NEXT(iter)) != IO_OBJECT_NULL) {
        pthread_mutex_lock(&gLock);
        if (gInitialized && !atomic_load_explicit(&gOnline, memory_order_relaxed)) {
            if (connectToServiceLocked(svc) == 1) {
                becameOnline = true;
                hostToNotify = gHost;
            }
        }
        pthread_mutex_unlock(&gLock);
        (void)HAL_IO_OBJECT_RELEASE(svc);
    }
    if (allowNotify && becameOnline) {
        notifyDeviceListChanged(hostToNotify);
    }
}

static void drainTerminateIterator(io_iterator_t iter, bool allowNotify) {
    bool becameOffline = false;
    AudioServerPlugInHostRef hostToNotify = NULL;
    io_service_t svc;
    while ((svc = HAL_IO_ITERATOR_NEXT(iter)) != IO_OBJECT_NULL) {
        pthread_mutex_lock(&gLock);
        if (gService != IO_OBJECT_NULL && HAL_IO_OBJECT_IS_EQUAL(svc, gService)) {
            if (disconnectServiceLocked()) {
                becameOffline = true;
                hostToNotify = gHost;
            }
        }
        pthread_mutex_unlock(&gLock);
        (void)HAL_IO_OBJECT_RELEASE(svc);
    }
    if (allowNotify && becameOffline) {
        notifyDeviceListChanged(hostToNotify);
    }
}

static void onServicePublished(void *refcon, io_iterator_t iterator) {
    (void)refcon;
    drainPublishIterator(iterator, true);
}

static void onServiceTerminated(void *refcon, io_iterator_t iterator) {
    (void)refcon;
    drainTerminateIterator(iterator, true);
}

static void noopSync(void *ctx) {
    (void)ctx;
}

typedef struct {
    io_iterator_t termIter;
    io_iterator_t pubIter;
} InitialDrainCtx;

static void initialDrainOnQueue(void *ctx) {
    InitialDrainCtx *d = (InitialDrainCtx *)ctx;
    drainTerminateIterator(d->termIter, false);
    drainPublishIterator(d->pubIter, false);
}

static void teardownPlugIn(void) {
    IONotificationPortRef port     = NULL;
    dispatch_queue_t      queue    = NULL;
    io_iterator_t         pubIter  = IO_OBJECT_NULL;
    io_iterator_t         termIter = IO_OBJECT_NULL;

    pthread_mutex_lock(&gLock);
    gInitialized   = false;
    gHost          = NULL;
    port           = gNotifyPort;    gNotifyPort    = NULL;
    queue          = gNotifyQueue;   gNotifyQueue   = NULL;
    pubIter        = gPublishIter;   gPublishIter   = IO_OBJECT_NULL;
    termIter       = gTerminateIter; gTerminateIter = IO_OBJECT_NULL;
    pthread_mutex_unlock(&gLock);

    /* Destroy notification port before draining queue so no new callbacks can be enqueued. */
    if (port) {
        HAL_IO_NOTIFY_PORT_DESTROY(port);
    }
    if (queue) {
        dispatch_sync_f(queue, NULL, noopSync);
    }
    if (pubIter != IO_OBJECT_NULL) {
        (void)HAL_IO_OBJECT_RELEASE(pubIter);
    }
    if (termIter != IO_OBJECT_NULL) {
        (void)HAL_IO_OBJECT_RELEASE(termIter);
    }
    if (queue) {
        dispatch_release(queue);
    }

    pthread_mutex_lock(&gLock);
    (void)disconnectServiceLocked();
    pthread_mutex_unlock(&gLock);
}

static kern_return_t callSel(uint32_t selector) {
    return gConnect ? HAL_IO_CONNECT_CALL_SCALAR(gConnect, selector) : KERN_FAILURE;
}

/* ---- Helpers ------------------------------------------------------------ */

static AudioStreamBasicDescription makeFormat(UInt32 channels) {
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate       = kRate;
    f.mFormatID         = kAudioFormatLinearPCM;
    f.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket   = 4u * channels;
    f.mFramesPerPacket  = 1u;
    f.mBytesPerFrame    = 4u * channels;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel   = 32u;
    return f;
}

static UInt32 latencyFrames(void) {
    return atomic_load_explicit(&gLeadFrames, memory_order_relaxed);
}

static Float32 toDb(Float32 scalar) {
    const Float32 s = scalar < 0.0f ? 0.0f : (scalar > 1.0f ? 1.0f : scalar);
    const Float32 r = 1.0f - s;
    return kMinDb * r * r;
}

static Float32 toScalar(Float32 db) {
    if (db <= kMinDb) return 0.0f;
    if (db >= 0.0f)   return 1.0f;
    return 1.0f - sqrtf(db / kMinDb);
}

static Float32 outputGain(void) {
    const Float32 vol = atomic_load_explicit(&gVolume, memory_order_relaxed);
    if (atomic_load_explicit(&gMuted, memory_order_relaxed) || vol <= 0.0f) return 0.0f;
    return powf(10.0f, toDb(vol) / 20.0f);
}

static Float32 inputGain(void) {
    const Float32 vol = atomic_load_explicit(&gInVolume, memory_order_relaxed);
    if (atomic_load_explicit(&gInMuted, memory_order_relaxed) || vol <= 0.0f) return 0.0f;
    return powf(10.0f, toDb(vol) / 20.0f);
}

#define REPLY(type, value)                                                    \
    do {                                                                      \
        if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
        *(type *)outData = (value);                                           \
        *outDataSize = (UInt32)sizeof(type);                                  \
        return 0;                                                             \
    } while (0)

#define REPLY_STR(text) REPLY(CFStringRef, CFSTR(text))

/* ---- IUnknown ----------------------------------------------------------- */

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out);

static ULONG AddRef(void *self) {
    (void)self;
    return atomic_fetch_add(&gRefs, 1) + 1;
}

static ULONG Release(void *self) {
    (void)self;
    unsigned int cur = atomic_load_explicit(&gRefs, memory_order_acquire);
    while (cur > 0u) {
        if (atomic_compare_exchange_weak_explicit(&gRefs, &cur, cur - 1u,
                                                  memory_order_acq_rel, memory_order_acquire)) {
            if (cur == 1u) {
                teardownPlugIn();
            }
            return cur - 1u;
        }
    }
    return 0u;
}

/* ---- Plug-in lifecycle -------------------------------------------------- */

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    (void)d;
    ensureHostTimebase();

    pthread_mutex_lock(&gLock);
    if (gInitialized) {
        pthread_mutex_unlock(&gLock);
        return 0;
    }

    dispatch_queue_t queue = dispatch_queue_create("com.x1e.audio.hal.hotplug", DISPATCH_QUEUE_SERIAL);
    IONotificationPortRef port = queue ? HAL_IO_NOTIFY_PORT_CREATE(kIOMainPortDefault) : NULL;
    if (!queue || !port) {
        if (port) HAL_IO_NOTIFY_PORT_DESTROY(port);
        if (queue) dispatch_release(queue);
        pthread_mutex_unlock(&gLock);
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: Initialize failed to create IOKit notification port/queue");
        return kAudioHardwareUnspecifiedError;
    }

    HAL_IO_NOTIFY_PORT_SET_QUEUE(port, queue);

    io_iterator_t termIter = IO_OBJECT_NULL;
    io_iterator_t pubIter  = IO_OBJECT_NULL;
    CFMutableDictionaryRef termMatch = HAL_IO_SERVICE_MATCHING(X1E_AUDIO_CLASS);
    kern_return_t krTerm = termMatch
        ? HAL_IO_ADD_MATCHING_NOTIFICATION(port, kIOTerminatedNotification, termMatch,
                                           onServiceTerminated, NULL, &termIter)
        : KERN_FAILURE;
    CFMutableDictionaryRef pubMatch = (krTerm == KERN_SUCCESS) ? HAL_IO_SERVICE_MATCHING(X1E_AUDIO_CLASS) : NULL;
    kern_return_t krPub = pubMatch
        ? HAL_IO_ADD_MATCHING_NOTIFICATION(port, kIOFirstPublishNotification, pubMatch,
                                           onServicePublished, NULL, &pubIter)
        : KERN_FAILURE;

    if (krTerm != KERN_SUCCESS || krPub != KERN_SUCCESS) {
        HAL_IO_NOTIFY_PORT_DESTROY(port);
        dispatch_sync_f(queue, NULL, noopSync);
        if (pubIter != IO_OBJECT_NULL)  (void)HAL_IO_OBJECT_RELEASE(pubIter);
        if (termIter != IO_OBJECT_NULL) (void)HAL_IO_OBJECT_RELEASE(termIter);
        dispatch_release(queue);
        pthread_mutex_unlock(&gLock);
        os_log_error(OS_LOG_DEFAULT, "X1EAudioHAL: IOServiceAddMatchingNotification failed (term=0x%x pub=0x%x)",
                     krTerm, krPub);
        return kAudioHardwareUnspecifiedError;
    }

    gHost          = host;
    gNotifyQueue   = queue;
    gNotifyPort    = port;
    gTerminateIter = termIter;
    gPublishIter   = pubIter;
    gInitialized   = true;
    pthread_mutex_unlock(&gLock);

    /*
     * Synchronously drain both initial iterators on the serial hotplug queue:
     * - Arms both notifications so subsequent async callbacks fire in order.
     * - If X1EAudio is already published, connects immediately before Initialize returns.
     */
    InitialDrainCtx drainCtx = { termIter, pubIter };
    dispatch_sync_f(queue, &drainCtx, initialDrainOnQueue);

    os_log(OS_LOG_DEFAULT, "X1EAudioHAL: Initialize done (service %{public}s)",
           isDeviceOnline() ? "online" : "waiting for IOKit publish");
    return 0;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                             const AudioServerPlugInClientInfo *c, AudioObjectID *o) {
    (void)d; (void)desc; (void)c; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o) {
    (void)d; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c;
    return 0;
}

static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                   const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c;
    return 0;
}

static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o,
                                                 UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o,
                                               UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

/* ---- Properties --------------------------------------------------------- */

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData);

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                    UInt32 *size) {
    UInt8  scratch[1024];
    UInt32 written = 0;
    OSStatus r = GetPropertyData(d, o, pid, a, qs, q, sizeof(scratch), &written, scratch);
    if (r == 0) *size = written;
    return r;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                           const AudioObjectPropertyAddress *a) {
    UInt32 size = 0;
    return GetPropertyDataSize(d, o, pid, a, 0, NULL, &size) == 0;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                   const AudioObjectPropertyAddress *a, Boolean *out) {
    *out = ((o == kOutVolume || o == kInVolume) &&
            (a->mSelector == kAudioLevelControlPropertyScalarValue ||
             a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           ((o == kOutMute || o == kInMute) && a->mSelector == kAudioBooleanControlPropertyValue) ||
           ((o == kOutStream || o == kInStream) &&
            (a->mSelector == kAudioStreamPropertyVirtualFormat ||
             a->mSelector == kAudioStreamPropertyPhysicalFormat ||
             a->mSelector == kAudioStreamPropertyIsActive)) ||
           (o == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 size, const void *data) {
    (void)d; (void)pid; (void)qs; (void)q;
    if ((o == kOutVolume || o == kInVolume) && size >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)data;
        if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            v = toScalar(v);
        } else if (a->mSelector != kAudioLevelControlPropertyScalarValue) {
            return kAudioHardwareUnknownPropertyError;
        }
        const Float32 clamped = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        pthread_mutex_lock(&gLock);
        _Atomic Float32 *slot = (o == kOutVolume) ? &gVolume : &gInVolume;
        const Float32 prev = atomic_load_explicit(slot, memory_order_relaxed);
        const Boolean changedVal = (clamped != prev);
        atomic_store_explicit(slot, clamped, memory_order_relaxed);
        if (o == kOutVolume && gControl) {
            X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
            diag->volume_milli = (uint32_t)(clamped * 1000.0f);
            diag->volume_sets += 1;
        }
        AudioServerPlugInHostRef host = gHost;
        pthread_mutex_unlock(&gLock);
        if (changedVal && host && host->PropertiesChanged) {
            AudioObjectPropertyAddress changed[2] = {
                {kAudioLevelControlPropertyScalarValue,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}
            };
            host->PropertiesChanged(host, o, 2, changed);
        }
        return 0;
    }
    if ((o == kOutMute || o == kInMute) && a->mSelector == kAudioBooleanControlPropertyValue && size >= sizeof(UInt32)) {
        const bool newMuted = (*(const UInt32 *)data) != 0;
        pthread_mutex_lock(&gLock);
        atomic_bool *slot = (o == kOutMute) ? &gMuted : &gInMuted;
        const bool prevMuted = atomic_exchange_explicit(slot, newMuted, memory_order_relaxed);
        const Boolean changedVal = (newMuted != prevMuted);
        AudioServerPlugInHostRef host = gHost;
        pthread_mutex_unlock(&gLock);
        if (changedVal && host && host->PropertiesChanged) {
            AudioObjectPropertyAddress changed = {
                kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
            };
            host->PropertiesChanged(host, o, 1, &changed);
        }
        return 0;
    }
    if ((o == kOutStream || o == kInStream) &&
        (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)data;
        const UInt32 expectCh = (o == kOutStream) ? X1E_AUDIO_OUT_CHANNELS : X1E_AUDIO_IN_CHANNELS;
        return (size >= sizeof(*f) && f->mSampleRate == kRate && f->mChannelsPerFrame == expectCh)
                   ? 0
                   : kAudioDeviceUnsupportedFormatError;
    }
    if ((o == kOutStream || o == kInStream) && a->mSelector == kAudioStreamPropertyIsActive) {
        return size >= sizeof(UInt32) ? 0 : kAudioHardwareBadPropertySizeError;
    }
    if (o == kDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        return (size >= sizeof(Float64) && *(const Float64 *)data == kRate) ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static UInt32 ownedObjects(AudioObjectID o, AudioObjectPropertyScope scope, AudioObjectID *list) {
    UInt32 n = 0;
    if (o == kPlugIn) {
        if (isDeviceOnline()) list[n++] = kDevice;
    } else if (o == kDevice) {
        if (scope != kAudioObjectPropertyScopeInput)  list[n++] = kOutStream;
        if (scope != kAudioObjectPropertyScopeOutput) list[n++] = kInStream;
        if (scope != kAudioObjectPropertyScopeInput) {
            list[n++] = kOutVolume;
            list[n++] = kOutMute;
        }
        if (scope != kAudioObjectPropertyScopeOutput) {
            list[n++] = kInVolume;
            list[n++] = kInMute;
        }
    }
    return n;
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)d; (void)pid;
    const AudioObjectPropertySelector s = a->mSelector;

    if (o <= kInMute &&
        (s == kAudioObjectPropertyCustomPropertyInfoList ||
         (o == kPlugIn && (s == kAudioPlugInPropertyBoxList || s == kAudioPlugInPropertyClockDeviceList)))) {
        *outDataSize = 0;
        return 0;
    }

    switch (o) {
    case kPlugIn:
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer:     REPLY_STR("X1E AudioReach");
        case kAudioPlugInPropertyResourceBundle:   REPLY_STR("");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            if (!isDeviceOnline()) {
                *outDataSize = 0;
                return 0;
            }
            if (inDataSize < sizeof(AudioObjectID)) { *outDataSize = 0; return 0; }
            ((AudioObjectID *)outData)[0] = kDevice;
            *outDataSize = (UInt32)sizeof(AudioObjectID);
            return 0;
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = (qs >= sizeof(CFStringRef) && q) ? *(const CFStringRef *)q : NULL;
            REPLY(AudioObjectID,
                  (isDeviceOnline() && uid && CFStringCompare(uid, CFSTR(kDeviceUID), 0) == kCFCompareEqualTo)
                      ? kDevice : kAudioObjectUnknown);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }

    case kDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass:                  REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:                      REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner:                      REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName:                       REPLY_STR("Yoga Slim 7x Audio");
        case kAudioObjectPropertyManufacturer:               REPLY_STR("Qualcomm AudioReach");
        case kAudioDevicePropertyDeviceUID:                  REPLY_STR(kDeviceUID);
        case kAudioDevicePropertyModelUID:                   REPLY_STR(kModelUID);
        case kAudioObjectPropertyModelName:                  REPLY_STR("Yoga Slim 7x Built-in Audio");
        case kAudioObjectPropertySerialNumber:               REPLY_STR("X1E80100-01");
        case kAudioObjectPropertyFirmwareVersion:            REPLY_STR("1.0");
        case kAudioObjectPropertyIdentify:                   REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName:                REPLY_STR("");
        case kAudioDevicePropertyTransportType:              REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices:             REPLY(AudioObjectID, kDevice);
        case kAudioDevicePropertyClockDomain:                REPLY(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive:              REPLY(UInt32, isDeviceOnline() ? 1u : 0u);
        case kAudioDevicePropertyDeviceIsRunning:            REPLY(UInt32, atomic_load_explicit(&gIoUsers, memory_order_acquire) > 0u ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:   REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 1);
        case kAudioDevicePropertyLatency:                    REPLY(UInt32, latencyFrames());
        case kAudioDevicePropertySafetyOffset:               REPLY(UInt32, latencyFrames() + 2u * X1E_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertyNominalSampleRate:          REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = {kRate, kRate};
            REPLY(AudioValueRange, r);
        }
        case kAudioDevicePropertyIsHidden:                   REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod:        REPLY(UInt32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable:              REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm:             REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2u * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1u;
            ((UInt32 *)outData)[1] = 2u;
            *outDataSize = (UInt32)(2u * sizeof(UInt32));
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 ch = (a->mScope == kAudioObjectPropertyScopeInput)
                                  ? X1E_AUDIO_IN_CHANNELS : X1E_AUDIO_OUT_CHANNELS;
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                          ch * sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = ch;
            l->mChannelDescriptions[0].mChannelLabel = (ch == 1u) ? kAudioChannelLabel_Mono : kAudioChannelLabel_Left;
            if (ch >= 2u) l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList: {
            AudioObjectID list[6];
            UInt32 n = ownedObjects(kDevice, a->mScope, list), out = 0;
            for (UInt32 i = 0; i < n; ++i) {
                const Boolean isCtrl = (list[i] == kOutVolume || list[i] == kOutMute || list[i] == kInVolume || list[i] == kInMute);
                if (s == kAudioDevicePropertyStreams && isCtrl) continue;
                if (s == kAudioObjectPropertyControlList && !isCtrl) continue;
                if ((out + 1u) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UInt32)sizeof(AudioObjectID);
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }

    case kOutStream:
    case kInStream: {
        const UInt32 ch = (o == kOutStream) ? X1E_AUDIO_OUT_CHANNELS : X1E_AUDIO_IN_CHANNELS;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyName:
            if (o == kOutStream) REPLY_STR("Yoga Slim 7x Speakers");
            REPLY_STR("Yoga Slim 7x Microphones");
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioStreamPropertyIsActive:         REPLY(UInt32, 1);
        case kAudioStreamPropertyDirection:        REPLY(UInt32, o == kInStream ? 1u : 0u);
        case kAudioStreamPropertyTerminalType:
            REPLY(UInt32, o == kOutStream ? kAudioStreamTerminalTypeSpeaker : kAudioStreamTerminalTypeMicrophone);
        case kAudioStreamPropertyStartingChannel:  REPLY(UInt32, 1);
        case kAudioStreamPropertyLatency:          REPLY(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:   REPLY(AudioStreamBasicDescription, makeFormat(ch));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r = {makeFormat(ch), {kRate, kRate}};
            REPLY(AudioStreamRangedDescription, r);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    case kOutVolume:
    case kInVolume: {
        const Float32 curVol = atomic_load_explicit((o == kOutVolume) ? &gVolume : &gInVolume, memory_order_relaxed);
        const AudioObjectPropertyScope cScope =
            (o == kOutVolume) ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioControlPropertyScope:           REPLY(AudioObjectPropertyScope, cScope);
        case kAudioControlPropertyElement:         REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue:  REPLY(Float32, curVol);
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(curVol));
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = {kMinDb, 0.0};
            REPLY(AudioValueRange, r);
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toDb(*(Float32 *)outData);
            *outDataSize = (UInt32)sizeof(Float32);
            return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toScalar(*(Float32 *)outData);
            *outDataSize = (UInt32)sizeof(Float32);
            return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    case kOutMute:
    case kInMute: {
        const bool curMuted = atomic_load_explicit((o == kOutMute) ? &gMuted : &gInMuted, memory_order_relaxed);
        const AudioObjectPropertyScope cScope =
            (o == kOutMute) ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioControlPropertyScope:           REPLY(AudioObjectPropertyScope, cScope);
        case kAudioControlPropertyElement:         REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue:    REPLY(UInt32, curMuted ? 1u : 0u);
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    default:
        return kAudioHardwareBadObjectError;
    }
}

/* ---- IO lifecycle & realtime mix/capture -------------------------------- */

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    OSStatus r = 0;
    if (!isDeviceOnline() || !gControl) {
        r = kAudioHardwareNotRunningError;
    } else {
        const UInt32 users = atomic_load_explicit(&gIoUsers, memory_order_relaxed);
        if (users == 0u) {
            const uint32_t st = gControl->state;
            if (st & X1EAudioOutputReady) (void)callSel(X1EAudioStartOutput);
            if (st & X1EAudioInputReady)  (void)callSel(X1EAudioStartInput);
            const uint64_t host   = mach_absolute_time();
            const uint64_t anchor = gControl->out_anchor_host;
            const uint64_t origin = (host > anchor && gHostTicksPerFrame > 0.0)
                                        ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame)
                                        : 0ULL;
            atomic_store_explicit(&gZeroOrigin, origin, memory_order_relaxed);
            atomic_fetch_add_explicit(&gZeroSeed, 1ULL, memory_order_release);
        }
        atomic_store_explicit(&gIoUsers, users + 1u, memory_order_release);
    }
    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    if (o != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    const UInt32 users = atomic_load_explicit(&gIoUsers, memory_order_relaxed);
    if (users > 0u) {
        atomic_store_explicit(&gIoUsers, users - 1u, memory_order_release);
        if (users == 1u && gConnect) {
            (void)callSel(X1EAudioStopOutput);
            (void)callSel(X1EAudioStopInput);
        }
    }
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)d; (void)o; (void)client;
    if (!enterIoSection()) return kAudioHardwareNotRunningError;
    X1EAudioControl *ctl = gControl;
    const Float64 tpf = gHostTicksPerFrame;
    if (!ctl || tpf <= 0.0) {
        leaveIoSection();
        return kAudioHardwareNotRunningError;
    }
    const uint64_t anchor = ctl->out_anchor_host;
    const uint64_t now    = mach_absolute_time();
    const uint64_t zOrig  = atomic_load_explicit(&gZeroOrigin, memory_order_relaxed);
    const uint64_t zSeed  = atomic_load_explicit(&gZeroSeed, memory_order_acquire);
    const Float64  period = tpf * (Float64)kZeroPeriod;
    const uint64_t origin = anchor + (uint64_t)((Float64)zOrig * tpf);
    const uint64_t wraps  = (now > origin) ? (uint64_t)((Float64)(now - origin) / period) : 0ULL;
    *sampleTime = (Float64)(zOrig + wraps * (uint64_t)kZeroPeriod);
    *hostTime   = origin + (uint64_t)((Float64)wraps * period);
    *seed       = 1ULL + zSeed;
    leaveIoSection();
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                  UInt32 op, Boolean *will, Boolean *inPlace) {
    (void)d; (void)o; (void)client;
    *will    = (op == kAudioServerPlugInIOOperationWriteMix ||
                op == kAudioServerPlugInIOOperationReadInput);
    *inPlace = true;
    return 0;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

static inline int16_t floatToS16(Float32 v) {
    v *= 32767.0f;
    if (v >  32767.0f) return  32767;
    if (v < -32768.0f) return -32768;
    return (int16_t)v;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectID stream,
                              UInt32 client, UInt32 op, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo *info, void *mainBuf, void *secBuf) {
    (void)d; (void)o; (void)client; (void)secBuf;
    if (!mainBuf || !enterIoSection()) return 0;

    X1EAudioControl *ctl = gControl;
    int16_t *outRing = gOut;
    int16_t *inRing  = gIn;
    if (!ctl) {
        leaveIoSection();
        return 0;
    }

    X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)ctl + X1E_AUDIO_DIAG_OFFSET);
    if (op == kAudioServerPlugInIOOperationWriteMix && stream == kOutStream && outRing) {
        const Float32 *src = (const Float32 *)mainBuf;
        uint64_t t = (uint64_t)info->mOutputTime.mSampleTime;
        const Float32 g = outputGain();
        Float32 peak = 0.0f;
        for (UInt32 i = 0; i < frames; ++i, ++t) {
            const Float32 l = src[2u * i]      * g;
            const Float32 r = src[2u * i + 1u] * g;
            const Float32 al = fabsf(l), ar = fabsf(r);
            if (al > peak) peak = al;
            if (ar > peak) peak = ar;
            int16_t *dst = outRing + 2u * (t % X1E_AUDIO_RING_FRAMES);
            dst[0] = floatToS16((Float32)dst[0] / 32767.0f + l);
            dst[1] = floatToS16((Float32)dst[1] / 32767.0f + r);
        }
        const uint32_t pk = (uint32_t)(fminf(peak, 1.0f) * 32767.0f);
        if (pk > diag->mix_peak) diag->mix_peak = pk;
        diag->writes += 1;
        diag->frames_total += frames;
        if (t > ctl->out_written) ctl->out_written = t;
        ctl->out_written_host = mach_absolute_time();
    } else if (op == kAudioServerPlugInIOOperationReadInput && stream == kInStream && inRing) {
        Float32 *dst = (Float32 *)mainBuf;
        uint64_t t = (uint64_t)info->mInputTime.mSampleTime;
        const uint64_t written = ctl->in_written;
        const Float32 ig = inputGain();
        if (t + frames > written) diag->in_misses += 1;
        for (UInt32 i = 0; i < frames; ++i, ++t) {
            if (t < written) {
                const int16_t *src = inRing + 2u * (t % X1E_AUDIO_RING_FRAMES);
                dst[2u * i]      = ((Float32)src[0] / 32768.0f) * ig;
                dst[2u * i + 1u] = ((Float32)src[1] / 32768.0f) * ig;
            } else {
                dst[2u * i]      = 0.0f;
                dst[2u * i + 1u] = 0.0f;
            }
        }
    }
    leaveIoSection();
    return 0;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                               UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

/* ---- COM vtable & factory ----------------------------------------------- */

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out) {
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        AddRef(self);
        *out = &gInterfacePtr;
        r = S_OK;
    }
    CFRelease(requested);
    return r;
}

__attribute__((visibility("default")))
void *X1EAudio_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    ensureHostTimebase();
    unsigned int expected = 0u;
    (void)atomic_compare_exchange_strong_explicit(&gRefs, &expected, 1u,
                                                  memory_order_acq_rel, memory_order_acquire);
    return &gInterfacePtr;
}
