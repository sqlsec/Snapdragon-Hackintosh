/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host ASan/UBSan unit test for X1EAudioPlugIn.c IOKit dynamic hotplug state machine:
 *   1. Cold start without X1EAudio service (0 devices, StartIO fails, no false PropertiesChanged)
 *   2. Dynamic kIOFirstPublishNotification (connects, fires PropertiesChanged, re-entrant query OK, IO works)
 *   3. Duplicate kIOFirstPublishNotification (idempotent, no reconnect, no spurious PropertiesChanged, zero leaks)
 *   4. Dynamic kIOTerminatedNotification (drains active IO, unmaps/closes, fires PropertiesChanged, 0 devices)
 *   5. Duplicate kIOTerminatedNotification & stale terminate (idempotent no-op)
 *   6. Re-publish recovery (fresh service connects, fires PropertiesChanged, IO works again)
 *   7. Pre-existing service at Initialize() (connects synchronously with zero delay, no sync PropertiesChanged)
 *   8. Partial connect failure rollback (map failure & ABI magic mismatch leak zero handles/mappings)
 *   9. Concurrent RT IO thread + hot-unplug/re-publish stress under ASan (zero UAF / deadlock)
 *  10. Release -> refcount 0 teardown (zero leaked ports/iterators/services/connections/mappings)
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../X1EAudioAbi.h"

/* ---- Fake IOKit registry + notification port harness -------------------- */

enum {
    kFakePortMagic     = 0x504F5254u,
    kFakeIterPub       = 100u,
    kFakeIterTerm      = 101u,
    kFakeServiceBase   = 1000u,
    kFakeConnBase      = 2000u,
    kMaxQueueItems     = 32u,
    kMaxServices       = 32u,
};

typedef struct {
    io_service_t id;
    int          refCount;
    bool         alive;
    bool         badMagic;
    int          failMapType; /* -1 = none, else X1EAudioMemory* */
    bool         failOpen;
    uint8_t     *ctlBuf;
    int16_t     *outBuf;
    int16_t     *inBuf;
    uint32_t     openCount;
    uint32_t     closeCount;
    uint32_t     mappedMask;
    uint32_t     scalarCalls[4];
} FakeService;

typedef struct {
    io_iterator_t             id;
    int                       refCount;
    IOServiceMatchingCallback callback;
    void                     *refcon;
    io_service_t              queue[kMaxQueueItems];
    uint32_t                  head;
    uint32_t                  tail;
    bool                      armed;
} FakeIter;

typedef struct {
    uint32_t         magic;
    dispatch_queue_t queue;
    bool             destroyed;
} FakeNotifyPort;

static pthread_mutex_t gFakeLock = PTHREAD_MUTEX_INITIALIZER;
static FakeNotifyPort *gFakePort = NULL;
static FakeIter        gFakePubIter;
static FakeIter        gFakeTermIter;
static FakeService     gFakeServices[kMaxServices];
static uint32_t        gFakeServiceCount = 0;

static io_connect_t    gActiveConnId    = 0;
static FakeService    *gActiveConnSvc   = NULL;
static int             gLivePorts       = 0;
static int             gLiveIters       = 0;
static int             gLiveConns       = 0;
static int             gActiveMappings  = 0;
static int             gLiveServiceRefs = 0;

static FakeService *findServiceLocked(io_service_t id) {
    for (uint32_t i = 0; i < gFakeServiceCount; ++i) {
        if (gFakeServices[i].id == id) return &gFakeServices[i];
    }
    return NULL;
}

static FakeIter *findIterLocked(io_iterator_t id) {
    if (id == kFakeIterPub  && gFakePubIter.id  == kFakeIterPub)  return &gFakePubIter;
    if (id == kFakeIterTerm && gFakeTermIter.id == kFakeIterTerm) return &gFakeTermIter;
    return NULL;
}

static void fakeServiceFreeBuffers(FakeService *s) {
    free(s->ctlBuf); s->ctlBuf = NULL;
    free(s->outBuf); s->outBuf = NULL;
    free(s->inBuf);  s->inBuf  = NULL;
}

static void fakeResetAll(void) {
    pthread_mutex_lock(&gFakeLock);
    for (uint32_t i = 0; i < gFakeServiceCount; ++i) {
        fakeServiceFreeBuffers(&gFakeServices[i]);
    }
    memset(gFakeServices, 0, sizeof(gFakeServices));
    memset(&gFakePubIter, 0, sizeof(gFakePubIter));
    memset(&gFakeTermIter, 0, sizeof(gFakeTermIter));
    gFakeServiceCount = 0;
    gFakePort         = NULL;
    gActiveConnId     = 0;
    gActiveConnSvc    = NULL;
    gLivePorts        = 0;
    gLiveIters        = 0;
    gLiveConns        = 0;
    gActiveMappings   = 0;
    gLiveServiceRefs  = 0;
    pthread_mutex_unlock(&gFakeLock);
}

