/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_cmio_effects.mm: Comprehensive ASan/UBSan/TSan protocol state-machine unit tests
 * AND real Metal + Vision pixel-level end-to-end rendering verification for
 * CMIOExtension native stream-side video effects.
 *
 * Modes:
 *   Default (no args or --metallib <path>):
 *     Runs all protocol/state/concurrency unit tests + full Metal + Vision E2E pixel tests
 *     (420v 1280x720 and BGRA 1280x720).
 *   --unit-only:
 *     Runs protocol/state/concurrency tests only (ideal for fast TSan verification).
 */
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <Vision/Vision.h>
#import <dlfcn.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mach/mach_time.h>
#include <thread>
#include <vector>

#import "X1EVideoEffectsPipeline.h"
#import "X1EVideoEffectsState.h"

/* Standalone BT.709 video-range BGRA -> NV12 ('420v') converter for test buffer synthesis. */
static void convertBGRATo420v(const uint8_t *bgra, size_t srcPitch,
                              uint8_t *yPlane, size_t yPitch,
                              uint8_t *uvPlane, size_t uvPitch,
                              uint32_t width, uint32_t height)
{
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *srcRow = bgra + (size_t)y * srcPitch;
        uint8_t *yRow = yPlane + (size_t)y * yPitch;
        for (uint32_t x = 0; x < width; ++x) {
            const float b = (float)srcRow[x * 4u + 0u];
            const float g = (float)srcRow[x * 4u + 1u];
            const float r = (float)srcRow[x * 4u + 2u];
            const int yy = (int)std::llround(16.0f + (219.0f / 255.0f) * (0.2126f * r + 0.7152f * g + 0.0722f * b));
            yRow[x] = (uint8_t)std::clamp(yy, 16, 235);
        }
    }
    const uint32_t uvH = (height + 1u) >> 1;
    const uint32_t uvW = (width + 1u) >> 1;
    for (uint32_t cy = 0; cy < uvH; ++cy) {
        const uint32_t y0 = cy * 2u;
        const uint32_t y1 = std::min(y0 + 1u, height - 1u);
        const uint8_t *r0 = bgra + (size_t)y0 * srcPitch;
        const uint8_t *r1 = bgra + (size_t)y1 * srcPitch;
        uint8_t *uvRow = uvPlane + (size_t)cy * uvPitch;
        for (uint32_t cx = 0; cx < uvW; ++cx) {
            const uint32_t x0 = cx * 2u;
            const uint32_t x1 = std::min(x0 + 1u, width - 1u);
            const float b = 0.25f * ((float)r0[x0 * 4u + 0u] + (float)r0[x1 * 4u + 0u] +
                                     (float)r1[x0 * 4u + 0u] + (float)r1[x1 * 4u + 0u]);
            const float g = 0.25f * ((float)r0[x0 * 4u + 1u] + (float)r0[x1 * 4u + 1u] +
                                     (float)r1[x0 * 4u + 1u] + (float)r1[x1 * 4u + 1u]);
            const float r = 0.25f * ((float)r0[x0 * 4u + 2u] + (float)r0[x1 * 4u + 2u] +
                                     (float)r1[x0 * 4u + 2u] + (float)r1[x1 * 4u + 2u]);
            const int cb = (int)std::llround(128.0f + (224.0f / 255.0f) * (-0.114572f * r - 0.385428f * g + 0.5f * b));
            const int cr = (int)std::llround(128.0f + (224.0f / 255.0f) * (0.5f * r - 0.454153f * g - 0.045847f * b));
            uvRow[cx * 2u + 0u] = (uint8_t)std::clamp(cb, 16, 240);
            uvRow[cx * 2u + 1u] = (uint8_t)std::clamp(cr, 16, 240);
        }
    }
}

static std::atomic<int> g_checks{0};
static std::atomic<int> g_fails{0};

