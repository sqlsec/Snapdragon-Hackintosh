/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EJackPlugIn.c - headphone jack for kernels built with X1E_WCD9385=1 (tested on the MEDION 14 S1 Elite).
 *
 * A plug-in of its own next to X1EAudio.driver, which stays as it is. Adapted from X1EAudioPlugIn.c, which is adapted from
 * UniXNU-sheng (hal/ShengAudioPlugIn.c, BSD-2-Clause-Patent). "Headphones" and "Headset Microphone" exist only while
 * something is plugged in. Every plug event gives them new object numbers, so nothing old can be mixed up with them.
 * With a kernel without the jack this plug-in simply has no devices.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

#include "../X1EAudioAbi.h"

enum { kPlugIn = kAudioObjectPlugInObject, kFirstJackObject = 64 };
typedef enum { kRoleNone, kRolePlugIn, kRoleDevice, kRoleOutStream, kRoleInStream, kRoleVolume, kRoleMute } Role;

/* One device: ids are base (device), base+1 (output), base+2 (input), base+3 (volume), base+4 (mute) */
typedef struct {
    AudioObjectID base;
    Boolean       hasOut, hasIn, alive;
    UInt32        inChannels;
    UInt32        startSel[2], stopSel[2];
    CFStringRef   uid, modelUid, name, modelName, outName, inName;
    UInt32        outTerminal, inTerminal;
    int16_t      *out, *in;
    volatile uint64_t *outWritten, *inWritten;
    UInt32        users;
    Float32       volume;
    Boolean       muted;
    uint64_t      zeroOrigin, zeroSeed;
} Dev;

#define kPlugInBundleID "com.x1e.audio.jack"
#define kModelUID       "X1EAudioModel-X1E80100"
#define NO_SEL          UINT32_MAX

static const Float64 kRate       = X1E_AUDIO_RATE;
static const UInt32  kZeroPeriod = X1E_AUDIO_RING_FRAMES;
static const Float32 kMinDb      = -48.0f;

static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t          gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint              gRefs = 1;

static io_connect_t     gConnect = 0;
static X1EAudioControl *gControl = NULL;
static X1EAudioJack    *gJack    = NULL;
static Boolean          gNoJack  = false; /* this kernel has no headphone jack */
static UInt32           gShownSeq = 0, gShownPlug = 0;
static Float64          gHostTicksPerFrame = 0.0;

enum { kPhones, kHeadsetMic, kDevs };
static Dev gDev[kDevs] = {
    { .hasOut = true, .startSel = { X1EAudioStartJackOutput, NO_SEL }, .stopSel = { X1EAudioStopJackOutput, NO_SEL },
      .uid = CFSTR("X1EAudioDevice-Headphones"), .modelUid = CFSTR(kModelUID "-Jack"), .name = CFSTR("Headphones"),
      .modelName = CFSTR("Headphone Jack"), .outName = CFSTR("Headphones"), .inName = CFSTR(""),
      .outTerminal = kAudioStreamTerminalTypeHeadphones, .volume = 0.25f }, /* starts quietly */
    { .hasIn = true, .inChannels = 1, .startSel = { NO_SEL, X1EAudioStartJackInput }, .stopSel = { NO_SEL, X1EAudioStopJackInput },
      .uid = CFSTR("X1EAudioDevice-HeadsetMicrophone"), .modelUid = CFSTR(kModelUID "-Jack"), .name = CFSTR("Headset Microphone"),
      .modelName = CFSTR("Headphone Jack"), .outName = CFSTR(""), .inName = CFSTR("Headset Microphone"),
      .inTerminal = kAudioStreamTerminalTypeHeadsetMicrophone },
};