static FakeService *fakeCreateService(bool badMagic, int failMapType, bool failOpen) {
    pthread_mutex_lock(&gFakeLock);
    assert(gFakeServiceCount < kMaxServices);
    FakeService *s = &gFakeServices[gFakeServiceCount];
    memset(s, 0, sizeof(*s));
    s->id          = (io_service_t)(kFakeServiceBase + gFakeServiceCount + 1u);
    s->refCount    = 1; /* registry ref */
    s->alive       = true;
    s->badMagic    = badMagic;
    s->failMapType = failMapType;
    s->failOpen    = failOpen;
    s->ctlBuf      = (uint8_t *)calloc(1, 4096u);
    s->outBuf      = (int16_t *)calloc(X1E_AUDIO_RING_FRAMES * X1E_AUDIO_OUT_CHANNELS, sizeof(int16_t));
    s->inBuf       = (int16_t *)calloc(X1E_AUDIO_RING_FRAMES * X1E_AUDIO_IN_CHANNELS, sizeof(int16_t));
    assert(s->ctlBuf && s->outBuf && s->inBuf);

    X1EAudioControl *ctl = (X1EAudioControl *)s->ctlBuf;
    ctl->magic               = badMagic ? 0xDEADBEEFu : X1E_AUDIO_MAGIC;
    ctl->version             = X1E_AUDIO_VERSION;
    ctl->rate                = X1E_AUDIO_RATE;
    ctl->out_channels        = X1E_AUDIO_OUT_CHANNELS;
    ctl->in_channels         = X1E_AUDIO_IN_CHANNELS;
    ctl->period_frames       = X1E_AUDIO_PERIOD_FRAMES;
    ctl->ring_frames         = X1E_AUDIO_RING_FRAMES;
    ctl->lead_frames         = 12u * X1E_AUDIO_PERIOD_FRAMES;
    ctl->state               = X1EAudioOutputReady | X1EAudioInputReady;
    ctl->ticks_per_frame_q32 = (uint64_t)((24000000.0 / (double)X1E_AUDIO_RATE) * 4294967296.0);
    ctl->out_anchor_host     = 1000ULL;
    ctl->in_anchor_host      = 1000ULL;

    gFakeServiceCount++;
    pthread_mutex_unlock(&gFakeLock);
    return s;
}

typedef struct {
    IOServiceMatchingCallback cb;
    void                     *refcon;
    io_iterator_t             iter;
} FakeNotifyDispatch;

static void deliverFakeNotify(void *ctx) {
    FakeNotifyDispatch *d = (FakeNotifyDispatch *)ctx;
    d->cb(d->refcon, d->iter);
    free(d);
}

static void fakePushToIterLocked(FakeIter *it, io_service_t svcId, FakeNotifyDispatch **outDispatch,
                                 dispatch_queue_t *outQueue) {
    uint32_t nextTail = (it->tail + 1u) % kMaxQueueItems;
    assert(nextTail != it->head);
    it->queue[it->tail] = svcId;
    it->tail = nextTail;
    if (it->armed && gFakePort && !gFakePort->destroyed && gFakePort->queue && it->callback) {
        it->armed = false;
        FakeNotifyDispatch *d = (FakeNotifyDispatch *)malloc(sizeof(*d));
        assert(d != NULL);
        d->cb     = it->callback;
        d->refcon = it->refcon;
        d->iter   = it->id;
        *outDispatch = d;
        *outQueue    = gFakePort->queue;
    }
}

static void fakePublishService(FakeService *s) {
    FakeNotifyDispatch *disp = NULL;
    dispatch_queue_t q = NULL;
    pthread_mutex_lock(&gFakeLock);
    if (gFakePubIter.id == kFakeIterPub) {
        fakePushToIterLocked(&gFakePubIter, s->id, &disp, &q);
    }
    pthread_mutex_unlock(&gFakeLock);
    if (disp && q) {
        dispatch_sync_f(q, disp, deliverFakeNotify);
    }
}

static void fakeTerminateService(FakeService *s) {
    FakeNotifyDispatch *disp = NULL;
    dispatch_queue_t q = NULL;
    pthread_mutex_lock(&gFakeLock);
    s->alive = false;
    if (gFakeTermIter.id == kFakeIterTerm) {
        fakePushToIterLocked(&gFakeTermIter, s->id, &disp, &q);
    }
    pthread_mutex_unlock(&gFakeLock);
    if (disp && q) {
        dispatch_sync_f(q, disp, deliverFakeNotify);
    }
}

static IONotificationPortRef fakeNotifyPortCreate(mach_port_t mainPort) {
    (void)mainPort;
    pthread_mutex_lock(&gFakeLock);
    FakeNotifyPort *p = (FakeNotifyPort *)calloc(1, sizeof(*p));
    assert(p != NULL);
    p->magic = kFakePortMagic;
    gFakePort = p;
    gLivePorts++;
    pthread_mutex_unlock(&gFakeLock);
    return (IONotificationPortRef)p;
}

static void fakeNotifyPortSetQueue(IONotificationPortRef np, dispatch_queue_t q) {
    pthread_mutex_lock(&gFakeLock);
    FakeNotifyPort *p = (FakeNotifyPort *)np;
    assert(p && p->magic == kFakePortMagic);
    p->queue = q;
    pthread_mutex_unlock(&gFakeLock);
}

static void fakeNotifyPortDestroy(IONotificationPortRef np) {
    pthread_mutex_lock(&gFakeLock);
    FakeNotifyPort *p = (FakeNotifyPort *)np;
    assert(p && p->magic == kFakePortMagic && !p->destroyed);
    p->destroyed = true;
    if (gFakePort == p) gFakePort = NULL;
    gLivePorts--;
    free(p);
    pthread_mutex_unlock(&gFakeLock);
}