#define CHECK(cond) do { \
    g_checks.fetch_add(1, std::memory_order_relaxed); \
    if (!(cond)) { \
        g_fails.fetch_add(1, std::memory_order_relaxed); \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static double nowMs(void)
{
    static mach_timebase_info_data_t tb = { 0, 0 };
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

static BOOL fakeHasANE(id self, SEL _cmd)
{
    (void)self;
    (void)_cmd;
    return NO;
}

static CVPixelBufferRef makeTestPixelBuffer(uint32_t w, uint32_t h, OSType fmt)
{
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferWidthKey : @(w),
        (__bridge NSString *)kCVPixelBufferHeightKey : @(h),
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(fmt),
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey : @YES,
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    CVPixelBufferRef pb = NULL;
    CVPixelBufferCreate(kCFAllocatorDefault, w, h, fmt, (__bridge CFDictionaryRef)attrs, &pb);
    return pb;
}

static void fillSolidColor(CVPixelBufferRef pb, uint8_t r, uint8_t g, uint8_t b)
{
    const uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
    const uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
    const OSType fmt = CVPixelBufferGetPixelFormatType(pb);
    std::vector<uint8_t> bgra((size_t)w * h * 4u);
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        bgra[i * 4u + 0u] = b;
        bgra[i * 4u + 1u] = g;
        bgra[i * 4u + 2u] = r;
        bgra[i * 4u + 3u] = 255u;
    }
    CVPixelBufferLockBaseAddress(pb, 0);
    if (fmt == kCVPixelFormatType_32BGRA) {
        uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
        const size_t pitch = CVPixelBufferGetBytesPerRow(pb);
        for (uint32_t y = 0; y < h; ++y) {
            memcpy(dst + (size_t)y * pitch, bgra.data() + (size_t)y * w * 4u, (size_t)w * 4u);
        }
    } else {
        uint8_t *yPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        uint8_t *uvPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        convertBGRATo420v(bgra.data(), (size_t)w * 4u,
                                 yPlane, CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
                                 uvPlane, CVPixelBufferGetBytesPerRowOfPlane(pb, 1), w, h);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

/*
 * Build a synthetic 1280x720 portrait scene with:
 *   - High-frequency checkerboard background (ideal for measuring blur reduction & replacement)
 *   - Smooth warm-toned central subject silhouette (center rectangle/oval)
 * Also populates the corresponding exact foreground binary mask (256x192).
 */
static void fillPortraitTestScene(CVPixelBufferRef pb, std::vector<uint8_t> *outMask256x192)
{
    const uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
    const uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
    const OSType fmt = CVPixelBufferGetPixelFormatType(pb);

    std::vector<uint8_t> bgra((size_t)w * h * 4u);
    auto isFg = [&](float nx, float ny) -> bool {
        /* Centered person silhouette occupying middle third */
        const float dx = (nx - 0.5f) / 0.16f;
        const float dy = (ny - 0.55f) / 0.36f;
        return (dx * dx + dy * dy) <= 1.0f;
    };

    for (uint32_t y = 0; y < h; ++y) {
        const float ny = ((float)y + 0.5f) / (float)h;
        for (uint32_t x = 0; x < w; ++x) {
            const float nx = ((float)x + 0.5f) / (float)w;
            uint8_t r, g, b;
            if (isFg(nx, ny)) {
                /* Mid-tone subject with fine horizontal feature stripe to verify sharpness preservation */
                const bool stripe = ((y / 8u) % 2u) == 0u;
                r = stripe ? 175u : 135u;
                g = stripe ? 130u : 100u;
                b = stripe ? 110u : 85u;
            } else {
                /* High-contrast 16x16 checkerboard background (luma alternates ~215 and ~45) */
                const bool ck = (((x / 16u) ^ (y / 16u)) & 1u) != 0u;
                r = ck ? 220u : 40u;
                g = ck ? 215u : 45u;
                b = ck ? 210u : 55u;
            }
            uint8_t *p = bgra.data() + ((size_t)y * w + x) * 4u;
            p[0] = b; p[1] = g; p[2] = r; p[3] = 255u;
        }
    }

    CVPixelBufferLockBaseAddress(pb, 0);
    if (fmt == kCVPixelFormatType_32BGRA) {
        uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
        const size_t pitch = CVPixelBufferGetBytesPerRow(pb);
        for (uint32_t y = 0; y < h; ++y) {
            memcpy(dst + (size_t)y * pitch, bgra.data() + (size_t)y * w * 4u, (size_t)w * 4u);
        }
    } else {
        uint8_t *yPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        uint8_t *uvPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        convertBGRATo420v(bgra.data(), (size_t)w * 4u,
                                 yPlane, CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
                                 uvPlane, CVPixelBufferGetBytesPerRowOfPlane(pb, 1), w, h);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);

    if (outMask256x192) {
        outMask256x192->assign(256u * 192u, 0u);
        for (uint32_t y = 0; y < 192u; ++y) {
            const float ny = ((float)y + 0.5f) / 192.0f;
            for (uint32_t x = 0; x < 256u; ++x) {
                const float nx = ((float)x + 0.5f) / 256.0f;
                (*outMask256x192)[(size_t)y * 256u + x] = isFg(nx, ny) ? 255u : 0u;
            }
        }
    }
}

struct RgbStats {
    double meanR, meanG, meanB, meanLuma;
    double meanGrad; /* mean |L(x+1)-L(x)| + |L(y+1)-L(y)| */
};

static std::vector<uint8_t> readPixelBufferAsRGB(CVPixelBufferRef pb, uint32_t *outW, uint32_t *outH)
{
    const uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
    const uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
    if (outW) *outW = w;
    if (outH) *outH = h;
    std::vector<uint8_t> rgb((size_t)w * h * 3u, 0u);
    const OSType fmt = CVPixelBufferGetPixelFormatType(pb);

    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    if (fmt == kCVPixelFormatType_32BGRA) {
        const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
        const size_t pitch = CVPixelBufferGetBytesPerRow(pb);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *row = base + (size_t)y * pitch;
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t *o = rgb.data() + ((size_t)y * w + x) * 3u;
                o[0] = row[x * 4u + 2u];
                o[1] = row[x * 4u + 1u];
                o[2] = row[x * 4u + 0u];
            }
        }
    } else {
        const uint8_t *yPlane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        const uint8_t *uvPlane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        const size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        const size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *yRow = yPlane + (size_t)y * yPitch;
            const uint8_t *uvRow = uvPlane + (size_t)(y >> 1) * uvPitch;
            for (uint32_t x = 0; x < w; ++x) {
                const float yy = ((float)yRow[x] - 16.0f) * (255.0f / 219.0f);
                const float cb = ((float)uvRow[x & ~1u] - 128.0f) * (255.0f / 224.0f);
                const float cr = ((float)uvRow[(x & ~1u) + 1u] - 128.0f) * (255.0f / 224.0f);
                int r = (int)std::llround(yy + 1.5748f * cr);
                int g = (int)std::llround(yy - 0.1873f * cb - 0.4681f * cr);
                int b = (int)std::llround(yy + 1.8556f * cb);
                uint8_t *o = rgb.data() + ((size_t)y * w + x) * 3u;
                o[0] = (uint8_t)std::clamp(r, 0, 255);
                o[1] = (uint8_t)std::clamp(g, 0, 255);
                o[2] = (uint8_t)std::clamp(b, 0, 255);
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return rgb;
}

static RgbStats computeRegionStats(const std::vector<uint8_t> &rgb, uint32_t w, uint32_t h,
                                   uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    double sr = 0, sg = 0, sb = 0, sl = 0, sgrad = 0;
    uint64_t cnt = 0, gcnt = 0;
    auto lumaAt = [&](uint32_t x, uint32_t y) -> double {
        const uint8_t *p = rgb.data() + ((size_t)y * w + x) * 3u;
        return 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
    };
    for (uint32_t y = y0; y < y1 && y < h; ++y) {
        for (uint32_t x = x0; x < x1 && x < w; ++x) {
            const uint8_t *p = rgb.data() + ((size_t)y * w + x) * 3u;
            sr += p[0]; sg += p[1]; sb += p[2];
            const double L = 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2];
            sl += L;
            ++cnt;
            if (x + 1u < x1 && y + 1u < y1 && x + 1u < w && y + 1u < h) {
                sgrad += std::fabs(lumaAt(x + 1u, y) - L) + std::fabs(lumaAt(x, y + 1u) - L);
                ++gcnt;
            }
        }
    }
    RgbStats st = { 0, 0, 0, 0, 0 };
    if (cnt > 0) {
        st.meanR = sr / cnt; st.meanG = sg / cnt; st.meanB = sb / cnt; st.meanLuma = sl / cnt;
    }
    if (gcnt > 0) st.meanGrad = sgrad / gcnt;
    return st;
}

static double meanAbsDiff(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b)
{
    if (a.size() != b.size() || a.empty()) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < a.size(); ++i) sum += std::fabs((double)a[i] - (double)b[i]);
    return sum / (double)a.size();
}

static double regionMeanAbsDiff(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b,
                                uint32_t w, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    double sum = 0.0;
    uint64_t cnt = 0;
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = x0; x < x1; ++x) {
            const size_t idx = ((size_t)y * w + x) * 3u;
            sum += std::fabs((double)a[idx + 0] - (double)b[idx + 0]);
            sum += std::fabs((double)a[idx + 1] - (double)b[idx + 1]);
            sum += std::fabs((double)a[idx + 2] - (double)b[idx + 2]);
            cnt += 3u;
        }
    }
    return cnt ? sum / (double)cnt : 0.0;
}

/* --------------------------------------------------------------------------
 * Part A: Protocol constants, state machine, clamping, reactions & concurrency
 * -------------------------------------------------------------------------- */
static void test_exported_symbol_alignment(void)
{
    void *cmio = dlopen("/System/Library/Frameworks/CoreMediaIO.framework/CoreMediaIO", RTLD_NOW);
    CHECK(cmio != NULL);
    struct SymPair { const char *sym; CMIOExtensionProperty prop; };
    const SymPair pairs[] = {
        { "CMIOExtensionPropertyStreamPortraitEffectEnabled",            kX1ECmioPropPortraitEffectEnabled },
        { "CMIOExtensionPropertyStreamPortraitEffectActive",             kX1ECmioPropPortraitEffectActive },
        { "CMIOExtensionPropertyStreamPortraitEffectAperture",           kX1ECmioPropPortraitEffectAperture },
        { "CMIOExtensionPropertyStreamStudioLightingEnabled",            kX1ECmioPropStudioLightingEnabled },
        { "CMIOExtensionPropertyStreamStudioLightingActive",             kX1ECmioPropStudioLightingActive },
        { "CMIOExtensionPropertyStreamStudioLightingIntensity",          kX1ECmioPropStudioLightingIntensity },
        { "CMIOExtensionPropertyStreamBackgroundReplacementEnabled",     kX1ECmioPropBackgroundReplacementEnabled },
        { "CMIOExtensionPropertyStreamBackgroundReplacementActive",      kX1ECmioPropBackgroundReplacementActive },
        { "CMIOExtensionPropertyStreamBackgroundReplacementPixelBuffer", kX1ECmioPropBackgroundReplacementPixelBuffer },
        { "CMIOExtensionPropertyStreamReactionEffectsEnabled",           kX1ECmioPropReactionEffectsEnabled },
        { "CMIOExtensionPropertyStreamReactionEffectsActive",            kX1ECmioPropReactionEffectsActive },
        { "CMIOExtensionPropertyStreamGesturesEnabled",                  kX1ECmioPropGesturesEnabled },
        { "CMIOExtensionPropertyStreamSuppressedGesturesEnabled",        kX1ECmioPropSuppressedGesturesEnabled },
        { "CMIOExtensionPropertyStreamReactionsInProgress",              kX1ECmioPropReactionsInProgress },
        { "CMIOExtensionPropertyStreamSuppressedGesture",                kX1ECmioPropSuppressedGesture },
        { "CMIOExtensionPropertyStreamSuppressVideoEffects",             kX1ECmioPropSuppressVideoEffects },
    };
    for (const SymPair &sp : pairs) {
        void *ptr = dlsym(cmio, sp.sym);
        CHECK(ptr != NULL);
        if (ptr) {
            NSString *rtVal = *(__unsafe_unretained NSString **)ptr;
            CHECK(rtVal != nil && [rtVal isEqualToString:sp.prop]);
        }
    }
    CHECK([kX1EReactionTypeThumbsUp isEqualToString:AVCaptureReactionTypeThumbsUp]);
    CHECK([kX1EReactionTypeThumbsDown isEqualToString:AVCaptureReactionTypeThumbsDown]);
    CHECK([kX1EReactionTypeBalloons isEqualToString:AVCaptureReactionTypeBalloons]);
    CHECK([kX1EReactionTypeHeart isEqualToString:AVCaptureReactionTypeHeart]);
    CHECK([kX1EReactionTypeFireworks isEqualToString:AVCaptureReactionTypeFireworks]);
    CHECK([kX1EReactionTypeRain isEqualToString:AVCaptureReactionTypeRain]);
    CHECK([kX1EReactionTypeConfetti isEqualToString:AVCaptureReactionTypeConfetti]);
    CHECK([kX1EReactionTypeLasers isEqualToString:AVCaptureReactionTypeLasers]);
    CHECK([X1EVideoEffectsState availableProperties].count == 16u);
    printf("  [A1] 16 CoreMediaIO property symbols + 8 AVCaptureReactionType symbols verified\n");
}

