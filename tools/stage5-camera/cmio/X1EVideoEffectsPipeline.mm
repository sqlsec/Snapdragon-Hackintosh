/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EVideoEffectsPipeline.mm: Async single-flight CPU-only Vision person segmentation
 * + pure Mac2/Common2 Metal Compute video effects pipeline.
 *
 * Design invariants:
 *   1. Zero runtime Clang shader compilation: loads precompiled default.metallib only.
 *   2. Zero MTLPixelFormatYCBCR8_420_2P (500), zero MTLStorageModeMemoryless, zero Apple* family checks.
 *   3. Single-flight background serial Vision queue using a dedicated internal 320x180 staging
 *      CVPixelBuffer: never holds buffers from the stream's 24-buffer pool and never blocks
 *      the 30 fps camera capture thread.
 *   4. Vision VNGeneratePersonSegmentationRequest (Fast, OneComponent8) pinned strictly to
 *      MLCPUComputeDevice (with usesCPUOnly fallback), avoiding ANE/pf=500 assertions on X1E.
 *   5. Any exception or Metal/CV error returns NO cleanly so caller degrades to passthrough.
 */
#import "X1EVideoEffectsPipeline.h"

#import <Accelerate/Accelerate.h>
#import <CoreML/CoreML.h>
#import <Metal/Metal.h>
#import <Vision/Vision.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <os/log.h>
#include <vector>

namespace {

constexpr uint32_t kSegStagingWidth  = 320u;
constexpr uint32_t kSegStagingHeight = 180u;
constexpr uint32_t kDefaultMaskW     = 256u;
constexpr uint32_t kDefaultMaskH     = 192u;

static void *const kX1ESegQueueSpecificKey = (void *)&kX1ESegQueueSpecificKey;

struct X1EMetalTexRefGuard {
    CVMetalTextureRef refs[6] = { NULL, NULL, NULL, NULL, NULL, NULL };
    ~X1EMetalTexRefGuard() {
        for (CVMetalTextureRef &r : refs) {
            if (r) {
                CFRelease(r);
                r = NULL;
            }
        }
    }
};

struct X1EMaskRefineParams {
    uint32_t width;
    uint32_t height;
    uint32_t resetTemporal;
    float sigmaRange;
};

struct X1EKawaseParams {
    uint32_t dstWidth;
    uint32_t dstHeight;
    float offset;
    uint32_t maskWeightBg;
};

struct X1EBokehParams {
    uint32_t width;
    uint32_t height;
    float stepPx;
    uint32_t horizontal;
};

struct X1EBgPrepareParams {
    uint32_t dstWidth;
    uint32_t dstHeight;
    uint32_t srcWidth;
    uint32_t srcHeight;
    uint32_t fullRange;
};

struct X1EReactionSlot {
    uint32_t kind;
    float progress;
    uint32_t seed;
    float pad;
};

struct X1ECompositeParams {
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    float blurStrength;
    float studioIntensity;
    uint32_t reactionCount;
    float timeSec;
    float pad;
    X1EReactionSlot reactions[8];
};

static double x1eNowMs(void)
{
    static mach_timebase_info_data_t tb = { 0, 0 };
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

static os_log_t x1eEffectsLog(void)
{
    static os_log_t logObj = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        logObj = os_log_create("com.x1e.camera", "effects");
    });
    return logObj;
}

static void x1eDispatch2D(id<MTLComputeCommandEncoder> enc, uint32_t w, uint32_t h)
{
    const NSUInteger tgW = 16u;
    const NSUInteger tgH = 16u;
    const MTLSize tgSize = MTLSizeMake(tgW, tgH, 1u);
    const MTLSize groups = MTLSizeMake((w + tgW - 1u) / tgW, (h + tgH - 1u) / tgH, 1u);
    [enc dispatchThreadgroups:groups threadsPerThreadgroup:tgSize];
}

static id<MTLTexture> x1eMakePrivateTex(id<MTLDevice> dev, MTLPixelFormat fmt, uint32_t w, uint32_t h)
{
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                    width:w
                                                                                   height:h
                                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    return [dev newTextureWithDescriptor:desc];
}

static id<MTLTexture> x1eMakeSharedR8Tex(id<MTLDevice> dev, uint32_t w, uint32_t h)
{
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                    width:w
                                                                                   height:h
                                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    return [dev newTextureWithDescriptor:desc];
}