static CFMutableDictionaryRef fakeServiceMatching(const char *name) {
    assert(strcmp(name, X1E_AUDIO_CLASS) == 0);
    return CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                     &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
}

static kern_return_t fakeAddMatchingNotification(IONotificationPortRef np, const io_name_t type,
                                                 CFDictionaryRef matching, IOServiceMatchingCallback cb,
                                                 void *refcon, io_iterator_t *outIter) {
    assert(np != NULL && matching != NULL && cb != NULL && outIter != NULL);
    CFRelease(matching); /* IOServiceAddMatchingNotification consumes 1 ref */
    pthread_mutex_lock(&gFakeLock);
    FakeIter *it = NULL;
    if (strcmp(type, kIOFirstPublishNotification) == 0) {
        it = &gFakePubIter;
        memset(it, 0, sizeof(*it));
        it->id       = kFakeIterPub;
        it->refCount = 1;
        it->callback = cb;
        it->refcon   = refcon;
        for (uint32_t i = 0; i < gFakeServiceCount; ++i) {
            if (gFakeServices[i].alive) {
                it->queue[it->tail] = gFakeServices[i].id;
                it->tail = (it->tail + 1u) % kMaxQueueItems;
            }
        }
    } else if (strcmp(type, kIOTerminatedNotification) == 0) {
        it = &gFakeTermIter;
        memset(it, 0, sizeof(*it));
        it->id       = kFakeIterTerm;
        it->refCount = 1;
        it->callback = cb;
        it->refcon   = refcon;
    } else {
        pthread_mutex_unlock(&gFakeLock);
        return KERN_INVALID_ARGUMENT;
    }
    gLiveIters++;
    *outIter = it->id;
    pthread_mutex_unlock(&gFakeLock);
    return KERN_SUCCESS;
}

static io_object_t fakeIteratorNext(io_iterator_t iter) {
    pthread_mutex_lock(&gFakeLock);
    FakeIter *it = findIterLocked(iter);
    assert(it != NULL);
    if (it->head == it->tail) {
        it->armed = true;
        pthread_mutex_unlock(&gFakeLock);
        return IO_OBJECT_NULL;
    }
    io_service_t svcId = it->queue[it->head];
    it->head = (it->head + 1u) % kMaxQueueItems;
    FakeService *s = findServiceLocked(svcId);
    assert(s != NULL);
    s->refCount++;
    gLiveServiceRefs++;
    pthread_mutex_unlock(&gFakeLock);
    return svcId;
}

static kern_return_t fakeObjectRetain(io_object_t obj) {
    pthread_mutex_lock(&gFakeLock);
    FakeService *s = findServiceLocked(obj);
    assert(s != NULL);
    s->refCount++;
    gLiveServiceRefs++;
    pthread_mutex_unlock(&gFakeLock);
    return KERN_SUCCESS;
}

static kern_return_t fakeObjectRelease(io_object_t obj) {
    pthread_mutex_lock(&gFakeLock);
    FakeIter *it = findIterLocked(obj);
    if (it) {
        assert(it->refCount > 0);
        it->refCount--;
        if (it->refCount == 0) {
            it->id = IO_OBJECT_NULL;
            gLiveIters--;
        }
        pthread_mutex_unlock(&gFakeLock);
        return KERN_SUCCESS;
    }
    FakeService *s = findServiceLocked(obj);
    assert(s != NULL && s->refCount > 1); /* registry holds 1 ref */
    s->refCount--;
    gLiveServiceRefs--;
    pthread_mutex_unlock(&gFakeLock);
    return KERN_SUCCESS;
}

static boolean_t fakeObjectIsEqual(io_object_t a, io_object_t b) {
    return (a != IO_OBJECT_NULL && a == b) ? TRUE : FALSE;
}

static kern_return_t fakeServiceOpen(io_service_t svc, task_port_t task, uint32_t type, io_connect_t *conn) {
    (void)task; (void)type;
    pthread_mutex_lock(&gFakeLock);
    FakeService *s = findServiceLocked(svc);
    assert(s != NULL);
    if (s->failOpen) {
        pthread_mutex_unlock(&gFakeLock);
        return KERN_FAILURE;
    }
    s->openCount++;
    gActiveConnId  = (io_connect_t)(kFakeConnBase + s->id);
    gActiveConnSvc = s;
    gLiveConns++;
    *conn = gActiveConnId;
    pthread_mutex_unlock(&gFakeLock);
    return KERN_SUCCESS;
}

static kern_return_t fakeServiceClose(io_connect_t conn) {
    pthread_mutex_lock(&gFakeLock);
    assert(conn != 0 && conn == gActiveConnId && gActiveConnSvc != NULL);
    assert(gActiveConnSvc->mappedMask == 0u); /* must unmap all before close */
    gActiveConnSvc->closeCount++;
    gActiveConnId  = 0;
    gActiveConnSvc = NULL;
    gLiveConns--;
    pthread_mutex_unlock(&gFakeLock);
    return KERN_SUCCESS;
}