static void test_state_machine_and_clamping(void)
{
    @autoreleasepool {
        X1EVideoEffectsState *st = [X1EVideoEffectsState new];
        NSSet<CMIOExtensionProperty> *all = [X1EVideoEffectsState availableProperties];

        /* 1. Default values */
        CMIOExtensionStreamProperties *rd = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [st fillStreamProperties:rd forRequested:all nowSeconds:10.0];
        NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *d = rd.propertiesDictionary;
        CHECK(d.count == 16u);
        CHECK([d[kX1ECmioPropPortraitEffectEnabled].value boolValue] == NO);
        CHECK([d[kX1ECmioPropPortraitEffectActive].value boolValue] == NO);
        CHECK(fabsf([d[kX1ECmioPropPortraitEffectAperture].value floatValue] - 4.5f) < 1e-4f);
        CHECK([d[kX1ECmioPropStudioLightingEnabled].value boolValue] == NO);
        CHECK([d[kX1ECmioPropStudioLightingActive].value boolValue] == NO);
        CHECK(fabsf([d[kX1ECmioPropStudioLightingIntensity].value floatValue] - 0.5f) < 1e-4f);
        CHECK([d[kX1ECmioPropBackgroundReplacementEnabled].value boolValue] == NO);
        CHECK([d[kX1ECmioPropBackgroundReplacementActive].value boolValue] == NO);
        CHECK(d[kX1ECmioPropBackgroundReplacementPixelBuffer].value == nil);
        CHECK([d[kX1ECmioPropReactionEffectsEnabled].value boolValue] == NO);
        CHECK([d[kX1ECmioPropReactionEffectsActive].value boolValue] == NO);
        CHECK([d[kX1ECmioPropGesturesEnabled].value boolValue] == NO);
        CHECK([d[kX1ECmioPropSuppressedGesturesEnabled].value boolValue] == NO);
        CHECK([d[kX1ECmioPropSuppressVideoEffects].value boolValue] == NO);
        CHECK([d[kX1ECmioPropReactionsInProgress].value isKindOfClass:[NSArray class]] &&
              [(NSArray *)d[kX1ECmioPropReactionsInProgress].value count] == 0u);
        /* SuppressedGesture must be NSNumber @(0) matching 26C62 CoreMediaIO GetPropertyData. */
        CHECK([d[kX1ECmioPropSuppressedGesture].value isKindOfClass:[NSNumber class]] &&
              [d[kX1ECmioPropSuppressedGesture].value intValue] == 0);
        CHECK(d[kX1ECmioPropPortraitEffectActive].attributes.readOnly == YES);
        CHECK(d[kX1ECmioPropPortraitEffectAperture].attributes.readOnly == NO);

        /* ReactionEffectsEnabled == NO must reject enqueueReactionEffect: and NOT publish ReactionsInProgress. */
        NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *disCh = nil;
        CHECK([st enqueueReactionEffect:kX1EReactionTypeBalloons nowSeconds:10.0 changedOut:&disCh] ==
              kCMIOHardwareIllegalOperationError);
        CHECK(disCh == nil);
        X1EVideoEffectsSnapshot disSnap;
        [st copySnapshotAtSeconds:10.0 outSnapshot:&disSnap expiredChangedOut:nil];
        CHECK(disSnap.activeReactionCount == 0u);
        CHECK(!x1eVideoEffectsNeedsProcessing(&disSnap));
        x1eVideoEffectsSnapshotRelease(&disSnap);

        /* Snapshot with all effects OFF must report needsProcessing == false */
        X1EVideoEffectsSnapshot snap;
        [st copySnapshotAtSeconds:10.0 outSnapshot:&snap expiredChangedOut:nil];
        CHECK(!x1eVideoEffectsNeedsProcessing(&snap));
        x1eVideoEffectsSnapshotRelease(&snap);

        /* 2. Enable Portrait/Studio/BgReplace/Reactions -> *Active synchronously flips to YES */
        CMIOExtensionStreamProperties *wr = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [wr setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES] forProperty:kX1ECmioPropPortraitEffectEnabled];
        [wr setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES] forProperty:kX1ECmioPropStudioLightingEnabled];
        [wr setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES] forProperty:kX1ECmioPropBackgroundReplacementEnabled];
        [wr setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES] forProperty:kX1ECmioPropReactionEffectsEnabled];
        [wr setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES] forProperty:kX1ECmioPropGesturesEnabled];
        [wr setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES] forProperty:kX1ECmioPropSuppressedGesturesEnabled];
        NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *changed = nil;
        NSError *err = nil;
        CHECK([st applyStreamProperties:wr nowSeconds:10.0 changedOut:&changed error:&err] && err == nil);
        CHECK([changed[kX1ECmioPropPortraitEffectActive].value boolValue] == YES);
        CHECK([changed[kX1ECmioPropStudioLightingActive].value boolValue] == YES);
        CHECK([changed[kX1ECmioPropBackgroundReplacementActive].value boolValue] == YES);
        CHECK([changed[kX1ECmioPropReactionEffectsActive].value boolValue] == YES);

        /* 3. SuppressVideoEffects = YES -> all *Active synchronously flip to NO & needsProcessing == false */
        CMIOExtensionStreamProperties *supOn = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [supOn setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES] forProperty:kX1ECmioPropSuppressVideoEffects];
        CHECK([st applyStreamProperties:supOn nowSeconds:11.0 changedOut:&changed error:&err]);
        CHECK([changed[kX1ECmioPropPortraitEffectActive].value boolValue] == NO);
        CHECK([changed[kX1ECmioPropStudioLightingActive].value boolValue] == NO);
        CHECK([changed[kX1ECmioPropBackgroundReplacementActive].value boolValue] == NO);
        CHECK([changed[kX1ECmioPropReactionEffectsActive].value boolValue] == NO);
        [st copySnapshotAtSeconds:11.0 outSnapshot:&snap expiredChangedOut:nil];
        CHECK(!x1eVideoEffectsNeedsProcessing(&snap));
        x1eVideoEffectsSnapshotRelease(&snap);

        /* Unsuppress -> all *Active restore to YES */
        CMIOExtensionStreamProperties *supOff = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [supOff setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@NO] forProperty:kX1ECmioPropSuppressVideoEffects];
        CHECK([st applyStreamProperties:supOff nowSeconds:12.0 changedOut:&changed error:&err]);
        CHECK([changed[kX1ECmioPropPortraitEffectActive].value boolValue] == YES);
        CHECK([changed[kX1ECmioPropStudioLightingActive].value boolValue] == YES);

        /* 4. Boundary clamping + NaN rejection */
        CMIOExtensionStreamProperties *clLo = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [clLo setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(0.2f)] forProperty:kX1ECmioPropPortraitEffectAperture];
        [clLo setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(-0.5f)] forProperty:kX1ECmioPropStudioLightingIntensity];
        CHECK([st applyStreamProperties:clLo nowSeconds:12.0 changedOut:&changed error:&err]);
        CHECK(fabsf([changed[kX1ECmioPropPortraitEffectAperture].value floatValue] - 1.4f) < 1e-5f);
        CHECK(fabsf([changed[kX1ECmioPropStudioLightingIntensity].value floatValue] - 0.0f) < 1e-5f);

        CMIOExtensionStreamProperties *clHi = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [clHi setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(99.0f)] forProperty:kX1ECmioPropPortraitEffectAperture];
        [clHi setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(3.5f)] forProperty:kX1ECmioPropStudioLightingIntensity];
        CHECK([st applyStreamProperties:clHi nowSeconds:12.0 changedOut:&changed error:&err]);
        CHECK(fabsf([changed[kX1ECmioPropPortraitEffectAperture].value floatValue] - 16.0f) < 1e-5f);
        CHECK(fabsf([changed[kX1ECmioPropStudioLightingIntensity].value floatValue] - 1.0f) < 1e-5f);

        CMIOExtensionStreamProperties *nanP = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [nanP setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(NAN)] forProperty:kX1ECmioPropPortraitEffectAperture];
        err = nil;
        CHECK(![st validateStreamProperties:nanP error:&err] && err != nil);
        err = nil;
        CHECK(![st applyStreamProperties:nanP nowSeconds:12.0 changedOut:&changed error:&err] && err != nil);

        /* +INFINITY and -INFINITY must be rejected with paramErr for both aperture and intensity. */
        const double badFloats[] = { INFINITY, -INFINITY, NAN };
        for (double bf : badFloats) {
            CMIOExtensionStreamProperties *infAp = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
            [infAp setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(bf)]
                        forProperty:kX1ECmioPropPortraitEffectAperture];
            err = nil;
            CHECK(![st validateStreamProperties:infAp error:&err] && err != nil);
            err = nil;
            CHECK(![st applyStreamProperties:infAp nowSeconds:12.0 changedOut:&changed error:&err] && err != nil);

            CMIOExtensionStreamProperties *infIn = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
            [infIn setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(bf)]
                        forProperty:kX1ECmioPropStudioLightingIntensity];
            err = nil;
            CHECK(![st validateStreamProperties:infIn error:&err] && err != nil);
            err = nil;
            CHECK(![st applyStreamProperties:infIn nowSeconds:12.0 changedOut:&changed error:&err] && err != nil);
        }

        /* 5. BackgroundReplacementPixelBuffer retain/replace/nil release */
        CVPixelBufferRef bg1 = makeTestPixelBuffer(64, 64, kCVPixelFormatType_32BGRA);
        CVPixelBufferRef bg2 = makeTestPixelBuffer(64, 64, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        CMIOExtensionStreamProperties *setBg1 = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [setBg1 setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:(__bridge id)bg1]
                     forProperty:kX1ECmioPropBackgroundReplacementPixelBuffer];
        CHECK([st applyStreamProperties:setBg1 nowSeconds:13.0 changedOut:&changed error:&err]);
        [st copySnapshotAtSeconds:13.0 outSnapshot:&snap expiredChangedOut:nil];
        CHECK(snap.backgroundPixelBuffer == bg1);
        x1eVideoEffectsSnapshotRelease(&snap);

        CMIOExtensionStreamProperties *setBg2 = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [setBg2 setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:(__bridge id)bg2]
                     forProperty:kX1ECmioPropBackgroundReplacementPixelBuffer];
        CHECK([st applyStreamProperties:setBg2 nowSeconds:13.0 changedOut:&changed error:&err]);
        [st copySnapshotAtSeconds:13.0 outSnapshot:&snap expiredChangedOut:nil];
        CHECK(snap.backgroundPixelBuffer == bg2);
        x1eVideoEffectsSnapshotRelease(&snap);

        CMIOExtensionStreamProperties *clrBg = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [clrBg setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:nil]
                    forProperty:kX1ECmioPropBackgroundReplacementPixelBuffer];
        CHECK([st applyStreamProperties:clrBg nowSeconds:13.0 changedOut:&changed error:&err]);
        [st copySnapshotAtSeconds:13.0 outSnapshot:&snap expiredChangedOut:nil];
        CHECK(snap.backgroundPixelBuffer == NULL);
        x1eVideoEffectsSnapshotRelease(&snap);
        CVPixelBufferRelease(bg1);
        CVPixelBufferRelease(bg2);

        /* 6. All 8 reactions enqueue, ReactionsInProgress dict format, invalid rejection & expiration */
        NSArray<NSString *> *allReactions = @[
            kX1EReactionTypeThumbsUp, kX1EReactionTypeThumbsDown, kX1EReactionTypeBalloons,
            kX1EReactionTypeHeart, kX1EReactionTypeFireworks, kX1EReactionTypeRain,
            kX1EReactionTypeConfetti, kX1EReactionTypeLasers,
        ];
        [st setReactionDurationOverride:1.0];
        CHECK([st enqueueReactionEffect:@"ReactionInvalid" nowSeconds:20.0 changedOut:&changed] == paramErr);
        CHECK([st enqueueReactionEffect:nil nowSeconds:20.0 changedOut:&changed] == paramErr);
        for (NSUInteger i = 0; i < allReactions.count; ++i) {
            CHECK([st enqueueReactionEffect:allReactions[i] nowSeconds:20.0 + 0.05 * (double)i changedOut:&changed] == noErr);
            NSArray *inProg = changed[kX1ECmioPropReactionsInProgress].value;
            CHECK(inProg.count == i + 1u);
            NSDictionary *lastEntry = inProg.lastObject;
            CHECK([lastEntry[@"ReactionType"] isEqualToString:allReactions[i]]);
            CHECK([lastEntry[@"StartTime"] isKindOfClass:[NSNumber class]]);
        }
        /* Prune after all 8 expire */
        NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *expChanged = nil;
        CHECK([st pruneExpiredReactionsAtSeconds:25.0 changedOut:&expChanged] == YES);
        NSArray *afterExp = expChanged[kX1ECmioPropReactionsInProgress].value;
        CHECK(afterExp != nil && afterExp.count == 0u);
        CHECK([st pruneExpiredReactionsAtSeconds:25.5 changedOut:&expChanged] == NO);

        /* Disabling ReactionEffectsEnabled or enabling SuppressVideoEffects mid-reaction
         * must synchronously clear active reactions and publish ReactionsInProgress = @[]. */
        CHECK([st enqueueReactionEffect:kX1EReactionTypeBalloons nowSeconds:30.0 changedOut:&changed] == noErr);
        CHECK([st enqueueReactionEffect:kX1EReactionTypeHeart nowSeconds:30.1 changedOut:&changed] == noErr);
        CMIOExtensionStreamProperties *disReact = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [disReact setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@NO]
                       forProperty:kX1ECmioPropReactionEffectsEnabled];
        CHECK([st applyStreamProperties:disReact nowSeconds:30.2 changedOut:&changed error:&err]);
        CHECK([changed[kX1ECmioPropReactionEffectsActive].value boolValue] == NO);
        CHECK([changed[kX1ECmioPropReactionsInProgress].value isKindOfClass:[NSArray class]] &&
              [(NSArray *)changed[kX1ECmioPropReactionsInProgress].value count] == 0u);
        CHECK([st enqueueReactionEffect:kX1EReactionTypeConfetti nowSeconds:30.3 changedOut:&changed] ==
              kCMIOHardwareIllegalOperationError);

        /* Re-enable, enqueue, then suppress -> must also clear ReactionsInProgress immediately. */
        CMIOExtensionStreamProperties *enReact = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [enReact setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES]
                      forProperty:kX1ECmioPropReactionEffectsEnabled];
        CHECK([st applyStreamProperties:enReact nowSeconds:31.0 changedOut:&changed error:&err]);
        CHECK([st enqueueReactionEffect:kX1EReactionTypeLasers nowSeconds:31.1 changedOut:&changed] == noErr);
        CMIOExtensionStreamProperties *supNow = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
        [supNow setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES]
                     forProperty:kX1ECmioPropSuppressVideoEffects];
        CHECK([st applyStreamProperties:supNow nowSeconds:31.2 changedOut:&changed error:&err]);
        CHECK([changed[kX1ECmioPropReactionsInProgress].value isKindOfClass:[NSArray class]] &&
              [(NSArray *)changed[kX1ECmioPropReactionsInProgress].value count] == 0u);

        printf("  [A2] State machine, *Active/Suppress linkage, clamping, non-finite & reaction gating: OK\n");
    }
}