static BOOL x1eDownscaleToStaging420v(CVPixelBufferRef srcPb, CVPixelBufferRef dstStaging)
{
    if (!srcPb || !dstStaging) return NO;
    const OSType fmt = CVPixelBufferGetPixelFormatType(srcPb);
    const size_t srcW = CVPixelBufferGetWidth(srcPb);
    const size_t srcH = CVPixelBufferGetHeight(srcPb);
    if (srcW < 2u || srcH < 2u) return NO;

    if (CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return NO;
    if (CVPixelBufferLockBaseAddress(dstStaging, 0) != kCVReturnSuccess) {
        CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
        return NO;
    }

    BOOL ok = NO;
    uint8_t *dstBgra = (uint8_t *)CVPixelBufferGetBaseAddress(dstStaging);
    const size_t dstPitch = CVPixelBufferGetBytesPerRow(dstStaging);
    const size_t dstW = CVPixelBufferGetWidth(dstStaging);
    const size_t dstH = CVPixelBufferGetHeight(dstStaging);

    if (dstBgra && dstPitch >= dstW * 4u) {
        if (fmt == kCVPixelFormatType_32BGRA) {
            void *srcBase = CVPixelBufferGetBaseAddress(srcPb);
            const size_t srcPitch = CVPixelBufferGetBytesPerRow(srcPb);
            if (srcBase && srcPitch >= srcW * 4u) {
                vImage_Buffer s = { srcBase, srcH, srcW, srcPitch };
                vImage_Buffer d = { dstBgra, dstH, dstW, dstPitch };
                ok = (vImageScale_ARGB8888(&s, &d, NULL, kvImageNoFlags) == kvImageNoError);
            }
        } else if (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                   fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
            const uint8_t *srcY = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(srcPb, 0);
            const uint8_t *srcUV = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(srcPb, 1);
            const size_t yPitch = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
            const size_t uvPitch = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);
            const size_t uvW = CVPixelBufferGetWidthOfPlane(srcPb, 1);
            const size_t uvH = CVPixelBufferGetHeightOfPlane(srcPb, 1);
            if (srcY && srcUV && uvW > 0u && uvH > 0u && yPitch >= srcW && uvPitch >= uvW * 2u) {
                /* Fast nearest-box downscale + BT.709 YCbCr -> BGRA into tiny 320x180 staging buffer (~0.15ms). */
                const bool fullRange = (fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
                for (size_t dy = 0; dy < dstH; ++dy) {
                    const size_t sy = (dy * srcH) / dstH;
                    const size_t uvy = ((sy >> 1) < uvH) ? (sy >> 1) : (uvH - 1u);
                    const uint8_t *yRow = srcY + sy * yPitch;
                    const uint8_t *uvRow = srcUV + uvy * uvPitch;
                    uint8_t *outRow = dstBgra + dy * dstPitch;
                    for (size_t dx = 0; dx < dstW; ++dx) {
                        const size_t sx = (dx * srcW) / dstW;
                        const size_t uvCol = ((sx >> 1) < uvW) ? (sx >> 1) : (uvW - 1u);
                        const size_t uvx = uvCol * 2u;
                        const float yv = fullRange ? (float)yRow[sx] : (((float)yRow[sx] - 16.0f) * (255.0f / 219.0f));
                        const float cb = fullRange ? ((float)uvRow[uvx] - 128.0f) : (((float)uvRow[uvx] - 128.0f) * (255.0f / 224.0f));
                        const float cr = fullRange ? ((float)uvRow[uvx + 1u] - 128.0f) : (((float)uvRow[uvx + 1u] - 128.0f) * (255.0f / 224.0f));
                        int r = (int)(yv + 1.5748f * cr + 0.5f);
                        int g = (int)(yv - 0.1873f * cb - 0.4681f * cr + 0.5f);
                        int b = (int)(yv + 1.8556f * cb + 0.5f);
                        outRow[dx * 4u + 0u] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
                        outRow[dx * 4u + 1u] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
                        outRow[dx * 4u + 2u] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
                        outRow[dx * 4u + 3u] = 255u;
                    }
                }
                ok = YES;
            }
        }
    }

    CVPixelBufferUnlockBaseAddress(dstStaging, 0);
    CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
    return ok;
}

} /* anonymous namespace */

@implementation X1EVideoEffectsPipeline {
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    CVMetalTextureCacheRef _texCache;

    id<MTLComputePipelineState> _psoIngest420v;
    id<MTLComputePipelineState> _psoIngestBgra;
    id<MTLComputePipelineState> _psoMaskRefine;
    id<MTLComputePipelineState> _psoPrepareBgBgra;
    id<MTLComputePipelineState> _psoPrepareBg420v;
    id<MTLComputePipelineState> _psoPrepareBgFallback;
    id<MTLComputePipelineState> _psoKawaseDown;
    id<MTLComputePipelineState> _psoBokehBlur;
    id<MTLComputePipelineState> _psoKawaseUp;
    id<MTLComputePipelineState> _psoComposite;
    id<MTLComputePipelineState> _psoOutput420v;
    id<MTLComputePipelineState> _psoOutputBgra;

    uint32_t _texW;
    uint32_t _texH;
    id<MTLTexture> _srcRGBA;
    id<MTLTexture> _lumaTex;
    id<MTLTexture> _bgRGBA;
    id<MTLTexture> _blurHalfA;
    id<MTLTexture> _blurHalfB;
    id<MTLTexture> _blurQuarterA;
    id<MTLTexture> _blurQuarterB;
    id<MTLTexture> _maskA;
    id<MTLTexture> _maskB;
    id<MTLTexture> _outRGBA;
    BOOL _maskPing;
    std::atomic<bool> _temporalResetNeeded;

    uint32_t _rawMaskTexW;
    uint32_t _rawMaskTexH;
    id<MTLTexture> _rawMaskTex;
    uint64_t _uploadedMaskGen;

    /* Async single-flight Vision segmentation state */
    dispatch_queue_t _segQueue;
    std::atomic<bool> _segBusy;
    std::atomic<bool> _shutdown;
    CVPixelBufferRef _segStagingPb;
    VNSequenceRequestHandler *_vnHandler;
    VNGeneratePersonSegmentationRequest *_vnRequest;

    os_unfair_lock _maskLock;
    std::vector<uint8_t> _latestMask;
    uint32_t _latestMaskW;
    uint32_t _latestMaskH;
    uint64_t _latestMaskGen;
    bool _testMaskOverrideActive;

    std::atomic<double> _lastSegMs;
    std::atomic<double> _lastRenderMs;
    std::atomic<uint64_t> _segFramesCompleted;
}

- (nullable instancetype)init
{
    return [self initWithMetallibPath:nil];
}