static kern_return_t fakeMapMemory64(io_connect_t conn, uint32_t type, task_port_t task,
                                     mach_vm_address_t *addr, mach_vm_size_t *size, IOOptionBits opt) {
    (void)task; (void)opt;
    pthread_mutex_lock(&gFakeLock);
    assert(conn != 0 && conn == gActiveConnId && gActiveConnSvc != NULL);
    FakeService *s = gActiveConnSvc;
    if (s->failMapType == (int)type) {
        pthread_mutex_unlock(&gFakeLock);
        return KERN_NO_SPACE;
    }
    assert((s->mappedMask & (1u << type)) == 0u);
    if (type == X1EAudioMemoryControl) {
        *addr = (mach_vm_address_t)(uintptr_t)s->ctlBuf;
        *size = 4096u;
    } else if (type == X1EAudioMemoryOutput) {
        *addr = (mach_vm_address_t)(uintptr_t)s->outBuf;
        *size = X1E_AUDIO_RING_FRAMES * X1E_AUDIO_OUT_CHANNELS * sizeof(int16_t);
    } else if (type == X1EAudioMemoryInput) {
        *addr = (mach_vm_address_t)(uintptr_t)s->inBuf;
        *size = X1E_AUDIO_RING_FRAMES * X1E_AUDIO_IN_CHANNELS * sizeof(int16_t);
    } else {
        pthread_mutex_unlock(&gFakeLock);
        return KERN_INVALID_ARGUMENT;
    }
    s->mappedMask |= (1u << type);
    gActiveMappings++;
    pthread_mutex_unlock(&gFakeLock);
    return KERN_SUCCESS;
}

static kern_return_t fakeUnmapMemory64(io_connect_t conn, uint32_t type, task_port_t task,
                                       mach_vm_address_t addr) {
    (void)task; (void)addr;
    pthread_mutex_lock(&gFakeLock);
    assert(conn != 0 && conn == gActiveConnId && gActiveConnSvc != NULL);
    FakeService *s = gActiveConnSvc;
    assert((s->mappedMask & (1u << type)) != 0u);
    s->mappedMask &= ~(1u << type);
    gActiveMappings--;
    pthread_mutex_unlock(&gFakeLock);
    return KERN_SUCCESS;
}

static kern_return_t fakeCallScalar(io_connect_t conn, uint32_t sel) {
    pthread_mutex_lock(&gFakeLock);
    assert(conn != 0 && conn == gActiveConnId && gActiveConnSvc != NULL);
    assert(sel < 4u);
    gActiveConnSvc->scalarCalls[sel]++;
    pthread_mutex_unlock(&gFakeLock);
    return KERN_SUCCESS;
}

#define X1E_AUDIO_HAL_TEST 1
#define HAL_IO_NOTIFY_PORT_CREATE(port)                          fakeNotifyPortCreate((port))
#define HAL_IO_NOTIFY_PORT_SET_QUEUE(np, q)                      fakeNotifyPortSetQueue((np), (q))
#define HAL_IO_NOTIFY_PORT_DESTROY(np)                           fakeNotifyPortDestroy((np))
#define HAL_IO_SERVICE_MATCHING(name)                            fakeServiceMatching((name))
#define HAL_IO_ADD_MATCHING_NOTIFICATION(np, t, d, cb, rc, it)   fakeAddMatchingNotification((np), (t), (d), (cb), (rc), (it))
#define HAL_IO_ITERATOR_NEXT(it)                                 fakeIteratorNext((it))
#define HAL_IO_OBJECT_RETAIN(obj)                                fakeObjectRetain((obj))
#define HAL_IO_OBJECT_RELEASE(obj)                               fakeObjectRelease((obj))
#define HAL_IO_OBJECT_IS_EQUAL(a, b)                             fakeObjectIsEqual((a), (b))
#define HAL_IO_SERVICE_OPEN(svc, task, type, conn)               fakeServiceOpen((svc), (task), (type), (conn))
#define HAL_IO_SERVICE_CLOSE(conn)                               fakeServiceClose((conn))
#define HAL_IO_CONNECT_MAP_MEMORY64(c, t, task, addr, sz, opt)   fakeMapMemory64((c), (t), (task), (addr), (sz), (opt))
#define HAL_IO_CONNECT_UNMAP_MEMORY64(c, t, task, addr)          fakeUnmapMemory64((c), (t), (task), (addr))
#define HAL_IO_CONNECT_CALL_SCALAR(c, sel)                       fakeCallScalar((c), (sel))

#include "X1EAudioPlugIn.c"

/* ---- Fake AudioServerPlugInHostInterface -------------------------------- */

typedef struct {
    AudioServerPlugInDriverRef driver;
    atomic_uint                propChangedCount;
    AudioObjectID              lastObjectID;
    AudioObjectPropertySelector lastSelector;
    UInt32                     lastAddrCount;
    bool                       lastSawDeviceList;
    bool                       lastSawOwnedObjects;
    UInt32                     lastDeviceCountObservedInCallback;
} FakeHostState;

static FakeHostState gHostState;