static void test_multithreaded_concurrency_tsan(void)
{
    @autoreleasepool {
        X1EVideoEffectsState *st = [X1EVideoEffectsState new];
        [st setReactionDurationOverride:0.05];
        CVPixelBufferRef bgA = makeTestPixelBuffer(64, 64, kCVPixelFormatType_32BGRA);
        CVPixelBufferRef bgB = makeTestPixelBuffer(64, 64, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);

        NSArray<NSString *> *reactions = @[
            kX1EReactionTypeThumbsUp, kX1EReactionTypeThumbsDown, kX1EReactionTypeBalloons,
            kX1EReactionTypeHeart, kX1EReactionTypeFireworks, kX1EReactionTypeRain,
            kX1EReactionTypeConfetti, kX1EReactionTypeLasers,
        ];

        std::atomic<bool> stop{false};
        std::vector<std::thread> threads;

        /* 2 threads toggling effects & aperture/intensity & SuppressVideoEffects */
        for (int t = 0; t < 2; ++t) {
            threads.emplace_back([&, t]() {
                @autoreleasepool {
                    for (int i = 0; i < 1500; ++i) {
                        CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
                        [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@((i + t) % 2 == 0)]
                                forProperty:kX1ECmioPropPortraitEffectEnabled];
                        [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(1.4f + (float)(i % 15))]
                                forProperty:kX1ECmioPropPortraitEffectAperture];
                        [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@((i % 3) == 0)]
                                forProperty:kX1ECmioPropStudioLightingEnabled];
                        [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@((float)(i % 10) / 10.0f)]
                                forProperty:kX1ECmioPropStudioLightingIntensity];
                        [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@((i % 7) == 0)]
                                forProperty:kX1ECmioPropSuppressVideoEffects];
                        NSDictionary *ch = nil;
                        CHECK([st applyStreamProperties:p nowSeconds:100.0 + i * 0.001 changedOut:&ch error:nil]);
                    }
                }
            });
        }

        /* 2 threads rapidly swapping & clearing BackgroundReplacementPixelBuffer */
        for (int t = 0; t < 2; ++t) {
            threads.emplace_back([&, t]() {
                @autoreleasepool {
                    for (int i = 0; i < 1500; ++i) {
                        CMIOExtensionStreamProperties *p = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
                        id v = ((i + t) % 3 == 0) ? nil : (((i + t) % 3 == 1) ? (__bridge id)bgA : (__bridge id)bgB);
                        [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:v]
                                forProperty:kX1ECmioPropBackgroundReplacementPixelBuffer];
                        [p setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(v != nil)]
                                forProperty:kX1ECmioPropBackgroundReplacementEnabled];
                        NSDictionary *ch = nil;
                        CHECK([st applyStreamProperties:p nowSeconds:100.0 + i * 0.001 changedOut:&ch error:nil]);
                    }
                }
            });
        }

        /* 2 threads enqueuing reactions concurrently */
        for (int t = 0; t < 2; ++t) {
            threads.emplace_back([&, t]() {
                @autoreleasepool {
                    for (int i = 0; i < 1500; ++i) {
                        CMIOExtensionStreamProperties *en = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
                        [en setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@((i % 5) != 0)]
                                 forProperty:kX1ECmioPropReactionEffectsEnabled];
                        NSDictionary *ch = nil;
                        CHECK([st applyStreamProperties:en nowSeconds:100.0 + i * 0.002 changedOut:&ch error:nil]);
                        (void)[st enqueueReactionEffect:reactions[(NSUInteger)((i + t) % 8)]
                                             nowSeconds:100.0 + i * 0.002
                                             changedOut:&ch];
                    }
                }
            });
        }

        /* 2 reader threads simulating 30 fps frame capture loop snapshotting state */
        for (int t = 0; t < 2; ++t) {
            threads.emplace_back([&]() {
                @autoreleasepool {
                    int iter = 0;
                    while (!stop.load(std::memory_order_relaxed)) {
                        X1EVideoEffectsSnapshot snap;
                        NSDictionary *exp = nil;
                        [st copySnapshotAtSeconds:100.0 + (++iter) * 0.001 outSnapshot:&snap expiredChangedOut:&exp];
                        if (snap.suppressVideoEffects) {
                            CHECK(!x1eVideoEffectsNeedsProcessing(&snap));
                            CHECK(!snap.portraitActive && !snap.studioLightActive &&
                                  !snap.backgroundReplacementActive && !snap.reactionEffectsActive);
                        }
                        if (snap.backgroundPixelBuffer) {
                            CHECK(CVPixelBufferGetWidth(snap.backgroundPixelBuffer) == 64u);
                        }
                        x1eVideoEffectsSnapshotRelease(&snap);
                    }
                }
            });
        }

        for (size_t i = 0; i < 6; ++i) threads[i].join();
        stop.store(true, std::memory_order_relaxed);
        for (size_t i = 6; i < threads.size(); ++i) threads[i].join();

        CVPixelBufferRelease(bgA);
        CVPixelBufferRelease(bgB);
        printf("  [A3] 8-thread concurrent property/BG-buffer/reaction/snapshot stress: OK\n");
    }
}