/* Which device and which part of it is this object? Ids of an earlier plug event belong to nobody. */
static Role roleOf(AudioObjectID o, Dev **dev) {
    static const Role part[5] = { kRoleDevice, kRoleOutStream, kRoleInStream, kRoleVolume, kRoleMute };
    *dev = NULL;
    if (o == kPlugIn) return kRolePlugIn;
    for (UInt32 i = 0; i < kDevs; ++i) {
        Dev *v = &gDev[i];
        const AudioObjectID base = v->base;
        if (!base || o < base || o >= base + 5u) continue;
        const Role r = part[o - base];
        if ((r == kRoleInStream && !v->hasIn) || ((r == kRoleOutStream || r == kRoleVolume || r == kRoleMute) && !v->hasOut)) return kRoleNone;
        *dev = v;
        return r;
    }
    return kRoleNone;
}

/* ---- Kernel service connection ------------------------------------------ */

static int mapMemType(uint32_t type, void **out) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t    size = 0;
    kern_return_t kr = IOConnectMapMemory64(gConnect, type, mach_task_self(), &addr, &size, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT, "X1EJackHAL: IOConnectMapMemory64(type=%u) failed kr=0x%x", type, kr);
        return -1;
    }
    *out = (void *)(uintptr_t)addr;
    return 0;
}

static int connectService(void) {
    if (gControl) return 0;
    if (gNoJack) return -1;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(X1E_AUDIO_CLASS));
    if (!svc) {
        os_log_debug(OS_LOG_DEFAULT, "X1EJackHAL: IOService '%{public}s' not found", X1E_AUDIO_CLASS);
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &gConnect);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT, "X1EJackHAL: IOServiceOpen failed kr=0x%x", kr);
        gConnect = 0;
        return -1;
    }
    void *ctl = NULL, *out = NULL, *in = NULL;
    if (mapMemType(X1EAudioMemoryControl, &ctl)) {
        IOServiceClose(gConnect);
        gConnect = 0;
        return -1;
    }
    X1EAudioControl *c = (X1EAudioControl *)ctl;
    if (c->magic != X1E_AUDIO_MAGIC || c->version != X1E_AUDIO_VERSION) {
        os_log_error(OS_LOG_DEFAULT, "X1EJackHAL: ABI mismatch magic=0x%x ver=%u", c->magic, c->version);
        IOServiceClose(gConnect);
        gConnect = 0;
        return -1;
    }
    X1EAudioJack *jack = (X1EAudioJack *)((uint8_t *)ctl + X1E_AUDIO_JACK_OFFSET);
    /* The kernel fills this in before it publishes the service, so it will not come later. */
    if (jack->magic != X1E_AUDIO_JACK_MAGIC || jack->version != X1E_AUDIO_JACK_VERSION ||
        mapMemType(X1EAudioMemoryJackOutput, &out) || mapMemType(X1EAudioMemoryJackInput, &in)) {
        os_log(OS_LOG_DEFAULT, "X1EJackHAL: this kernel has no headphone jack");
        IOServiceClose(gConnect);
        gConnect = 0;
        gNoJack = true;
        return -1;
    }
    gDev[kPhones].out = (int16_t *)out;
    gDev[kPhones].outWritten = &jack->out_written;
    gDev[kHeadsetMic].in = (int16_t *)in;
    gDev[kHeadsetMic].inWritten = &jack->in_written;
    jack->loads += 1;
    gControl = c;
    gJack = jack;
    if (c->ticks_per_frame_q32) {
        gHostTicksPerFrame = (Float64)c->ticks_per_frame_q32 / 4294967296.0;
    }
    os_log(OS_LOG_DEFAULT, "X1EJackHAL: connected to X1EAudio (rate=%u tpf=%.3f)", c->rate, gHostTicksPerFrame);
    return 0;
}