static OSStatus fakePropertiesChanged(AudioServerPlugInHostRef host, AudioObjectID obj,
                                      UInt32 count, const AudioObjectPropertyAddress *addrs) {
    (void)host;
    assert(count >= 1u && addrs != NULL);
    gHostState.lastObjectID = obj;
    gHostState.lastSelector = addrs[0].mSelector;
    gHostState.lastAddrCount = count;
    gHostState.lastSawDeviceList = false;
    gHostState.lastSawOwnedObjects = false;
    for (UInt32 i = 0; i < count; ++i) {
        if (addrs[i].mSelector == kAudioPlugInPropertyDeviceList) gHostState.lastSawDeviceList = true;
        if (addrs[i].mSelector == kAudioObjectPropertyOwnedObjects) gHostState.lastSawOwnedObjects = true;
    }

    /* Re-entrancy check: must NOT deadlock gLock when coreaudiod queries DeviceList inside callback! */
    if (obj == kAudioObjectPlugInObject && addrs[0].mSelector == kAudioPlugInPropertyDeviceList) {
        AudioObjectID devs[4] = {0};
        UInt32 sz = 0;
        AudioObjectPropertyAddress q = {
            kAudioPlugInPropertyDeviceList,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        OSStatus st = (*gHostState.driver)->GetPropertyData(
            gHostState.driver, kAudioObjectPlugInObject, 0, &q, 0, NULL, sizeof(devs), &sz, devs);
        assert(st == 0);
        gHostState.lastDeviceCountObservedInCallback = sz / (UInt32)sizeof(AudioObjectID);
    }

    atomic_fetch_add(&gHostState.propChangedCount, 1u);
    return 0;
}

static AudioServerPlugInHostInterface gFakeHostIface = {
    .PropertiesChanged = fakePropertiesChanged,
};

static UInt32 queryDeviceList(AudioServerPlugInDriverRef drv, AudioObjectID *outIds, UInt32 maxIds) {
    AudioObjectPropertyAddress addr = {
        kAudioPlugInPropertyDeviceList,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 sz = 0;
    OSStatus st = (*drv)->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &addr, 0, NULL,
                                          maxIds * (UInt32)sizeof(AudioObjectID), &sz, outIds);
    assert(st == 0);
    return sz / (UInt32)sizeof(AudioObjectID);
}

static UInt32 queryOwnedObjects(AudioServerPlugInDriverRef drv, AudioObjectID *outIds, UInt32 maxIds) {
    AudioObjectPropertyAddress addr = {
        kAudioObjectPropertyOwnedObjects,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 sz = 0;
    OSStatus st = (*drv)->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &addr, 0, NULL,
                                          maxIds * (UInt32)sizeof(AudioObjectID), &sz, outIds);
    assert(st == 0);
    return sz / (UInt32)sizeof(AudioObjectID);
}

static AudioObjectID queryTranslateUID(AudioServerPlugInDriverRef drv) {
    AudioObjectPropertyAddress addr = {
        kAudioPlugInPropertyTranslateUIDToDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    CFStringRef uid = CFSTR(kDeviceUID);
    AudioObjectID out = 999u;
    UInt32 sz = 0;
    OSStatus st = (*drv)->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &addr,
                                          sizeof(uid), &uid, sizeof(out), &sz, &out);
    assert(st == 0 && sz == sizeof(out));
    return out;
}

static UInt32 queryDeviceU32(AudioServerPlugInDriverRef drv, AudioObjectPropertySelector sel) {
    AudioObjectPropertyAddress addr = {
        sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    UInt32 val = 999u, sz = 0;
    OSStatus st = (*drv)->GetPropertyData(drv, kDevice, 0, &addr, 0, NULL, sizeof(val), &sz, &val);
    assert(st == 0 && sz == sizeof(val));
    return val;
}

static void assertZeroLeaks(void) {
    assert(gLivePorts == 0);
    assert(gLiveIters == 0);
    assert(gLiveConns == 0);
    assert(gActiveMappings == 0);
    assert(gLiveServiceRefs == 0);
}

/* ---- Concurrent RT IO stress thread ------------------------------------- */

typedef struct {
    AudioServerPlugInDriverRef drv;
    atomic_bool                stop;
    atomic_uint                iterations;
} RtStressCtx;

static void *rtStressThread(void *arg) {
    RtStressCtx *ctx = (RtStressCtx *)arg;
    Float32 pcm[128 * 2];
    for (size_t i = 0; i < 128 * 2; ++i) pcm[i] = 0.25f;
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));

    while (!atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
        Float64 st = 0.0;
        UInt64 ht = 0, seed = 0;
        (void)(*ctx->drv)->GetZeroTimeStamp(ctx->drv, kDevice, 1u, &st, &ht, &seed);
        info.mOutputTime.mSampleTime += 128.0;
        info.mInputTime.mSampleTime  += 128.0;
        (void)(*ctx->drv)->DoIOOperation(ctx->drv, kDevice, kOutStream, 1u,
                                         kAudioServerPlugInIOOperationWriteMix,
                                         128u, &info, pcm, NULL);
        (void)(*ctx->drv)->DoIOOperation(ctx->drv, kDevice, kInStream, 1u,
                                         kAudioServerPlugInIOOperationReadInput,
                                         128u, &info, pcm, NULL);
        atomic_fetch_add_explicit(&ctx->iterations, 1u, memory_order_relaxed);
    }
    return NULL;
}

/* ---- Tests -------------------------------------------------------------- */