- (nullable instancetype)initWithMetallibPath:(nullable NSString *)metallibPath
{
    if (!(self = [super init])) return nil;
    _maskLock = OS_UNFAIR_LOCK_INIT;
    _segBusy.store(false, std::memory_order_relaxed);
    _shutdown.store(false, std::memory_order_relaxed);
    _lastSegMs.store(0.0, std::memory_order_relaxed);
    _lastRenderMs.store(0.0, std::memory_order_relaxed);
    _segFramesCompleted.store(0ull, std::memory_order_relaxed);
    _temporalResetNeeded.store(true, std::memory_order_relaxed);

    @try {
        _device = MTLCreateSystemDefaultDevice();
        if (!_device) {
            os_log_error(x1eEffectsLog(), "MTLCreateSystemDefaultDevice returned nil");
            return nil;
        }
        _queue = [_device newCommandQueue];
        if (!_queue) {
            os_log_error(x1eEffectsLog(), "newCommandQueue returned nil");
            return nil;
        }
        if (CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, _device, NULL, &_texCache) != kCVReturnSuccess ||
            !_texCache) {
            os_log_error(x1eEffectsLog(), "CVMetalTextureCacheCreate failed");
            return nil;
        }

        id<MTLLibrary> lib = [self loadPrecompiledLibrary:metallibPath];
        if (!lib) {
            os_log_error(x1eEffectsLog(), "failed to load precompiled default.metallib");
            return nil;
        }

        if (![self buildPipelinesFromLibrary:lib]) {
            os_log_error(x1eEffectsLog(), "failed to build Metal compute pipelines");
            return nil;
        }

        /* Allocate dedicated 320x180 staging CVPixelBuffer for async Vision segmentation. */
        NSDictionary *stageAttrs = @{
            (__bridge NSString *)kCVPixelBufferWidthKey : @(kSegStagingWidth),
            (__bridge NSString *)kCVPixelBufferHeightKey : @(kSegStagingHeight),
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
        };
        if (CVPixelBufferCreate(kCFAllocatorDefault, kSegStagingWidth, kSegStagingHeight,
                                kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)stageAttrs,
                                &_segStagingPb) != kCVReturnSuccess) {
            _segStagingPb = NULL;
        }

        dispatch_queue_attr_t qattr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
        _segQueue = dispatch_queue_create("com.x1e.camera.segmentation", qattr);
        dispatch_queue_set_specific(_segQueue, kX1ESegQueueSpecificKey, (void *)1, NULL);

        /* Pre-seed neutral full-foreground mask until first async Vision frame completes (~25 ms). */
        _latestMaskW = kDefaultMaskW;
        _latestMaskH = kDefaultMaskH;
        _latestMask.assign((size_t)_latestMaskW * _latestMaskH, 255u);
        _latestMaskGen = 1ull;

        [self initVisionRequest];
        os_log(x1eEffectsLog(), "X1EVideoEffectsPipeline ready on Metal device %{public}@ (CPU-only Vision async)",
               _device.name);
        return self;
    } @catch (NSException *ex) {
        os_log_error(x1eEffectsLog(), "X1EVideoEffectsPipeline init exception: %{public}@", ex);
        return nil;
    }
}

- (void)invalidate
{
    _shutdown.store(true, std::memory_order_release);
    if (_segQueue && dispatch_get_specific(kX1ESegQueueSpecificKey) == NULL) {
        dispatch_sync(_segQueue, ^{});
    }
    [self releaseWorkingTextures];
}

- (void)dealloc
{
    _shutdown.store(true, std::memory_order_release);
    /* Guard against self-deadlock (SIGTRAP) if the last strong reference drops inside _segQueue's block. */
    if (_segQueue && dispatch_get_specific(kX1ESegQueueSpecificKey) == NULL) {
        dispatch_sync(_segQueue, ^{});
    }
    if (_segStagingPb) {
        CVPixelBufferRelease(_segStagingPb);
        _segStagingPb = NULL;
    }
    if (_texCache) {
        CFRelease(_texCache);
        _texCache = NULL;
    }
}

- (nullable id<MTLLibrary>)loadPrecompiledLibrary:(nullable NSString *)explicitPath
{
    NSError *err = nil;
    if (explicitPath.length > 0u) {
        NSURL *url = [NSURL fileURLWithPath:explicitPath];
        id<MTLLibrary> lib = [_device newLibraryWithURL:url error:&err];
        if (lib) return lib;
        os_log_error(x1eEffectsLog(), "newLibraryWithURL(%{public}@) failed: %{public}@", explicitPath, err);
        return nil;
    }

    NSBundle *mainBundle = [NSBundle mainBundle];
    if (mainBundle) {
        id<MTLLibrary> lib = [_device newDefaultLibraryWithBundle:mainBundle error:&err];
        if (lib) return lib;
        NSURL *resUrl = [mainBundle URLForResource:@"default" withExtension:@"metallib"];
        if (resUrl) {
            lib = [_device newLibraryWithURL:resUrl error:&err];
            if (lib) return lib;
        }
    }
    NSBundle *clsBundle = [NSBundle bundleForClass:self.class];
    if (clsBundle && clsBundle != mainBundle) {
        id<MTLLibrary> lib = [_device newDefaultLibraryWithBundle:clsBundle error:&err];
        if (lib) return lib;
        NSURL *resUrl = [clsBundle URLForResource:@"default" withExtension:@"metallib"];
        if (resUrl) {
            lib = [_device newLibraryWithURL:resUrl error:&err];
            if (lib) return lib;
        }
    }
    return nil;
}

- (nullable id<MTLComputePipelineState>)makePso:(id<MTLLibrary>)lib name:(NSString *)fnName
{
    id<MTLFunction> fn = [lib newFunctionWithName:fnName];
    if (!fn) {
        os_log_error(x1eEffectsLog(), "missing Metal kernel %{public}@ in default.metallib", fnName);
        return nil;
    }
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [_device newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        os_log_error(x1eEffectsLog(), "newComputePipelineState(%{public}@) failed: %{public}@", fnName, err);
    }
    return pso;
}