/* --------------------------------------------------------------------------
 * Part C: Lifecycle, Concurrency, and Edge-Case Regression Suite
 * -------------------------------------------------------------------------- */
static void test_dealloc_inflight_vision_100x(NSString *metallibPath)
{
    @autoreleasepool {
        CVPixelBufferRef srcPb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        CVPixelBufferRef dstPb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        fillPortraitTestScene(srcPb, nullptr);

        X1EVideoEffectsSnapshot snap;
        memset(&snap, 0, sizeof(snap));
        snap.portraitEnabled = true;
        snap.portraitActive = true;
        snap.portraitAperture = 2.8f;

        /* 100 rounds: launch async Vision segmentation and immediately drop last strong reference
         * (alternating implicit dealloc while in-flight on _segQueue and explicit invalidate()). */
        const int totalRounds = 100;
        const int batchSize = 5;
        for (int base = 0; base < totalRounds; base += batchSize) {
            @autoreleasepool {
                for (int k = 0; k < batchSize && (base + k) < totalRounds; ++k) {
                    const int idx = base + k;
                    @autoreleasepool {
                        X1EVideoEffectsPipeline *p = [[X1EVideoEffectsPipeline alloc] initWithMetallibPath:metallibPath];
                        CHECK(p != nil);
                        if (p) {
                            CHECK([p processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&snap nowSeconds:1.0 + idx * 0.01]);
                            if ((idx % 4) == 0) {
                                /* Explicit invalidate path (used by X1ECameraExtension stream stop). */
                                [p invalidate];
                            } else if ((idx % 4) == 1) {
                                /* Brief 1 ms sleep to land squarely mid-Vision so _segQueue drops last strongSelf. */
                                usleep(1000);
                            }
                            /* Implicit release while Vision may be queued or running on _segQueue. */
                            p = nil;
                        }
                    }
                }
            }
        }
        /* Allow any detached in-flight Vision blocks to complete cleanly before process exit. */
        usleep(120000);
        CVPixelBufferRelease(dstPb);
        CVPixelBufferRelease(srcPb);
        printf("  [C1] In-flight Vision dealloc/invalidate 100 rounds: OK (0 SIGTRAP, 0 UAF)\n");
    }
}

static void test_concurrent_reset_and_render_tsan(X1EVideoEffectsPipeline *pipe)
{
    @autoreleasepool {
        CVPixelBufferRef srcPb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        CVPixelBufferRef dstPb = makeTestPixelBuffer(640, 360, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        std::vector<uint8_t> mask256;
        fillPortraitTestScene(srcPb, &mask256);
        [pipe setTestMaskData:mask256.data() width:256u height:192u];

        X1EVideoEffectsSnapshot snap;
        memset(&snap, 0, sizeof(snap));
        snap.portraitEnabled = true;
        snap.portraitActive = true;
        snap.portraitAperture = 2.8f;

        std::atomic<bool> stop{false};
        std::thread resetter([&]() {
            @autoreleasepool {
                while (!stop.load(std::memory_order_relaxed)) {
                    [pipe resetTemporalState];
                    std::this_thread::yield();
                }
            }
        });

        for (int i = 0; i < 30; ++i) {
            CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&snap nowSeconds:70.0 + i * 0.033]);
        }
        stop.store(true, std::memory_order_relaxed);
        resetter.join();

        /* Verify releaseWorkingTextures + seamless re-allocation on next frame. */
        [pipe releaseWorkingTextures];
        CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&snap nowSeconds:72.0]);

        CVPixelBufferRelease(dstPb);
        CVPixelBufferRelease(srcPb);
        printf("  [C2] Concurrent resetTemporalState + render + working-texture release: OK\n");
    }
}