static void testColdStartHotplugLifecycle(void) {
    fakeResetAll();
    memset(&gHostState, 0, sizeof(gHostState));

    AudioServerPlugInDriverRef drv = (AudioServerPlugInDriverRef)X1EAudio_Create(
        kCFAllocatorDefault, kAudioServerPlugInTypeUUID);
    assert(drv != NULL);
    gHostState.driver = drv;

    /* 1. Cold start: kernel service not yet published -> 0 devices */
    assert((*drv)->Initialize(drv, &gFakeHostIface) == 0);
    AudioObjectID devs[4] = {0};
    assert(queryDeviceList(drv, devs, 4) == 0u);
    assert(queryOwnedObjects(drv, devs, 4) == 0u);
    assert(queryTranslateUID(drv) == kAudioObjectUnknown);
    assert(queryDeviceU32(drv, kAudioDevicePropertyDeviceIsAlive) == 0u);
    assert((*drv)->StartIO(drv, kDevice, 1u) == kAudioHardwareNotRunningError);
    assert(atomic_load(&gHostState.propChangedCount) == 0u);

    /* 2. Publish X1EAudio -> connects, fires PropertiesChanged once with DeviceList + OwnedObjects, exposes kDevice */
    FakeService *svc1 = fakeCreateService(false, -1, false);
    fakePublishService(svc1);
    assert(atomic_load(&gHostState.propChangedCount) == 1u);
    assert(gHostState.lastObjectID == kAudioObjectPlugInObject);
    assert(gHostState.lastSelector == kAudioPlugInPropertyDeviceList);
    assert(gHostState.lastAddrCount == 2u && gHostState.lastSawDeviceList && gHostState.lastSawOwnedObjects);
    assert(gHostState.lastDeviceCountObservedInCallback == 1u);
    assert(queryDeviceList(drv, devs, 4) == 1u && devs[0] == kDevice);
    assert(queryOwnedObjects(drv, devs, 4) == 1u && devs[0] == kDevice);
    assert(queryTranslateUID(drv) == kDevice);
    assert(queryDeviceU32(drv, kAudioDevicePropertyDeviceIsAlive) == 1u);
    assert(svc1->openCount == 1u && svc1->mappedMask == 0x7u);

    /* 3. Duplicate publish notification -> idempotent, zero extra opens or notifications */
    FakeService *svcDup = fakeCreateService(false, -1, false);
    fakePublishService(svc1);
    fakePublishService(svcDup);
    assert(atomic_load(&gHostState.propChangedCount) == 1u);
    assert(svc1->openCount == 1u && svcDup->openCount == 0u);
    assert(queryDeviceList(drv, devs, 4) == 1u && devs[0] == kDevice);

    /* Start IO, run DoIOOperation, verify writes reach shared memory */
    assert((*drv)->StartIO(drv, kDevice, 1u) == 0);
    assert(queryDeviceU32(drv, kAudioDevicePropertyDeviceIsRunning) == 1u);
    assert(svc1->scalarCalls[X1EAudioStartOutput] == 1u);
    assert(svc1->scalarCalls[X1EAudioStartInput] == 1u);

    Float32 pcm[16] = { 0.5f, -0.5f, 0.5f, -0.5f, 0.5f, -0.5f, 0.5f, -0.5f,
                        0.5f, -0.5f, 0.5f, -0.5f, 0.5f, -0.5f, 0.5f, -0.5f };
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));
    assert((*drv)->DoIOOperation(drv, kDevice, kOutStream, 1u,
                                 kAudioServerPlugInIOOperationWriteMix, 8u, &info, pcm, NULL) == 0);
    X1EAudioControl *ctl1 = (X1EAudioControl *)svc1->ctlBuf;
    assert(ctl1->out_written == 8u);

    /* Stale terminate of unrelated svcDup must NOT tear down active svc1 */
    fakeTerminateService(svcDup);
    assert(atomic_load(&gHostState.propChangedCount) == 1u);
    assert(queryDeviceList(drv, devs, 4) == 1u);

    /* 4. Terminate svc1 -> unmaps/closes cleanly, fires PropertiesChanged (DeviceList + OwnedObjects), returns 0 devices */
    fakeTerminateService(svc1);
    assert(atomic_load(&gHostState.propChangedCount) == 2u);
    assert(gHostState.lastObjectID == kAudioObjectPlugInObject);
    assert(gHostState.lastSelector == kAudioPlugInPropertyDeviceList);
    assert(gHostState.lastAddrCount == 2u && gHostState.lastSawDeviceList && gHostState.lastSawOwnedObjects);
    assert(gHostState.lastDeviceCountObservedInCallback == 0u);
    assert(svc1->closeCount == 1u && svc1->mappedMask == 0u);
    assert(queryDeviceList(drv, devs, 4) == 0u);
    assert(queryOwnedObjects(drv, devs, 4) == 0u);
    assert(queryTranslateUID(drv) == kAudioObjectUnknown);
    assert(queryDeviceU32(drv, kAudioDevicePropertyDeviceIsAlive) == 0u);
    assert(queryDeviceU32(drv, kAudioDevicePropertyDeviceIsRunning) == 0u);
    assert((*drv)->StartIO(drv, kDevice, 1u) == kAudioHardwareNotRunningError);
    /* Safe StopIO after hot-unplug */
    assert((*drv)->StopIO(drv, kDevice, 1u) == 0);
    /* Duplicate terminate -> idempotent */
    fakeTerminateService(svc1);
    assert(atomic_load(&gHostState.propChangedCount) == 2u);

    /* 5. Re-publish recovery -> fresh service comes online and serves IO */
    FakeService *svc2 = fakeCreateService(false, -1, false);
    fakePublishService(svc2);
    assert(atomic_load(&gHostState.propChangedCount) == 3u);
    assert(gHostState.lastDeviceCountObservedInCallback == 1u);
    assert(queryDeviceList(drv, devs, 4) == 1u && devs[0] == kDevice);
    assert((*drv)->StartIO(drv, kDevice, 1u) == 0);
    assert((*drv)->StopIO(drv, kDevice, 1u) == 0);

    /* Teardown via Release -> 0 leaks */
    assert((*drv)->Release(drv) == 0u);
    assertZeroLeaks();
}