- (BOOL)buildPipelinesFromLibrary:(id<MTLLibrary>)lib
{
    _psoIngest420v        = [self makePso:lib name:@"x1e_ingest_420v"];
    _psoIngestBgra        = [self makePso:lib name:@"x1e_ingest_bgra"];
    _psoMaskRefine        = [self makePso:lib name:@"x1e_mask_refine_guided"];
    _psoPrepareBgBgra     = [self makePso:lib name:@"x1e_prepare_bg_bgra"];
    _psoPrepareBg420v     = [self makePso:lib name:@"x1e_prepare_bg_420v"];
    _psoPrepareBgFallback = [self makePso:lib name:@"x1e_prepare_bg_fallback"];
    _psoKawaseDown        = [self makePso:lib name:@"x1e_kawase_downsample"];
    _psoBokehBlur         = [self makePso:lib name:@"x1e_bokeh_blur"];
    _psoKawaseUp          = [self makePso:lib name:@"x1e_kawase_upsample"];
    _psoComposite         = [self makePso:lib name:@"x1e_composite_and_effects"];
    _psoOutput420v        = [self makePso:lib name:@"x1e_output_420v"];
    _psoOutputBgra        = [self makePso:lib name:@"x1e_output_bgra"];

    return (_psoIngest420v && _psoIngestBgra && _psoMaskRefine &&
            _psoPrepareBgBgra && _psoPrepareBg420v && _psoPrepareBgFallback &&
            _psoKawaseDown && _psoBokehBlur && _psoKawaseUp &&
            _psoComposite && _psoOutput420v && _psoOutputBgra);
}

- (void)initVisionRequest
{
    @try {
        _vnHandler = [[VNSequenceRequestHandler alloc] init];
        _vnRequest = [[VNGeneratePersonSegmentationRequest alloc] init];
        _vnRequest.qualityLevel = VNGeneratePersonSegmentationRequestQualityLevelFast;
        _vnRequest.outputPixelFormat = kCVPixelFormatType_OneComponent8;

        /* Pin Vision strictly to CPU compute device so it never touches ANE (.hwx) or pf=500 on Adreno. */
        BOOL pinnedCpu = NO;
        NSError *err = nil;
        NSDictionary<VNComputeStage, NSArray<id<MLComputeDeviceProtocol>> *> *devs =
            [_vnRequest supportedComputeStageDevicesAndReturnError:&err];
        for (id<MLComputeDeviceProtocol> dev in devs[VNComputeStageMain]) {
            if ([dev isKindOfClass:[MLCPUComputeDevice class]]) {
                [_vnRequest setComputeDevice:dev forComputeStage:VNComputeStageMain];
                pinnedCpu = YES;
                break;
            }
        }
        if (!pinnedCpu) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            _vnRequest.usesCPUOnly = YES;
#pragma clang diagnostic pop
        }
    } @catch (NSException *ex) {
        os_log_error(x1eEffectsLog(), "Vision init exception (non-fatal): %{public}@", ex);
        _vnHandler = nil;
        _vnRequest = nil;
    }
}

- (BOOL)ensureWorkingTexturesForWidth:(uint32_t)w height:(uint32_t)h
{
    if (_texW == w && _texH == h && _srcRGBA && _outRGBA) return YES;

    const uint32_t halfW = (w + 1u) / 2u;
    const uint32_t halfH = (h + 1u) / 2u;
    const uint32_t quarterW = (halfW + 1u) / 2u;
    const uint32_t quarterH = (halfH + 1u) / 2u;

    _srcRGBA      = x1eMakePrivateTex(_device, MTLPixelFormatRGBA8Unorm, w, h);
    _lumaTex      = x1eMakePrivateTex(_device, MTLPixelFormatR8Unorm, w, h);
    _bgRGBA       = x1eMakePrivateTex(_device, MTLPixelFormatRGBA8Unorm, w, h);
    _blurHalfA    = x1eMakePrivateTex(_device, MTLPixelFormatRGBA8Unorm, halfW, halfH);
    _blurHalfB    = x1eMakePrivateTex(_device, MTLPixelFormatRGBA8Unorm, halfW, halfH);
    _blurQuarterA = x1eMakePrivateTex(_device, MTLPixelFormatRGBA8Unorm, quarterW, quarterH);
    _blurQuarterB = x1eMakePrivateTex(_device, MTLPixelFormatRGBA8Unorm, quarterW, quarterH);
    _maskA        = x1eMakePrivateTex(_device, MTLPixelFormatR8Unorm, w, h);
    _maskB        = x1eMakePrivateTex(_device, MTLPixelFormatR8Unorm, w, h);
    _outRGBA      = x1eMakePrivateTex(_device, MTLPixelFormatRGBA8Unorm, w, h);

    if (!_srcRGBA || !_lumaTex || !_bgRGBA || !_blurHalfA || !_blurHalfB ||
        !_blurQuarterA || !_blurQuarterB || !_maskA || !_maskB || !_outRGBA) {
        _texW = 0u;
        _texH = 0u;
        return NO;
    }
    _texW = w;
    _texH = h;
    _maskPing = NO;
    _temporalResetNeeded.store(true, std::memory_order_release);
    return YES;
}

- (void)releaseWorkingTextures
{
    _srcRGBA = nil;
    _lumaTex = nil;
    _bgRGBA = nil;
    _blurHalfA = nil;
    _blurHalfB = nil;
    _blurQuarterA = nil;
    _blurQuarterB = nil;
    _maskA = nil;
    _maskB = nil;
    _outRGBA = nil;
    _texW = 0u;
    _texH = 0u;
    _maskPing = NO;
    _temporalResetNeeded.store(true, std::memory_order_release);
    if (_texCache) {
        CVMetalTextureCacheFlush(_texCache, 0);
    }
}