static kern_return_t callSel(uint32_t selector) {
    return gConnect && selector != NO_SEL ? IOConnectCallScalarMethod(gConnect, selector, NULL, 0, NULL, NULL) : KERN_FAILURE;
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

/* Distance from "now" at which macOS reads and writes. The clock macOS sees is the kernel's. */
static UInt32 safetyFrames(const Dev *v) { return v == &gDev[kPhones] ? gJack->out_offset : gJack->in_offset; }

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

static Float32 outputGain(const Dev *v) {
    if (v->muted || v->volume <= 0.0f) return 0.0f;
    return powf(10.0f, toDb(v->volume) / 20.0f);
}

/* ---- Headphone jack: devices come and go -------------------------------- */

/* Compares what macOS knows with what is plugged in. True: tell macOS that the device list changed. */
static Boolean followJack(void) {
    pthread_mutex_lock(&gLock);
    if (!gJack) { pthread_mutex_unlock(&gLock); return false; }
    UInt32 seq, plug;
    do { seq = gJack->plug_seq; atomic_thread_fence(memory_order_acquire); plug = gJack->plug; atomic_thread_fence(memory_order_acquire); }
    while (seq != gJack->plug_seq);
    if (seq == gShownSeq) { pthread_mutex_unlock(&gLock); return false; }
    const Boolean changed = plug != 0 || gShownPlug != 0;
    for (UInt32 i = kPhones; i < kDevs; ++i) {
        Dev *v = &gDev[i];
        if (v->users) { (void)callSel(v->stopSel[0]); (void)callSel(v->stopSel[1]); }
        v->users = 0;
        v->alive = i == kPhones ? plug != 0 : plug == X1EAudioPlugHeadset;
        v->base  = v->alive ? kFirstJackObject + (seq & 0xFFFFFFu) * 16u + (i - kPhones) * 8u : 0;
    }
    gShownSeq = seq;
    gShownPlug = plug;
    gJack->shown_seq = seq;
    pthread_mutex_unlock(&gLock);
    return changed;
}

static void *watchJack(void *unused) {
    (void)unused;
    UInt32 round = 0;
    for (;; ++round) {
        usleep(200000);
        if (gNoJack) return NULL;
        if (!gControl) { /* the kernel side comes up later than this plug-in: ask every 2 s */
            if (round % 10u == 0) { pthread_mutex_lock(&gLock); (void)connectService(); pthread_mutex_unlock(&gLock); }
            continue;
        }
        if (followJack() && gHost) {
            const AudioObjectPropertyAddress list[2] = {
                {kAudioPlugInPropertyDeviceList,   kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}
            };
            os_log(OS_LOG_DEFAULT, "X1EJackHAL: jack change %u, plug %u", gShownSeq, gShownPlug);
            gHost->PropertiesChanged(gHost, kPlugIn, 2, list);
        }
    }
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
    UInt32 r = atomic_load(&gRefs);
    if (r) r = atomic_fetch_sub(&gRefs, 1) - 1;
    return r;
}

/* ---- Plug-in lifecycle -------------------------------------------------- */

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    (void)d;
    gHost = host;
    pthread_mutex_lock(&gLock);
    const int rc = connectService();
    pthread_mutex_unlock(&gLock);
    (void)followJack(); /* already plugged in: part of the first device list */
    static atomic_flag watching = ATOMIC_FLAG_INIT;
    pthread_t t;
    if (!atomic_flag_test_and_set(&watching) && pthread_create(&t, NULL, watchJack, NULL) == 0) pthread_detach(t);
    os_log(OS_LOG_DEFAULT, "X1EJackHAL: Initialize done (service %{public}s)", rc == 0 ? "connected" : "deferred");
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
    Dev *v;
    const Role role = roleOf(o, &v);
    *out = (role == kRoleVolume && (a->mSelector == kAudioLevelControlPropertyScalarValue ||
                                    a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           (role == kRoleMute   &&  a->mSelector == kAudioBooleanControlPropertyValue) ||
           ((role == kRoleOutStream || role == kRoleInStream) &&
            (a->mSelector == kAudioStreamPropertyVirtualFormat ||
             a->mSelector == kAudioStreamPropertyPhysicalFormat ||
             a->mSelector == kAudioStreamPropertyIsActive)) ||
           (role == kRoleDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 size, const void *data) {
    (void)d; (void)pid; (void)qs; (void)q;
    Dev *dev;
    const Role role = roleOf(o, &dev);
    if (role == kRoleVolume && size >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)data;
        if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            v = toScalar(v);
        } else if (a->mSelector != kAudioLevelControlPropertyScalarValue) {
            return kAudioHardwareUnknownPropertyError;
        }
        const Float32 clamped = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        const Boolean changedVal = (clamped != dev->volume);
        dev->volume = clamped;
        if (gJack) gJack->volume_milli = (uint32_t)(clamped * 1000.0f);
        if (changedVal && gHost) {
            AudioObjectPropertyAddress changed[2] = {
                {kAudioLevelControlPropertyScalarValue,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}
            };
            gHost->PropertiesChanged(gHost, o, 2, changed);
        }
        return 0;
    }
    if (role == kRoleMute && a->mSelector == kAudioBooleanControlPropertyValue && size >= sizeof(UInt32)) {
        const Boolean newMuted = (*(const UInt32 *)data) != 0;
        const Boolean changedVal = (newMuted != dev->muted);
        dev->muted = newMuted;
        if (changedVal && gHost) {
            AudioObjectPropertyAddress changed = {
                kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
            };
            gHost->PropertiesChanged(gHost, o, 1, &changed);
        }
        return 0;
    }
    if ((role == kRoleOutStream || role == kRoleInStream) &&
        (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)data;
        const UInt32 expectCh = (role == kRoleOutStream) ? X1E_AUDIO_OUT_CHANNELS : dev->inChannels;
        return (size >= sizeof(*f) && f->mSampleRate == kRate && f->mChannelsPerFrame == expectCh)
                   ? 0
                   : kAudioDeviceUnsupportedFormatError;
    }
    if ((role == kRoleOutStream || role == kRoleInStream) && a->mSelector == kAudioStreamPropertyIsActive) {
        return size >= sizeof(UInt32) ? 0 : kAudioHardwareBadPropertySizeError;
    }
    if (role == kRoleDevice && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        return (size >= sizeof(Float64) && *(const Float64 *)data == kRate) ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    return kAudioHardwareUnknownPropertyError;
}

/* what: 0 everything, 1 only streams, 2 only controls */
static UInt32 deviceObjects(const Dev *v, AudioObjectPropertyScope scope, int what, AudioObjectID *list) {
    UInt32 n = 0;
    const AudioObjectID base = v->base;
    const Boolean out = v->hasOut && scope != kAudioObjectPropertyScopeInput;
    const Boolean in  = v->hasIn  && scope != kAudioObjectPropertyScopeOutput;
    if (out && what != 2) list[n++] = base + 1u;
    if (in  && what != 2) list[n++] = base + 2u;
    if (out && what != 1) { list[n++] = base + 3u; list[n++] = base + 4u; }
    return n;
}

static OSStatus replyList(const AudioObjectID *list, UInt32 n, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    const UInt32 room = inDataSize / (UInt32)sizeof(AudioObjectID);
    if (n > room) n = room;
    memcpy(outData, list, n * sizeof(AudioObjectID));
    *outDataSize = n * (UInt32)sizeof(AudioObjectID);
    return 0;
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)d; (void)pid;
    const AudioObjectPropertySelector s = a->mSelector;

    Dev *v;
    const Role role = roleOf(o, &v);
    if (role != kRoleNone &&
        (s == kAudioObjectPropertyCustomPropertyInfoList ||
         (role == kRolePlugIn && (s == kAudioPlugInPropertyBoxList || s == kAudioPlugInPropertyClockDeviceList)))) {
        *outDataSize = 0;
        return 0;
    }

    switch (role) {
    case kRolePlugIn:
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer:     REPLY_STR("X1E AudioReach");
        case kAudioPlugInPropertyResourceBundle:   REPLY_STR("");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID list[kDevs];
            UInt32 n = 0;
            for (UInt32 i = 0; i < kDevs; ++i)
                if (gDev[i].base) list[n++] = gDev[i].base;
            return replyList(list, n, inDataSize, outDataSize, outData);
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = (qs >= sizeof(CFStringRef) && q) ? *(const CFStringRef *)q : NULL;
            AudioObjectID found = kAudioObjectUnknown;
            for (UInt32 i = 0; uid && i < kDevs; ++i)
                if (gDev[i].base && CFStringCompare(uid, gDev[i].uid, 0) == kCFCompareEqualTo) found = gDev[i].base;
            REPLY(AudioObjectID, found);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }

    case kRoleDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass:                  REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:                      REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner:                      REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName:                       REPLY(CFStringRef, v->name);
        case kAudioObjectPropertyManufacturer:               REPLY_STR("Qualcomm AudioReach");
        case kAudioDevicePropertyDeviceUID:                  REPLY(CFStringRef, v->uid);
        case kAudioDevicePropertyModelUID:                   REPLY(CFStringRef, v->modelUid);
        case kAudioObjectPropertyModelName:                  REPLY(CFStringRef, v->modelName);
        case kAudioObjectPropertySerialNumber:               REPLY_STR("X1E80100-01");
        case kAudioObjectPropertyFirmwareVersion:            REPLY_STR("1.0");
        case kAudioObjectPropertyIdentify:                   REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName:                REPLY_STR("");
        case kAudioDevicePropertyTransportType:              REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices:             REPLY(AudioObjectID, v->base);
        case kAudioDevicePropertyClockDomain:                REPLY(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive:              REPLY(UInt32, v->alive ? 1u : 0u);
        case kAudioDevicePropertyDeviceIsRunning:            REPLY(UInt32, v->users > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:   REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: REPLY(UInt32, 1);
        case kAudioDevicePropertyLatency:                    REPLY(UInt32, X1E_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertySafetyOffset:               REPLY(UInt32, safetyFrames(v));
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
            ((UInt32 *)outData)[1] = (v->hasOut || v->inChannels > 1u) ? 2u : 1u;
            *outDataSize = (UInt32)(2u * sizeof(UInt32));
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 ch = (a->mScope == kAudioObjectPropertyScopeInput)
                                  ? (v->hasIn ? v->inChannels : X1E_AUDIO_OUT_CHANNELS)
                                  : (v->hasOut ? X1E_AUDIO_OUT_CHANNELS : v->inChannels);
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
            AudioObjectID list[4];
            const UInt32 n = deviceObjects(v, a->mScope, s == kAudioDevicePropertyStreams ? 1 : s == kAudioObjectPropertyControlList ? 2 : 0, list);
            return replyList(list, n, inDataSize, outDataSize, outData);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }

    case kRoleOutStream:
    case kRoleInStream: {
        const UInt32 ch = (role == kRoleOutStream) ? X1E_AUDIO_OUT_CHANNELS : v->inChannels;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, v->base);
        case kAudioObjectPropertyName:
            REPLY(CFStringRef, role == kRoleOutStream ? v->outName : v->inName);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioStreamPropertyIsActive:         REPLY(UInt32, 1);
        case kAudioStreamPropertyDirection:        REPLY(UInt32, role == kRoleInStream ? 1u : 0u);
        case kAudioStreamPropertyTerminalType:
            REPLY(UInt32, role == kRoleOutStream ? v->outTerminal : v->inTerminal);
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

    case kRoleVolume:
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, v->base);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioControlPropertyScope:           REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement:         REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue:  REPLY(Float32, v->volume);
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(v->volume));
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

    case kRoleMute:
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, v->base);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioControlPropertyScope:           REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement:         REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue:    REPLY(UInt32, v->muted ? 1u : 0u);
        default: return kAudioHardwareUnknownPropertyError;
        }

    default:
        return kAudioHardwareBadObjectError;
    }
}