static void test_odd_420v_edges_and_fullrange_bg(X1EVideoEffectsPipeline *pipe)
{
    @autoreleasepool {
        struct OddCase { uint32_t w; uint32_t h; };
        const OddCase cases[] = { { 855u, 481u }, { 641u, 481u }, { 17u, 17u } };

        /* Odd-dimension 420v replacement background (855x481) filled with valid teal. */
        CVPixelBufferRef oddBg = makeTestPixelBuffer(855u, 481u, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        CHECK(oddBg != NULL);
        if (oddBg) {
            CVPixelBufferLockBaseAddress(oddBg, 0);
            const size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(oddBg, 0);
            const size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(oddBg, 1);
            const size_t uvW = CVPixelBufferGetWidthOfPlane(oddBg, 1);
            const size_t uvH = CVPixelBufferGetHeightOfPlane(oddBg, 1);
            uint8_t *yp = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(oddBg, 0);
            uint8_t *uvp = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(oddBg, 1);
            for (size_t y = 0; y < 481u; ++y) memset(yp + y * yPitch, 150, 855u);
            for (size_t y = 0; y < uvH; ++y) {
                for (size_t x = 0; x < uvW; ++x) {
                    uvp[y * uvPitch + x * 2u + 0u] = 155u;
                    uvp[y * uvPitch + x * 2u + 1u] = 90u;
                }
            }
            CVPixelBufferUnlockBaseAddress(oddBg, 0);
        }

        std::vector<uint8_t> halfMask(256u * 192u, 0u);
        for (uint32_t y = 48u; y < 144u; ++y) {
            for (uint32_t x = 64u; x < 192u; ++x) {
                halfMask[(size_t)y * 256u + x] = 255u;
            }
        }
        [pipe setTestMaskData:halfMask.data() width:256u height:192u];

        for (const OddCase &oc : cases) {
            CVPixelBufferRef srcPb = makeTestPixelBuffer(oc.w, oc.h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            CVPixelBufferRef dstPb = makeTestPixelBuffer(oc.w, oc.h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            CHECK(srcPb != NULL && dstPb != NULL);
            if (!srcPb || !dstPb) continue;

            /* Fill src with valid legal BT.709 mid-gray; fill dst with 0xEE (238 > 235) canary! */
            CVPixelBufferLockBaseAddress(srcPb, 0);
            {
                const size_t yp = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
                const size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);
                const size_t uvw = CVPixelBufferGetWidthOfPlane(srcPb, 1);
                const size_t uvh = CVPixelBufferGetHeightOfPlane(srcPb, 1);
                uint8_t *ybase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(srcPb, 0);
                uint8_t *uvbase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(srcPb, 1);
                for (uint32_t y = 0; y < oc.h; ++y) memset(ybase + (size_t)y * yp, 120, oc.w);
                for (size_t y = 0; y < uvh; ++y) memset(uvbase + y * uvp, 128, uvw * 2u);
            }
            CVPixelBufferUnlockBaseAddress(srcPb, 0);

            CVPixelBufferLockBaseAddress(dstPb, 0);
            {
                const size_t yp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 0);
                const size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 1);
                const size_t uvw = CVPixelBufferGetWidthOfPlane(dstPb, 1);
                const size_t uvh = CVPixelBufferGetHeightOfPlane(dstPb, 1);
                uint8_t *ybase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dstPb, 0);
                uint8_t *uvbase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dstPb, 1);
                for (uint32_t y = 0; y < oc.h; ++y) memset(ybase + (size_t)y * yp, 0xEE, oc.w);
                for (size_t y = 0; y < uvh; ++y) memset(uvbase + y * uvp, 0xEE, uvw * 2u);
            }
            CVPixelBufferUnlockBaseAddress(dstPb, 0);

            X1EVideoEffectsSnapshot snap;
            memset(&snap, 0, sizeof(snap));
            snap.portraitEnabled = true;
            snap.portraitActive = true;
            snap.portraitAperture = 2.8f;
            snap.backgroundReplacementEnabled = true;
            snap.backgroundReplacementActive = true;
            snap.backgroundPixelBuffer = oddBg;

            CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&snap nowSeconds:80.0]);

            CVPixelBufferLockBaseAddress(dstPb, kCVPixelBufferLock_ReadOnly);
            const uint8_t *ybase = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dstPb, 0);
            const uint8_t *uvbase = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(dstPb, 1);
            const size_t yp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 0);
            const size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(dstPb, 1);
            const size_t uvw = CVPixelBufferGetWidthOfPlane(dstPb, 1);
            const size_t uvh = CVPixelBufferGetHeightOfPlane(dstPb, 1);
            int unwrittenCol = 0, unwrittenRow = 0, unwrittenUv = 0;
            for (uint32_t y = 0; y < oc.h; ++y) {
                const uint8_t v = ybase[(size_t)y * yp + (oc.w - 1u)];
                if (v == 0xEEu || v < 16u || v > 235u) ++unwrittenCol;
            }
            for (uint32_t x = 0; x < oc.w; ++x) {
                const uint8_t v = ybase[(size_t)(oc.h - 1u) * yp + x];
                if (v == 0xEEu || v < 16u || v > 235u) ++unwrittenRow;
            }
            for (size_t y = 0; y < uvh; ++y) {
                const uint8_t cb = uvbase[y * uvp + (uvw - 1u) * 2u + 0u];
                const uint8_t cr = uvbase[y * uvp + (uvw - 1u) * 2u + 1u];
                if (cb == 0xEEu || cr == 0xEEu) ++unwrittenUv;
            }
            for (size_t x = 0; x < uvw; ++x) {
                const uint8_t cb = uvbase[(uvh - 1u) * uvp + x * 2u + 0u];
                const uint8_t cr = uvbase[(uvh - 1u) * uvp + x * 2u + 1u];
                if (cb == 0xEEu || cr == 0xEEu) ++unwrittenUv;
            }
            CVPixelBufferUnlockBaseAddress(dstPb, kCVPixelBufferLock_ReadOnly);

            CHECK(unwrittenCol == 0);
            CHECK(unwrittenRow == 0);
            CHECK(unwrittenUv == 0);
            CVPixelBufferRelease(dstPb);
            CVPixelBufferRelease(srcPb);
        }
        if (oddBg) CVPixelBufferRelease(oddBg);

        /* Full-range '420f' background replacement must NOT crush Y=12 to (0,0,0) or clip Y=245. */
        CVPixelBufferRef srcBgra = makeTestPixelBuffer(320u, 180u, kCVPixelFormatType_32BGRA);
        CVPixelBufferRef dstBgra = makeTestPixelBuffer(320u, 180u, kCVPixelFormatType_32BGRA);
        CVPixelBufferRef bg420f = makeTestPixelBuffer(320u, 180u, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
        fillSolidColor(srcBgra, 100, 100, 100);
        std::vector<uint8_t> zeroMask(256u * 192u, 0u);
        [pipe setTestMaskData:zeroMask.data() width:256u height:192u];

        const uint8_t testYVals[] = { 12u, 245u };
        for (uint8_t ty : testYVals) {
            CVPixelBufferLockBaseAddress(bg420f, 0);
            const size_t yp = CVPixelBufferGetBytesPerRowOfPlane(bg420f, 0);
            const size_t uvp = CVPixelBufferGetBytesPerRowOfPlane(bg420f, 1);
            const size_t uvw = CVPixelBufferGetWidthOfPlane(bg420f, 1);
            const size_t uvh = CVPixelBufferGetHeightOfPlane(bg420f, 1);
            uint8_t *yb = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(bg420f, 0);
            uint8_t *uvb = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(bg420f, 1);
            for (uint32_t y = 0; y < 180u; ++y) memset(yb + (size_t)y * yp, ty, 320u);
            for (size_t y = 0; y < uvh; ++y) memset(uvb + y * uvp, 128, uvw * 2u);
            CVPixelBufferUnlockBaseAddress(bg420f, 0);

            X1EVideoEffectsSnapshot fSnap;
            memset(&fSnap, 0, sizeof(fSnap));
            fSnap.backgroundReplacementEnabled = true;
            fSnap.backgroundReplacementActive = true;
            fSnap.backgroundPixelBuffer = bg420f;
            CHECK([pipe processSourcePixelBuffer:srcBgra intoOutputPixelBuffer:dstBgra snapshot:&fSnap nowSeconds:81.0]);
            uint32_t rw = 0, rh = 0;
            const std::vector<uint8_t> outRgb = readPixelBufferAsRGB(dstBgra, &rw, &rh);
            const RgbStats st = computeRegionStats(outRgb, rw, rh, 32, 32, 280, 140);
            CHECK(std::fabs(st.meanR - (double)ty) <= 2.5);
            CHECK(std::fabs(st.meanG - (double)ty) <= 2.5);
            CHECK(std::fabs(st.meanB - (double)ty) <= 2.5);
        }
        CVPixelBufferRelease(bg420f);
        CVPixelBufferRelease(dstBgra);
        CVPixelBufferRelease(srcBgra);
        printf("  [C3] Odd 420v (855x481, 641x481, 17x17) edges=0 unwritten + 420f full-range: OK\n");
    }
}