static void testWarmStartAlreadyPublished(void) {
    fakeResetAll();
    memset(&gHostState, 0, sizeof(gHostState));

    /* Pre-publish service BEFORE Initialize() */
    FakeService *svc = fakeCreateService(false, -1, false);
    AudioServerPlugInDriverRef drv = (AudioServerPlugInDriverRef)X1EAudio_Create(
        kCFAllocatorDefault, kAudioServerPlugInTypeUUID);
    assert(drv != NULL);
    gHostState.driver = drv;

    assert((*drv)->Initialize(drv, &gFakeHostIface) == 0);
    /* Immediately online without waiting, and no re-entrant PropertiesChanged inside Initialize() */
    AudioObjectID devs[4] = {0};
    assert(atomic_load(&gHostState.propChangedCount) == 0u);
    assert(queryDeviceList(drv, devs, 4) == 1u && devs[0] == kDevice);
    assert(svc->openCount == 1u && svc->mappedMask == 0x7u);

    assert((*drv)->Release(drv) == 0u);
    assertZeroLeaks();
}

static void testPartialConnectFailureRollback(void) {
    fakeResetAll();
    memset(&gHostState, 0, sizeof(gHostState));

    AudioServerPlugInDriverRef drv = (AudioServerPlugInDriverRef)X1EAudio_Create(
        kCFAllocatorDefault, kAudioServerPlugInTypeUUID);
    assert(drv != NULL);
    gHostState.driver = drv;
    assert((*drv)->Initialize(drv, &gFakeHostIface) == 0);

    /* Case A: Input memory map failure must unmap Control & Output and close connection */
    FakeService *badMap = fakeCreateService(false, X1EAudioMemoryInput, false);
    fakePublishService(badMap);
    AudioObjectID devs[4] = {0};
    assert(queryDeviceList(drv, devs, 4) == 0u);
    assert(atomic_load(&gHostState.propChangedCount) == 0u);
    assert(badMap->openCount == 1u && badMap->closeCount == 1u && badMap->mappedMask == 0u);
    assert(gLiveConns == 0 && gActiveMappings == 0);

    /* Case B: ABI magic mismatch must unmap all 3 and close connection */
    FakeService *badMagic = fakeCreateService(true, -1, false);
    fakePublishService(badMagic);
    assert(queryDeviceList(drv, devs, 4) == 0u);
    assert(atomic_load(&gHostState.propChangedCount) == 0u);
    assert(badMagic->openCount == 1u && badMagic->closeCount == 1u && badMagic->mappedMask == 0u);
    assert(gLiveConns == 0 && gActiveMappings == 0);

    /* Subsequent healthy service still connects cleanly */
    FakeService *good = fakeCreateService(false, -1, false);
    fakePublishService(good);
    assert(queryDeviceList(drv, devs, 4) == 1u && devs[0] == kDevice);
    assert(atomic_load(&gHostState.propChangedCount) == 1u);

    assert((*drv)->Release(drv) == 0u);
    assertZeroLeaks();
}

static void testConcurrentRtIoAndHotUnplug(void) {
    fakeResetAll();
    memset(&gHostState, 0, sizeof(gHostState));

    AudioServerPlugInDriverRef drv = (AudioServerPlugInDriverRef)X1EAudio_Create(
        kCFAllocatorDefault, kAudioServerPlugInTypeUUID);
    assert(drv != NULL);
    gHostState.driver = drv;
    assert((*drv)->Initialize(drv, &gFakeHostIface) == 0);

    RtStressCtx stress = { .drv = drv, .stop = false, .iterations = 0 };
    pthread_t th;
    assert(pthread_create(&th, NULL, rtStressThread, &stress) == 0);

    for (int round = 0; round < 12; ++round) {
        FakeService *svc = fakeCreateService(false, -1, false);
        fakePublishService(svc);
        assert((*drv)->StartIO(drv, kDevice, 1u) == 0);
        sched_yield();
        fakeTerminateService(svc);
        /* Immediately free buffers after terminate: any lingering RT thread access triggers ASan UAF! */
        fakeServiceFreeBuffers(svc);
    }

    atomic_store_explicit(&stress.stop, true, memory_order_release);
    assert(pthread_join(th, NULL) == 0);
    assert(atomic_load(&stress.iterations) > 0u);

    assert((*drv)->Release(drv) == 0u);
    assertZeroLeaks();
}