- (BOOL)uploadLatestRawMaskIfNeeded
{
    std::vector<uint8_t> copyBuf;
    uint32_t mw = 0u, mh = 0u;
    uint64_t gen = 0ull;

    os_unfair_lock_lock(&_maskLock);
    gen = _latestMaskGen;
    if (gen != _uploadedMaskGen && !_latestMask.empty()) {
        mw = _latestMaskW;
        mh = _latestMaskH;
        copyBuf = _latestMask;
    }
    os_unfair_lock_unlock(&_maskLock);

    if (!copyBuf.empty() && mw > 0u && mh > 0u) {
        if (!_rawMaskTex || _rawMaskTexW != mw || _rawMaskTexH != mh) {
            _rawMaskTex = x1eMakeSharedR8Tex(_device, mw, mh);
            _rawMaskTexW = _rawMaskTex ? mw : 0u;
            _rawMaskTexH = _rawMaskTex ? mh : 0u;
        }
        if (!_rawMaskTex) return NO;
        [_rawMaskTex replaceRegion:MTLRegionMake2D(0, 0, mw, mh)
                       mipmapLevel:0
                         withBytes:copyBuf.data()
                       bytesPerRow:mw];
        _uploadedMaskGen = gen;
    }
    return (_rawMaskTex != nil);
}