/* ---- IO lifecycle & realtime mix/capture -------------------------------- */

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    pthread_mutex_lock(&gLock);
    Dev *v;
    OSStatus r = 0;
    if (roleOf(o, &v) != kRoleDevice) {
        r = kAudioHardwareBadObjectError;
    } else if (v->users == 0) {
        if (connectService() != 0 || !gControl) {
            r = kAudioHardwareNotRunningError;
        } else {
            (void)callSel(v->startSel[0]);
            (void)callSel(v->startSel[1]);
            const uint64_t host   = mach_absolute_time();
            const uint64_t anchor = gControl->out_anchor_host;
            v->zeroOrigin = (host > anchor && gHostTicksPerFrame > 0.0)
                                ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame)
                                : 0ULL;
            v->zeroSeed++;
        }
    }
    if (r == 0) v->users++;
    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d; (void)client;
    pthread_mutex_lock(&gLock);
    Dev *v;
    /* a device that was just unplugged is already stopped */
    if (roleOf(o, &v) == kRoleDevice && v->users > 0 && --v->users == 0) {
        (void)callSel(v->stopSel[0]);
        (void)callSel(v->stopSel[1]);
    }
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)d; (void)client;
    Dev *v;
    if (roleOf(o, &v) != kRoleDevice) return kAudioHardwareBadObjectError;
    if (!gControl || gHostTicksPerFrame <= 0.0) return kAudioHardwareNotRunningError;
    const uint64_t anchor = gControl->out_anchor_host;
    const uint64_t now    = mach_absolute_time();
    const Float64  period = gHostTicksPerFrame * (Float64)kZeroPeriod;
    const uint64_t origin = anchor + (uint64_t)((Float64)v->zeroOrigin * gHostTicksPerFrame);
    const uint64_t wraps  = (now > origin) ? (uint64_t)((Float64)(now - origin) / period) : 0ULL;
    *sampleTime = (Float64)(v->zeroOrigin + wraps * (uint64_t)kZeroPeriod);
    *hostTime   = origin + (uint64_t)((Float64)wraps * period);
    *seed       = 1ULL + v->zeroSeed;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                  UInt32 op, Boolean *will, Boolean *inPlace) {
    (void)d; (void)client;
    Dev *v;
    const Role role = roleOf(o, &v);
    *will    = role == kRoleDevice && ((op == kAudioServerPlugInIOOperationWriteMix && v->hasOut) ||
                                       (op == kAudioServerPlugInIOOperationReadInput && v->hasIn));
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
    if (!gControl || !mainBuf) return 0;
    Dev *v;
    const Role role = roleOf(stream, &v);
    if (role == kRoleNone && op == kAudioServerPlugInIOOperationReadInput) return kAudioHardwareBadObjectError;

    if (op == kAudioServerPlugInIOOperationWriteMix && role == kRoleOutStream && v->out) {
        const Float32 *src = (const Float32 *)mainBuf;
        uint64_t t = (uint64_t)info->mOutputTime.mSampleTime;
        const Float32 g = outputGain(v);
        for (UInt32 i = 0; i < frames; ++i, ++t) {
            const Float32 l = src[2u * i]      * g;
            const Float32 r = src[2u * i + 1u] * g;
            int16_t *dst = v->out + 2u * (t % X1E_AUDIO_RING_FRAMES);
            dst[0] = floatToS16((Float32)dst[0] / 32767.0f + l);
            dst[1] = floatToS16((Float32)dst[1] / 32767.0f + r);
        }
        if (t > *v->outWritten) *v->outWritten = t;
    } else if (op == kAudioServerPlugInIOOperationReadInput && role == kRoleInStream && v->in) {
        Float32 *dst = (Float32 *)mainBuf;
        uint64_t t = (uint64_t)info->mInputTime.mSampleTime;
        const uint64_t written = *v->inWritten;
        const UInt32 ch = v->inChannels;
        for (UInt32 i = 0; i < frames; ++i, ++t) {
            const Boolean have = t < written;
            const int16_t *src = v->in + ch * (t % X1E_AUDIO_RING_FRAMES);
            for (UInt32 c = 0; c < ch; ++c) dst[ch * i + c] = have ? (Float32)src[c] / 32768.0f : 0.0f;
        }
    }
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
void *X1EJack_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    if (gHostTicksPerFrame <= 0.0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        gHostTicksPerFrame = (1e9 / kRate) * (Float64)tb.denom / (Float64)tb.numer;
    }
    return &gInterfacePtr;
}