/* --------------------------------------------------------------------------
 * Part B: Real Metal + Vision Pixel-Level End-to-End Verification
 * -------------------------------------------------------------------------- */
static void run_pixel_e2e_for_format(X1EVideoEffectsPipeline *pipe, OSType fmt, const char *fmtName)
{
    @autoreleasepool {
        const uint32_t w = 1280u, h = 720u;
        CVPixelBufferRef srcPb = makeTestPixelBuffer(w, h, fmt);
        CVPixelBufferRef dstPb = makeTestPixelBuffer(w, h, fmt);
        CHECK(srcPb != NULL && dstPb != NULL);
        if (!srcPb || !dstPb) return;

        std::vector<uint8_t> mask256;
        fillPortraitTestScene(srcPb, &mask256);
        uint32_t rw = 0, rh = 0;
        const std::vector<uint8_t> srcRgb = readPixelBufferAsRGB(srcPb, &rw, &rh);

        /* Regions: BG top-left (32..280, 32..240), FG center (560..720, 260..520) */
        const RgbStats srcBgStats = computeRegionStats(srcRgb, w, h, 32, 32, 280, 240);
        const RgbStats srcFgStats = computeRegionStats(srcRgb, w, h, 560, 260, 720, 520);

        /* 1. Effects OFF -> zero-copy passthrough contract (needsProcessing == false) */
        X1EVideoEffectsSnapshot offSnap;
        memset(&offSnap, 0, sizeof(offSnap));
        offSnap.portraitAperture = 4.5f;
        offSnap.studioLightIntensity = 0.5f;
        CHECK(!x1eVideoEffectsNeedsProcessing(&offSnap));
        CHECK(![pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&offSnap nowSeconds:1.0]);

        /* 2. Real async Vision segmentation (CPU-only, hasANE=0) without test mask override */
        [pipe clearTestMaskOverride];
        [pipe resetTemporalState];
        X1EVideoEffectsSnapshot visSnap = offSnap;
        visSnap.portraitEnabled = true;
        visSnap.portraitActive = true;
        visSnap.portraitAperture = 2.8f;
        std::vector<double> segLatencies;
        uint64_t prevSegCount = [pipe segmentationFramesCompleted];
        for (int i = 0; i < 8; ++i) {
            CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&visSnap nowSeconds:1.0 + i * 0.033]);
            [pipe waitForPendingSegmentation];
            const uint64_t curCnt = [pipe segmentationFramesCompleted];
            if (curCnt > prevSegCount) {
                if (i > 0) segLatencies.push_back([pipe lastSegmentationMs]);
                prevSegCount = curCnt;
            }
        }
        CHECK([pipe segmentationFramesCompleted] >= 5ull);
        if (!segLatencies.empty()) {
            std::sort(segLatencies.begin(), segLatencies.end());
            printf("  [%s] Real Vision CPU-only (hasANE=0) async seg: p50=%.2fms p95=%.2fms (n=%zu)\n",
                   fmtName, segLatencies[segLatencies.size() / 2],
                   segLatencies[(size_t)(segLatencies.size() * 0.95)], segLatencies.size());
        }

        /* Now install exact foreground mask for deterministic pixel-level effect assertions. */
        [pipe setTestMaskData:mask256.data() width:256u height:192u];

        /* 3. Portrait Blur: f/1.4 vs f/16.0, sharp foreground & measurably blurred background */
        X1EVideoEffectsSnapshot p14 = offSnap;
        p14.portraitEnabled = true;
        p14.portraitActive = true;
        p14.portraitAperture = 1.4f;
        CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&p14 nowSeconds:2.0]);
        const std::vector<uint8_t> out14 = readPixelBufferAsRGB(dstPb, &rw, &rh);
        const RgbStats bg14 = computeRegionStats(out14, w, h, 32, 32, 280, 240);
        const double fgDiff14 = regionMeanAbsDiff(srcRgb, out14, w, 560, 260, 720, 520);

        X1EVideoEffectsSnapshot p16 = p14;
        p16.portraitAperture = 16.0f;
        CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&p16 nowSeconds:2.1]);
        const std::vector<uint8_t> out16 = readPixelBufferAsRGB(dstPb, &rw, &rh);
        const RgbStats bg16 = computeRegionStats(out16, w, h, 32, 32, 280, 240);

        printf("  [%s] Portrait Blur: srcBgGrad=%.2f -> f/1.4=%.2f, f/16.0=%.2f, fgMAE=%.2f\n",
               fmtName, srcBgStats.meanGrad, bg14.meanGrad, bg16.meanGrad, fgDiff14);
        CHECK(bg14.meanGrad < srcBgStats.meanGrad * 0.35);  /* strong background blur at f/1.4 */
        CHECK(bg14.meanGrad < bg16.meanGrad * 0.65);        /* f/1.4 blur significantly stronger than f/16.0 */
        CHECK(fgDiff14 < 4.5);                              /* foreground preserved crisply */

        /* 4. Studio Lighting: foreground brighter, background darker */
        X1EVideoEffectsSnapshot sl = offSnap;
        sl.studioLightEnabled = true;
        sl.studioLightActive = true;
        sl.studioLightIntensity = 0.85f;
        CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&sl nowSeconds:3.0]);
        const std::vector<uint8_t> outSl = readPixelBufferAsRGB(dstPb, &rw, &rh);
        const RgbStats slBg = computeRegionStats(outSl, w, h, 32, 32, 280, 240);
        const RgbStats slFg = computeRegionStats(outSl, w, h, 560, 260, 720, 520);
        printf("  [%s] Studio Light (0.85): fgLuma %.1f -> %.1f, bgLuma %.1f -> %.1f\n",
               fmtName, srcFgStats.meanLuma, slFg.meanLuma, srcBgStats.meanLuma, slBg.meanLuma);
        CHECK(slFg.meanLuma > srcFgStats.meanLuma + 8.0);
        CHECK(slBg.meanLuma < srcBgStats.meanLuma - 15.0);

        /* 5. Background Replacement: BGRA replacement (aspect-fill 800x600), 420v replacement (1920x1080), & nil */
        CVPixelBufferRef bgBgra = makeTestPixelBuffer(800, 600, kCVPixelFormatType_32BGRA);
        fillSolidColor(bgBgra, 30, 190, 210); /* vivid teal */
        X1EVideoEffectsSnapshot brBgra = offSnap;
        brBgra.backgroundReplacementEnabled = true;
        brBgra.backgroundReplacementActive = true;
        brBgra.backgroundPixelBuffer = bgBgra;
        CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&brBgra nowSeconds:4.0]);
        const std::vector<uint8_t> outBrBgra = readPixelBufferAsRGB(dstPb, &rw, &rh);
        const RgbStats brBgraBg = computeRegionStats(outBrBgra, w, h, 32, 32, 280, 240);
        const double brBgraFgDiff = regionMeanAbsDiff(srcRgb, outBrBgra, w, 560, 260, 720, 520);
        printf("  [%s] BgReplace(BGRA teal 30,190,210): bg=(%.1f,%.1f,%.1f) fgMAE=%.2f\n",
               fmtName, brBgraBg.meanR, brBgraBg.meanG, brBgraBg.meanB, brBgraFgDiff);
        CHECK(std::fabs(brBgraBg.meanR - 30.0) < 8.0 &&
              std::fabs(brBgraBg.meanG - 190.0) < 8.0 &&
              std::fabs(brBgraBg.meanB - 210.0) < 8.0);
        CHECK(brBgraFgDiff < 4.5);
        CVPixelBufferRelease(bgBgra);

        CVPixelBufferRef bg420 = makeTestPixelBuffer(1920, 1080, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        fillSolidColor(bg420, 210, 120, 40); /* vivid warm amber */
        X1EVideoEffectsSnapshot br420 = offSnap;
        br420.backgroundReplacementEnabled = true;
        br420.backgroundReplacementActive = true;
        br420.backgroundPixelBuffer = bg420;
        CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&br420 nowSeconds:4.1]);
        const std::vector<uint8_t> outBr420 = readPixelBufferAsRGB(dstPb, &rw, &rh);
        const RgbStats br420Bg = computeRegionStats(outBr420, w, h, 32, 32, 280, 240);
        const double br420FgDiff = regionMeanAbsDiff(srcRgb, outBr420, w, 560, 260, 720, 520);
        printf("  [%s] BgReplace(420v amber 210,120,40): bg=(%.1f,%.1f,%.1f) fgMAE=%.2f\n",
               fmtName, br420Bg.meanR, br420Bg.meanG, br420Bg.meanB, br420FgDiff);
        CHECK(std::fabs(br420Bg.meanR - 210.0) < 10.0 &&
              std::fabs(br420Bg.meanG - 120.0) < 10.0 &&
              std::fabs(br420Bg.meanB - 40.0) < 10.0);
        CHECK(br420FgDiff < 4.5);
        CVPixelBufferRelease(bg420);

        /* nil BackgroundReplacementPixelBuffer safe studio fallback */
        X1EVideoEffectsSnapshot brNil = offSnap;
        brNil.backgroundReplacementEnabled = true;
        brNil.backgroundReplacementActive = true;
        brNil.backgroundPixelBuffer = NULL;
        CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&brNil nowSeconds:4.2]);

        /* 6. All 8 Reactions individually + auto-expiration via X1EVideoEffectsState */
        NSArray<NSString *> *allReactions = @[
            kX1EReactionTypeThumbsUp, kX1EReactionTypeThumbsDown, kX1EReactionTypeBalloons,
            kX1EReactionTypeHeart, kX1EReactionTypeFireworks, kX1EReactionTypeRain,
            kX1EReactionTypeConfetti, kX1EReactionTypeLasers,
        ];
        for (NSString *rType in allReactions) {
            X1EVideoEffectsState *rState = [X1EVideoEffectsState new];
            [rState setReactionDurationOverride:1.0];
            CMIOExtensionStreamProperties *enR = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
            [enR setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@YES]
                      forProperty:kX1ECmioPropReactionEffectsEnabled];
            CHECK([rState applyStreamProperties:enR nowSeconds:50.0 changedOut:nil error:nil]);
            NSDictionary *enqCh = nil;
            CHECK([rState enqueueReactionEffect:rType nowSeconds:50.0 changedOut:&enqCh] == noErr);

            X1EVideoEffectsSnapshot rSnap;
            [rState copySnapshotAtSeconds:50.45 outSnapshot:&rSnap expiredChangedOut:nil];
            CHECK(x1eVideoEffectsNeedsProcessing(&rSnap));
            CHECK(rSnap.activeReactionCount == 1u);
            CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&rSnap nowSeconds:50.45]);
            const std::vector<uint8_t> outR = readPixelBufferAsRGB(dstPb, &rw, &rh);
            const double diff = meanAbsDiff(srcRgb, outR);
            CHECK(diff > 0.35);
            x1eVideoEffectsSnapshotRelease(&rSnap);

            /* After duration expires -> ReactionsInProgress cleared & needsProcessing == false */
            NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *expCh = nil;
            [rState copySnapshotAtSeconds:51.2 outSnapshot:&rSnap expiredChangedOut:&expCh];
            CHECK(expCh != nil);
            NSArray *inProg = expCh[kX1ECmioPropReactionsInProgress].value;
            CHECK(inProg != nil && inProg.count == 0u);
            CHECK(!x1eVideoEffectsNeedsProcessing(&rSnap));
            x1eVideoEffectsSnapshotRelease(&rSnap);
        }
        printf("  [%s] All 8 Reactions verified (non-zero active diff + auto-expire cleanup)\n", fmtName);

        /* 7. Combined effects + 25-frame Metal render latency benchmark (p50/p95) */
        X1EVideoEffectsSnapshot combo = offSnap;
        combo.portraitEnabled = true;
        combo.portraitActive = true;
        combo.portraitAperture = 2.0f;
        combo.studioLightEnabled = true;
        combo.studioLightActive = true;
        combo.studioLightIntensity = 0.65f;
        combo.reactionEffectsEnabled = true;
        combo.reactionEffectsActive = true;
        combo.activeReactionCount = 1u;
        combo.activeReactions[0] = { X1EReactionKindBalloons, 42u, 60.0, 3.6 };

        std::vector<double> gpuTimes;
        for (int i = 0; i < 25; ++i) {
            const double t0 = nowMs();
            CHECK([pipe processSourcePixelBuffer:srcPb intoOutputPixelBuffer:dstPb snapshot:&combo nowSeconds:60.2 + i * 0.033]);
            const double dt = nowMs() - t0;
            if (i >= 2) gpuTimes.push_back(dt);
        }
        const std::vector<uint8_t> outCombo = readPixelBufferAsRGB(dstPb, &rw, &rh);
        const RgbStats comboAll = computeRegionStats(outCombo, w, h, 0, 0, w, h);
        CHECK(comboAll.meanLuma > 30.0 && comboAll.meanLuma < 245.0);
        std::sort(gpuTimes.begin(), gpuTimes.end());
        printf("  [%s] Combined Portrait+Studio+Balloons Metal render (1280x720): p50=%.2fms p95=%.2fms (n=%zu)\n",
               fmtName, gpuTimes[gpuTimes.size() / 2], gpuTimes[(size_t)(gpuTimes.size() * 0.95)], gpuTimes.size());

        CVPixelBufferRelease(dstPb);
        CVPixelBufferRelease(srcPb);
    }
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        bool unitOnly = false;
        NSString *metallibPath = nil;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--unit-only") == 0) {
                unitOnly = true;
            } else if (strcmp(argv[i], "--metallib") == 0 && i + 1 < argc) {
                metallibPath = [NSString stringWithUTF8String:argv[++i]];
            }
        }

        /* Swizzle _ANEDeviceInfo.hasANE -> NO to verify 100% ANE-free execution. */
        dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
        Class aneCls = objc_getClass("_ANEDeviceInfo");
        if (aneCls) {
            Method m = class_getClassMethod(aneCls, @selector(hasANE));
            if (m) method_setImplementation(m, (IMP)fakeHasANE);
        }

        test_exported_symbol_alignment();
        test_state_machine_and_clamping();
        test_multithreaded_concurrency_tsan();

        if (!unitOnly) {
            if (!metallibPath) {
                metallibPath = @"build/stage5-camera/X1E Camera Extension.app/Contents/Library/SystemExtensions/com.x1e.camera.sysext.Extension.systemextension/Contents/Resources/default.metallib";
            }
            test_dealloc_inflight_vision_100x(metallibPath);
            X1EVideoEffectsPipeline *pipe = [[X1EVideoEffectsPipeline alloc] initWithMetallibPath:metallibPath];
            CHECK(pipe != nil);
            if (pipe) {
                run_pixel_e2e_for_format(pipe, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, "420v-720p");
                run_pixel_e2e_for_format(pipe, kCVPixelFormatType_32BGRA, "BGRA-720p");
                test_concurrent_reset_and_render_tsan(pipe);
                test_odd_420v_edges_and_fullrange_bg(pipe);
                [pipe invalidate];
            }
        }

        const int checks = g_checks.load();
        const int fails = g_fails.load();
        printf("test_cmio_effects: %d checks, %d failures -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
        return fails ? 1 : 0;
    }
}