static void testInputVolumeAndMuteUnderHotplug(void) {
    fakeResetAll();
    memset(&gHostState, 0, sizeof(gHostState));

    AudioServerPlugInDriverRef drv = (AudioServerPlugInDriverRef)X1EAudio_Create(
        kCFAllocatorDefault, kAudioServerPlugInTypeUUID);
    assert(drv != NULL);
    gHostState.driver = drv;
    assert((*drv)->Initialize(drv, &gFakeHostIface) == 0);

    FakeService *svc = fakeCreateService(false, -1, false);
    /* Seed constant input samples (16384 = +0.5f full scale) */
    ((X1EAudioControl *)svc->ctlBuf)->in_written = 256u;
    int16_t *inSamples = (int16_t *)svc->inBuf;
    for (size_t i = 0; i < 256u * 2u; ++i) inSamples[i] = 16384;
    fakePublishService(svc);

    /* Verify kInVolume & kInMute are exposed in device control list */
    AudioObjectPropertyAddress ctrlAddr = {
        kAudioObjectPropertyControlList,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectID ctrls[8] = {0};
    UInt32 sz = 0;
    assert((*drv)->GetPropertyData(drv, kDevice, 0, &ctrlAddr, 0, NULL, sizeof(ctrls), &sz, ctrls) == 0);
    assert(sz == 4u * sizeof(AudioObjectID));
    bool sawInVol = false, sawInMute = false;
    for (UInt32 i = 0; i < 4u; ++i) {
        if (ctrls[i] == kInVolume) sawInVol = true;
        if (ctrls[i] == kInMute)   sawInMute = true;
    }
    assert(sawInVol && sawInMute);

    /* Default input gain is 1.0 (0 dB), unmuted */
    AudioObjectPropertyAddress volAddr = {
        kAudioLevelControlPropertyScalarValue,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectPropertyAddress muteAddr = {
        kAudioBooleanControlPropertyValue,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    Float32 inVol = -1.0f;
    UInt32 inMuted = 99u;
    assert((*drv)->GetPropertyData(drv, kInVolume, 0, &volAddr, 0, NULL, sizeof(inVol), &sz, &inVol) == 0);
    assert(fabsf(inVol - 1.0f) < 1e-5f);
    assert((*drv)->GetPropertyData(drv, kInMute, 0, &muteAddr, 0, NULL, sizeof(inMuted), &sz, &inMuted) == 0);
    assert(inMuted == 0u);

    /* ReadInput at unity gain -> ~0.5f */
    Float32 pcm[16 * 2];
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));
    assert((*drv)->DoIOOperation(drv, kDevice, kInStream, 1u,
                                 kAudioServerPlugInIOOperationReadInput, 16u, &info, pcm, NULL) == 0);
    assert(fabsf(pcm[0] - 0.5f) < 1e-4f && fabsf(pcm[1] - 0.5f) < 1e-4f);

    /* Set kInVolume to 0.5f -> fires PropertiesChanged for kInVolume and attenuates ReadInput */
    Float32 halfVol = 0.5f;
    uint32_t beforeCnt = atomic_load(&gHostState.propChangedCount);
    assert((*drv)->SetPropertyData(drv, kInVolume, 0, &volAddr, 0, NULL, sizeof(halfVol), &halfVol) == 0);
    assert(atomic_load(&gHostState.propChangedCount) == beforeCnt + 1u);
    assert(gHostState.lastObjectID == kInVolume && gHostState.lastAddrCount == 2u);
    assert((*drv)->DoIOOperation(drv, kDevice, kInStream, 1u,
                                 kAudioServerPlugInIOOperationReadInput, 16u, &info, pcm, NULL) == 0);
    assert(pcm[0] > 0.01f && pcm[0] < 0.25f);

    /* Mute input -> fires PropertiesChanged for kInMute and zeros ReadInput */
    UInt32 muteOn = 1u;
    beforeCnt = atomic_load(&gHostState.propChangedCount);
    assert((*drv)->SetPropertyData(drv, kInMute, 0, &muteAddr, 0, NULL, sizeof(muteOn), &muteOn) == 0);
    assert(atomic_load(&gHostState.propChangedCount) == beforeCnt + 1u);
    assert(gHostState.lastObjectID == kInMute && gHostState.lastAddrCount == 1u);
    assert((*drv)->DoIOOperation(drv, kDevice, kInStream, 1u,
                                 kAudioServerPlugInIOOperationReadInput, 16u, &info, pcm, NULL) == 0);
    assert(pcm[0] == 0.0f && pcm[1] == 0.0f);

    /* Restore defaults for clean state across tests */
    UInt32 muteOff = 0u;
    Float32 fullVol = 1.0f;
    assert((*drv)->SetPropertyData(drv, kInMute, 0, &muteAddr, 0, NULL, sizeof(muteOff), &muteOff) == 0);
    assert((*drv)->SetPropertyData(drv, kInVolume, 0, &volAddr, 0, NULL, sizeof(fullVol), &fullVol) == 0);

    fakeTerminateService(svc);
    assert((*drv)->Release(drv) == 0u);
    assertZeroLeaks();
}

int main(void) {
    testColdStartHotplugLifecycle();
    testWarmStartAlreadyPublished();
    testPartialConnectFailureRollback();
    testConcurrentRtIoAndHotUnplug();
    testInputVolumeAndMuteUnderHotplug();
    puts("PASS X1EAudioPlugIn IOKit dynamic hotplug state machine (ASan/UBSan)");
    return 0;
}