- (void)maybeTriggerAsyncSegmentationFrom:(CVPixelBufferRef)srcPb
{
    if (!_vnHandler || !_vnRequest || !_segStagingPb || !_segQueue) return;
    if (_shutdown.load(std::memory_order_acquire)) return;

    os_unfair_lock_lock(&_maskLock);
    const bool overridden = _testMaskOverrideActive;
    os_unfair_lock_unlock(&_maskLock);
    if (overridden) return;

    /* Single-flight guard: if a previous Vision inference is still running, never queue or block. */
    bool expected = false;
    if (!_segBusy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    if (!x1eDownscaleToStaging420v(srcPb, _segStagingPb)) {
        _segBusy.store(false, std::memory_order_release);
        return;
    }

    __weak X1EVideoEffectsPipeline *weakSelf = self;
    dispatch_async(_segQueue, ^{
        @autoreleasepool {
            X1EVideoEffectsPipeline *strongSelf = weakSelf;
            if (!strongSelf || strongSelf->_shutdown.load(std::memory_order_acquire)) {
                if (strongSelf) strongSelf->_segBusy.store(false, std::memory_order_release);
                return;
            }

            @try {
                const double t0 = x1eNowMs();
                NSError *err = nil;
                const BOOL ok = [strongSelf->_vnHandler performRequests:@[strongSelf->_vnRequest]
                                                        onCVPixelBuffer:strongSelf->_segStagingPb
                                                                  error:&err];
                const double dt = x1eNowMs() - t0;
                if (ok && !err) {
                    VNPixelBufferObservation *obs = strongSelf->_vnRequest.results.firstObject;
                    CVPixelBufferRef mpb = obs.pixelBuffer;
                    if (mpb && CVPixelBufferLockBaseAddress(mpb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
                        const uint32_t mw = (uint32_t)CVPixelBufferGetWidth(mpb);
                        const uint32_t mh = (uint32_t)CVPixelBufferGetHeight(mpb);
                        const size_t mbpr = CVPixelBufferGetBytesPerRow(mpb);
                        const uint8_t *mbase = (const uint8_t *)CVPixelBufferGetBaseAddress(mpb);
                        if (mbase && mw > 0u && mh > 0u && mbpr >= mw) {
                            std::vector<uint8_t> packed((size_t)mw * mh);
                            for (uint32_t row = 0u; row < mh; ++row) {
                                memcpy(packed.data() + (size_t)row * mw, mbase + (size_t)row * mbpr, mw);
                            }
                            os_unfair_lock_lock(&strongSelf->_maskLock);
                            if (!strongSelf->_testMaskOverrideActive) {
                                strongSelf->_latestMask.swap(packed);
                                strongSelf->_latestMaskW = mw;
                                strongSelf->_latestMaskH = mh;
                                strongSelf->_latestMaskGen += 1ull;
                            }
                            os_unfair_lock_unlock(&strongSelf->_maskLock);
                            strongSelf->_lastSegMs.store(dt, std::memory_order_relaxed);
                            strongSelf->_segFramesCompleted.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        CVPixelBufferUnlockBaseAddress(mpb, kCVPixelBufferLock_ReadOnly);
                    }
                }
            } @catch (NSException *ex) {
                os_log_error(x1eEffectsLog(), "async Vision segmentation exception: %{public}@", ex);
            }
            strongSelf->_segBusy.store(false, std::memory_order_release);
        }
    });
}

- (void)resetTemporalState
{
    _temporalResetNeeded.store(true, std::memory_order_release);
}

- (double)lastSegmentationMs { return _lastSegMs.load(std::memory_order_relaxed); }
- (double)lastRenderMs { return _lastRenderMs.load(std::memory_order_relaxed); }
- (uint64_t)segmentationFramesCompleted { return _segFramesCompleted.load(std::memory_order_relaxed); }

- (void)setTestMaskData:(const uint8_t *)maskBytes width:(uint32_t)width height:(uint32_t)height
{
    if (!maskBytes || width == 0u || height == 0u) return;
    std::vector<uint8_t> buf(maskBytes, maskBytes + (size_t)width * height);
    os_unfair_lock_lock(&_maskLock);
    _latestMask.swap(buf);
    _latestMaskW = width;
    _latestMaskH = height;
    _latestMaskGen += 1ull;
    _testMaskOverrideActive = true;
    os_unfair_lock_unlock(&_maskLock);
    _temporalResetNeeded.store(true, std::memory_order_release);
}

- (void)clearTestMaskOverride
{
    os_unfair_lock_lock(&_maskLock);
    _testMaskOverrideActive = false;
    os_unfair_lock_unlock(&_maskLock);
}

- (void)waitForPendingSegmentation
{
    if (_segQueue) {
        dispatch_sync(_segQueue, ^{});
    }
}

- (BOOL)processSourcePixelBuffer:(CVPixelBufferRef)srcPb
           intoOutputPixelBuffer:(CVPixelBufferRef)dstPb
                        snapshot:(const X1EVideoEffectsSnapshot *)snapshot
                      nowSeconds:(double)nowSeconds
{
    if (!srcPb || !dstPb || !snapshot || !x1eVideoEffectsNeedsProcessing(snapshot)) return NO;

    @autoreleasepool {
        @try {
            const double tStart = x1eNowMs();
            const uint32_t w = (uint32_t)CVPixelBufferGetWidth(srcPb);
            const uint32_t h = (uint32_t)CVPixelBufferGetHeight(srcPb);
            const OSType srcFmt = CVPixelBufferGetPixelFormatType(srcPb);
            const OSType dstFmt = CVPixelBufferGetPixelFormatType(dstPb);
            if (w < 2u || h < 2u ||
                (uint32_t)CVPixelBufferGetWidth(dstPb) != w ||
                (uint32_t)CVPixelBufferGetHeight(dstPb) != h ||
                srcFmt != dstFmt) {
                return NO;
            }
            const bool is420v = (srcFmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            const bool isBgra = (srcFmt == kCVPixelFormatType_32BGRA);
            if (!is420v && !isBgra) return NO;

            if (![self ensureWorkingTexturesForWidth:w height:h]) return NO;

            /* Trigger non-blocking async Vision segmentation if idle (never stalls capture thread). */
            [self maybeTriggerAsyncSegmentationFrom:srcPb];
            if (![self uploadLatestRawMaskIfNeeded]) return NO;

            /* Bind source & destination planes strictly as R8Unorm+RG8Unorm (420v) or BGRA8Unorm (BGRA).
             * Use RAII guard so even an ObjC exception inside @try cannot leak CVMetalTextureRef. */
            X1EMetalTexRefGuard texGuard;
            CVMetalTextureRef &srcTexRef0 = texGuard.refs[0];
            CVMetalTextureRef &srcTexRef1 = texGuard.refs[1];
            CVMetalTextureRef &dstTexRef0 = texGuard.refs[2];
            CVMetalTextureRef &dstTexRef1 = texGuard.refs[3];
            CVMetalTextureRef &bgTexRef0  = texGuard.refs[4];
            CVMetalTextureRef &bgTexRef1  = texGuard.refs[5];
            id<MTLTexture> srcT0 = nil, srcT1 = nil;
            id<MTLTexture> dstT0 = nil, dstT1 = nil;
            id<MTLTexture> bgT0 = nil, bgT1 = nil;

            NSDictionary *writeUsageAttrs = @{
                (__bridge NSString *)kCVMetalTextureUsage : @(MTLTextureUsageShaderWrite),
            };
            NSDictionary *readUsageAttrs = @{
                (__bridge NSString *)kCVMetalTextureUsage : @(MTLTextureUsageShaderRead),
            };

            uint32_t dstUvW = 0u, dstUvH = 0u;
            if (is420v) {
                const uint32_t reqUvW = (w + 1u) / 2u;
                const uint32_t reqUvH = (h + 1u) / 2u;
                const uint32_t srcUvW = (uint32_t)CVPixelBufferGetWidthOfPlane(srcPb, 1);
                const uint32_t srcUvH = (uint32_t)CVPixelBufferGetHeightOfPlane(srcPb, 1);
                dstUvW = (uint32_t)CVPixelBufferGetWidthOfPlane(dstPb, 1);
                dstUvH = (uint32_t)CVPixelBufferGetHeightOfPlane(dstPb, 1);
                if (srcUvW < reqUvW || srcUvH < reqUvH || dstUvW < reqUvW || dstUvH < reqUvH) {
                    return NO;
                }
                if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, srcPb,
                        (__bridge CFDictionaryRef)readUsageAttrs, MTLPixelFormatR8Unorm, w, h, 0, &srcTexRef0) != kCVReturnSuccess ||
                    CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, srcPb,
                        (__bridge CFDictionaryRef)readUsageAttrs, MTLPixelFormatRG8Unorm, srcUvW, srcUvH, 1, &srcTexRef1) != kCVReturnSuccess ||
                    CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, dstPb,
                        (__bridge CFDictionaryRef)writeUsageAttrs, MTLPixelFormatR8Unorm, w, h, 0, &dstTexRef0) != kCVReturnSuccess ||
                    CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, dstPb,
                        (__bridge CFDictionaryRef)writeUsageAttrs, MTLPixelFormatRG8Unorm, dstUvW, dstUvH, 1, &dstTexRef1) != kCVReturnSuccess) {
                    return NO;
                }
                srcT0 = CVMetalTextureGetTexture(srcTexRef0);
                srcT1 = CVMetalTextureGetTexture(srcTexRef1);
                dstT0 = CVMetalTextureGetTexture(dstTexRef0);
                dstT1 = CVMetalTextureGetTexture(dstTexRef1);
            } else {
                if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, srcPb,
                        (__bridge CFDictionaryRef)readUsageAttrs, MTLPixelFormatBGRA8Unorm, w, h, 0, &srcTexRef0) != kCVReturnSuccess ||
                    CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, dstPb,
                        (__bridge CFDictionaryRef)writeUsageAttrs, MTLPixelFormatBGRA8Unorm, w, h, 0, &dstTexRef0) != kCVReturnSuccess) {
                    return NO;
                }
                srcT0 = CVMetalTextureGetTexture(srcTexRef0);
                dstT0 = CVMetalTextureGetTexture(dstTexRef0);
            }

            if (!srcT0 || !dstT0 || (is420v && (!srcT1 || !dstT1))) {
                return NO;
            }

            /* Optionally bind BackgroundReplacementPixelBuffer (supports BGRA, 420v, and full-range 420f). */
            bool hasBgTex = false;
            bool bgIs420 = false;
            bool bgFullRange = false;
            uint32_t bgSrcW = 0u, bgSrcH = 0u;
            if (snapshot->backgroundReplacementActive && snapshot->backgroundPixelBuffer) {
                CVPixelBufferRef bgPb = snapshot->backgroundPixelBuffer;
                const OSType bgFmt = CVPixelBufferGetPixelFormatType(bgPb);
                bgSrcW = (uint32_t)CVPixelBufferGetWidth(bgPb);
                bgSrcH = (uint32_t)CVPixelBufferGetHeight(bgPb);
                if (bgSrcW >= 2u && bgSrcH >= 2u) {
                    if (bgFmt == kCVPixelFormatType_32BGRA) {
                        if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, bgPb,
                                (__bridge CFDictionaryRef)readUsageAttrs, MTLPixelFormatBGRA8Unorm,
                                bgSrcW, bgSrcH, 0, &bgTexRef0) == kCVReturnSuccess && bgTexRef0) {
                            bgT0 = CVMetalTextureGetTexture(bgTexRef0);
                            hasBgTex = (bgT0 != nil);
                        }
                    } else if (bgFmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                               bgFmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
                        const uint32_t bgUvW = (uint32_t)CVPixelBufferGetWidthOfPlane(bgPb, 1);
                        const uint32_t bgUvH = (uint32_t)CVPixelBufferGetHeightOfPlane(bgPb, 1);
                        if (bgUvW >= (bgSrcW + 1u) / 2u && bgUvH >= (bgSrcH + 1u) / 2u &&
                            CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, bgPb,
                                (__bridge CFDictionaryRef)readUsageAttrs, MTLPixelFormatR8Unorm,
                                bgSrcW, bgSrcH, 0, &bgTexRef0) == kCVReturnSuccess && bgTexRef0 &&
                            CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, _texCache, bgPb,
                                (__bridge CFDictionaryRef)readUsageAttrs, MTLPixelFormatRG8Unorm,
                                bgUvW, bgUvH, 1, &bgTexRef1) == kCVReturnSuccess && bgTexRef1) {
                            bgT0 = CVMetalTextureGetTexture(bgTexRef0);
                            bgT1 = CVMetalTextureGetTexture(bgTexRef1);
                            bgIs420 = true;
                            bgFullRange = (bgFmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
                            hasBgTex = (bgT0 != nil && bgT1 != nil);
                        }
                    }
                }
            }

            id<MTLCommandBuffer> cb = [_queue commandBuffer];
            if (!cb) {
                return NO;
            }
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            if (!enc) {
                return NO;
            }

            /* Pass 1: Ingest source frame -> _srcRGBA + _lumaTex */
            if (is420v) {
                [enc setComputePipelineState:_psoIngest420v];
                [enc setTexture:srcT0 atIndex:0];
                [enc setTexture:srcT1 atIndex:1];
                [enc setTexture:_srcRGBA atIndex:2];
                [enc setTexture:_lumaTex atIndex:3];
            } else {
                [enc setComputePipelineState:_psoIngestBgra];
                [enc setTexture:srcT0 atIndex:0];
                [enc setTexture:_srcRGBA atIndex:1];
                [enc setTexture:_lumaTex atIndex:2];
            }
            x1eDispatch2D(enc, w, h);

            /* Pass 2: Joint Bilateral luma-guided mask refinement + adaptive temporal EMA */
            const bool needReset = _temporalResetNeeded.exchange(false, std::memory_order_acq_rel);
            id<MTLTexture> prevMask = _maskPing ? _maskA : _maskB;
            id<MTLTexture> currMask = _maskPing ? _maskB : _maskA;
            X1EMaskRefineParams mrp = { w, h, needReset ? 1u : 0u, 0.08f };
            [enc setComputePipelineState:_psoMaskRefine];
            [enc setTexture:_rawMaskTex atIndex:0];
            [enc setTexture:prevMask atIndex:1];
            [enc setTexture:_lumaTex atIndex:2];
            [enc setTexture:currMask atIndex:3];
            [enc setBytes:&mrp length:sizeof(mrp) atIndex:0];
            x1eDispatch2D(enc, w, h);

            /* Pass 3: Prepare replacement background (if Background Replacement active) */
            if (snapshot->backgroundReplacementActive) {
                X1EBgPrepareParams bgp = { w, h, bgSrcW, bgSrcH, bgFullRange ? 1u : 0u };
                if (hasBgTex && !bgIs420) {
                    [enc setComputePipelineState:_psoPrepareBgBgra];
                    [enc setTexture:bgT0 atIndex:0];
                    [enc setTexture:_bgRGBA atIndex:1];
                    [enc setBytes:&bgp length:sizeof(bgp) atIndex:0];
                } else if (hasBgTex && bgIs420) {
                    [enc setComputePipelineState:_psoPrepareBg420v];
                    [enc setTexture:bgT0 atIndex:0];
                    [enc setTexture:bgT1 atIndex:1];
                    [enc setTexture:_bgRGBA atIndex:2];
                    [enc setBytes:&bgp length:sizeof(bgp) atIndex:0];
                } else {
                    [enc setComputePipelineState:_psoPrepareBgFallback];
                    [enc setTexture:_bgRGBA atIndex:0];
                    [enc setBytes:&bgp length:sizeof(bgp) atIndex:0];
                }
                x1eDispatch2D(enc, w, h);
            }

            /* Pass 4: Dual-Kawase + aperture-controlled Bokeh blur (if Portrait Blur active) */
            float blurStrength = 0.0f;
            if (snapshot->portraitActive) {
                float norm = (X1E_PORTRAIT_APERTURE_MAX - snapshot->portraitAperture) /
                             (X1E_PORTRAIT_APERTURE_MAX - X1E_PORTRAIT_APERTURE_MIN);
                if (norm < 0.0f) norm = 0.0f;
                if (norm > 1.0f) norm = 1.0f;
                blurStrength = 0.06f + 0.94f * powf(norm, 1.15f);

                id<MTLTexture> blurSource = snapshot->backgroundReplacementActive ? _bgRGBA : _srcRGBA;
                const uint32_t halfW = (uint32_t)_blurHalfA.width;
                const uint32_t halfH = (uint32_t)_blurHalfA.height;
                const uint32_t qW = (uint32_t)_blurQuarterA.width;
                const uint32_t qH = (uint32_t)_blurQuarterA.height;

                X1EKawaseParams kp0 = { halfW, halfH, 1.0f, snapshot->backgroundReplacementActive ? 0u : 1u };
                [enc setComputePipelineState:_psoKawaseDown];
                [enc setTexture:blurSource atIndex:0];
                [enc setTexture:currMask atIndex:1];
                [enc setTexture:_blurHalfA atIndex:2];
                [enc setBytes:&kp0 length:sizeof(kp0) atIndex:0];
                x1eDispatch2D(enc, halfW, halfH);

                X1EKawaseParams kp1 = { qW, qH, 1.0f + 0.6f * blurStrength, 0u };
                [enc setComputePipelineState:_psoKawaseDown];
                [enc setTexture:_blurHalfA atIndex:0];
                [enc setTexture:currMask atIndex:1];
                [enc setTexture:_blurQuarterA atIndex:2];
                [enc setBytes:&kp1 length:sizeof(kp1) atIndex:0];
                x1eDispatch2D(enc, qW, qH);

                const float stepPx = 0.35f + 2.85f * blurStrength;
                X1EBokehParams bph = { qW, qH, stepPx, 1u };
                [enc setComputePipelineState:_psoBokehBlur];
                [enc setTexture:_blurQuarterA atIndex:0];
                [enc setTexture:_blurQuarterB atIndex:1];
                [enc setBytes:&bph length:sizeof(bph) atIndex:0];
                x1eDispatch2D(enc, qW, qH);

                X1EBokehParams bpv = { qW, qH, stepPx, 0u };
                [enc setComputePipelineState:_psoBokehBlur];
                [enc setTexture:_blurQuarterB atIndex:0];
                [enc setTexture:_blurQuarterA atIndex:1];
                [enc setBytes:&bpv length:sizeof(bpv) atIndex:0];
                x1eDispatch2D(enc, qW, qH);

                X1EKawaseParams kpu = { halfW, halfH, 0.75f + 1.10f * blurStrength, 0u };
                [enc setComputePipelineState:_psoKawaseUp];
                [enc setTexture:_blurQuarterA atIndex:0];
                [enc setTexture:_blurHalfB atIndex:1];
                [enc setBytes:&kpu length:sizeof(kpu) atIndex:0];
                x1eDispatch2D(enc, halfW, halfH);
            }

            /* Pass 5: Unified linear-space compositing + Studio Light + depth-layered Reactions */
            X1ECompositeParams cp;
            memset(&cp, 0, sizeof(cp));
            cp.width = w;
            cp.height = h;
            if (snapshot->portraitActive) cp.flags |= 1u;
            if (snapshot->studioLightActive) cp.flags |= 2u;
            if (snapshot->backgroundReplacementActive) cp.flags |= 4u;
            if (snapshot->reactionEffectsActive && snapshot->activeReactionCount > 0u) cp.flags |= 8u;
            cp.blurStrength = blurStrength;
            cp.studioIntensity = snapshot->studioLightIntensity;
            cp.timeSec = (float)fmod(nowSeconds, 10000.0);

            if ((cp.flags & 8u) != 0u) {
                uint32_t outCount = 0u;
                for (uint32_t i = 0u; i < snapshot->activeReactionCount && outCount < 8u; ++i) {
                    const X1EActiveReaction &r = snapshot->activeReactions[i];
                    if (r.durationSeconds <= 0.0) continue;
                    double prog = (nowSeconds - r.startSeconds) / r.durationSeconds;
                    if (prog < 0.0) prog = 0.0;
                    if (prog >= 1.0) continue;
                    cp.reactions[outCount].kind = (uint32_t)r.kind;
                    cp.reactions[outCount].progress = (float)prog;
                    cp.reactions[outCount].seed = r.seed;
                    cp.reactions[outCount].pad = 0.0f;
                    ++outCount;
                }
                cp.reactionCount = outCount;
            }

            [enc setComputePipelineState:_psoComposite];
            [enc setTexture:_srcRGBA atIndex:0];
            [enc setTexture:(snapshot->portraitActive ? _blurHalfB : _srcRGBA) atIndex:1];
            [enc setTexture:(snapshot->backgroundReplacementActive ? _bgRGBA : _srcRGBA) atIndex:2];
            [enc setTexture:currMask atIndex:3];
            [enc setTexture:_outRGBA atIndex:4];
            [enc setBytes:&cp length:sizeof(cp) atIndex:0];
            x1eDispatch2D(enc, w, h);

            /* Pass 6: Direct output write to 420v (R8+RG8) or BGRA8Unorm destination CVPixelBuffer */
            if (is420v) {
                [enc setComputePipelineState:_psoOutput420v];
                [enc setTexture:_outRGBA atIndex:0];
                [enc setTexture:dstT0 atIndex:1];
                [enc setTexture:dstT1 atIndex:2];
                x1eDispatch2D(enc, dstUvW, dstUvH);
            } else {
                [enc setComputePipelineState:_psoOutputBgra];
                [enc setTexture:_outRGBA atIndex:0];
                [enc setTexture:dstT0 atIndex:1];
                x1eDispatch2D(enc, w, h);
            }

            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            const BOOL ok = (cb.status == MTLCommandBufferStatusCompleted);
            CVMetalTextureCacheFlush(_texCache, 0);

            if (ok) {
                _maskPing = !_maskPing;
                _lastRenderMs.store(x1eNowMs() - tStart, std::memory_order_relaxed);
            } else {
                _temporalResetNeeded.store(true, std::memory_order_release);
            }
            return ok;
        } @catch (NSException *ex) {
            os_log_error(x1eEffectsLog(), "processSourcePixelBuffer exception (falling back to passthrough): %{public}@", ex);
            return NO;
        }
    }
}

@end
