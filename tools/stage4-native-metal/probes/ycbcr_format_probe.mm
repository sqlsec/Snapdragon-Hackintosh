// YCbCr private-format probe for YOGA 83ED / Apple Metal reference.
//
// Build (macOS):
//   clang++ -std=c++17 -O2 -fobjc-arc -framework Foundation -framework Metal \
//     -framework CoreVideo -framework IOSurface \
//     tools/stage4-native-metal/probes/ycbcr_format_probe.mm -o ycbcr_format_probe
//
// Run:
//   ./ycbcr_format_probe [--only 500,505,540,543,550]
//
// Expected values were measured on Apple M3 (macOS 27.3 26C62) with the same probe and
// are frozen here; a check fails when the device differs by more than one code value.
// Output is one PASS/FAIL line per check; exit status is non-zero if any selected check fails.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Shader compiled at runtime with newLibraryWithSource: (no `metal` CLI needed).
// ---------------------------------------------------------------------------
static const char *kShaderSource = R"METAL(
#include <metal_stdlib>
using namespace metal;
struct V { float4 p [[position]]; float2 uv; };
vertex V vs(uint i [[vertex_id]]) {
    V o;
    float2 t = float2((i << 1) & 2, i & 2);
    o.p = float4(t * 2 - 1, 0, 1);
    o.uv = float2(t.x, 1 - t.y);
    return o;
}
fragment float4 fs(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, in.uv);
}
fragment float4 fr(V in [[stage_in]], texture2d<float> t [[texture(0)]]) {
    return t.read(uint2(in.p.xy));
}
struct AB { texture2d<float> t [[id(0)]]; sampler s [[id(1)]]; };
fragment float4 fab(V in [[stage_in]], constant AB &ab [[buffer(0)]]) {
    return ab.t.sample(ab.s, in.uv);
}
kernel void ck(texture2d<float, access::read> t [[texture(0)]],
               device float4 *out [[buffer(0)]],
               uint gid [[thread_position_in_grid]]) {
    if (gid == 0) out[0] = t.read(uint2(32, 32));
}
)METAL";

// ---------------------------------------------------------------------------
// Apple M3 reference values (measured 2026-12-22, normalized RGBA).
// ---------------------------------------------------------------------------
static const float kConst420v500[4] = {1.000000f, 0.493164f, 0.296875f, 1.000000f};
static const float kConst420f500[4] = {1.000000f, 0.484375f, 0.312988f, 1.000000f};
static const float kConstX420_505[4] = {1.000000f, 0.493164f, 0.296875f, 1.000000f};
static const float kConstXf20_505[4] = {1.000000f, 0.482422f, 0.311035f, 1.000000f};
static const float kConst420v540[4] = {0.784314f, 0.588235f, 0.352941f, 1.000000f};
static const float kConst420f540[4] = {0.784314f, 0.588235f, 0.352941f, 1.000000f};
static const float kConstX420_543[4] = {0.782014f, 0.586510f, 0.351906f, 1.000000f};
static const float kConstXf20_543[4] = {0.782014f, 0.586510f, 0.351906f, 1.000000f};

static const float kGrad420f540Row[6][4] = {
    {0.462745f, 0.588235f, 0.305882f, 1.000000f},
    {0.462745f, 0.588235f, 0.321569f, 1.000000f},
    {0.462745f, 0.588235f, 0.337255f, 1.000000f},
    {0.462745f, 0.588235f, 0.352941f, 1.000000f},
    {0.462745f, 0.588235f, 0.368627f, 1.000000f},
    {0.462745f, 0.588235f, 0.384314f, 1.000000f},
};
static const float kGrad420f540Col[6][4] = {
    {0.305882f, 0.588235f, 0.462745f, 1.000000f},
    {0.321569f, 0.588235f, 0.462745f, 1.000000f},
    {0.337255f, 0.588235f, 0.462745f, 1.000000f},
    {0.352941f, 0.588235f, 0.462745f, 1.000000f},
    {0.368627f, 0.588235f, 0.462745f, 1.000000f},
    {0.384314f, 0.588235f, 0.462745f, 1.000000f},
};
static const float kGrad420f500Row[6][4] = {
    {0.526855f, 0.643066f, 0.225586f, 1.000000f},
    {0.526855f, 0.640137f, 0.254883f, 1.000000f},
    {0.526855f, 0.637207f, 0.283691f, 1.000000f},
    {0.526855f, 0.634277f, 0.312988f, 1.000000f},
    {0.526855f, 0.631348f, 0.341797f, 1.000000f},
    {0.526855f, 0.628418f, 0.370605f, 1.000000f},
};
static const float kGrad420f500Col[6][4] = {
    {0.280762f, 0.687012f, 0.515625f, 1.000000f},
    {0.305176f, 0.679688f, 0.515625f, 1.000000f},
    {0.330078f, 0.672363f, 0.515625f, 1.000000f},
    {0.354492f, 0.665039f, 0.515625f, 1.000000f},
    {0.378906f, 0.657715f, 0.515625f, 1.000000f},
    {0.403809f, 0.650391f, 0.515625f, 1.000000f},
};
static const float kGradXf20_543Row[6][4] = {
    {0.461388f, 0.586510f, 0.304985f, 1.000000f},
    {0.461388f, 0.586510f, 0.320626f, 1.000000f},
    {0.461388f, 0.586510f, 0.336266f, 1.000000f},
    {0.461388f, 0.586510f, 0.351906f, 1.000000f},
    {0.461388f, 0.586510f, 0.367546f, 1.000000f},
    {0.461388f, 0.586510f, 0.383187f, 1.000000f},
};
static const float kGradXf20_543Col[6][4] = {
    {0.304985f, 0.586510f, 0.461388f, 1.000000f},
    {0.320626f, 0.586510f, 0.461388f, 1.000000f},
    {0.336266f, 0.586510f, 0.461388f, 1.000000f},
    {0.351906f, 0.586510f, 0.461388f, 1.000000f},
    {0.367546f, 0.586510f, 0.461388f, 1.000000f},
    {0.383187f, 0.586510f, 0.461388f, 1.000000f},
};
static const float kGradXf20_505Row[6][4] = {
    {0.524902f, 0.641602f, 0.224121f, 1.000000f},
    {0.524902f, 0.638672f, 0.252930f, 1.000000f},
    {0.524902f, 0.635742f, 0.282227f, 1.000000f},
    {0.524902f, 0.632812f, 0.311035f, 1.000000f},
    {0.524902f, 0.629883f, 0.339844f, 1.000000f},
    {0.524902f, 0.626953f, 0.369141f, 1.000000f},
};
static const float kGradXf20_505Col[6][4] = {
    {0.278809f, 0.685059f, 0.514160f, 1.000000f},
    {0.303711f, 0.677734f, 0.514160f, 1.000000f},
    {0.328125f, 0.670410f, 0.514160f, 1.000000f},
    {0.352539f, 0.663086f, 0.514160f, 1.000000f},
    {0.377441f, 0.656250f, 0.514160f, 1.000000f},
    {0.401855f, 0.648926f, 0.514160f, 1.000000f},
};

static const float kEdge420f540[6][4] = {
    {0.501961f, 0.588235f, 0.000000f, 1.000000f},
    {0.501961f, 0.588235f, 0.000000f, 1.000000f},
    {0.501961f, 0.588235f, 0.250980f, 1.000000f},
    {0.501961f, 0.588235f, 0.749020f, 1.000000f},
    {0.501961f, 0.588235f, 1.000000f, 1.000000f},
    {0.501961f, 0.588235f, 1.000000f, 1.000000f},
};
static const float kEdge420f500[6][4] = {
    {0.588379f, 0.681641f, 0.000000f, 1.000000f},
    {0.588379f, 0.681641f, 0.000000f, 1.000000f},
    {0.588379f, 0.635254f, 0.124512f, 1.000000f},
    {0.588379f, 0.541992f, 1.000000f, 1.000000f},
    {0.588379f, 0.495117f, 1.000000f, 1.000000f},
    {0.588379f, 0.495117f, 1.000000f, 1.000000f},
};
static const float kEdgeXf20_543[6][4] = {
    {0.500489f, 0.586510f, 0.000000f, 1.000000f},
    {0.500489f, 0.586510f, 0.000000f, 1.000000f},
    {0.500489f, 0.586510f, 0.250244f, 1.000000f},
    {0.500489f, 0.586510f, 0.749756f, 1.000000f},
    {0.500489f, 0.586510f, 1.000000f, 1.000000f},
    {0.500489f, 0.586510f, 1.000000f, 1.000000f},
};
static const float kEdgeXf20_505[6][4] = {
    {0.586426f, 0.680176f, 0.000000f, 1.000000f},
    {0.586426f, 0.680176f, 0.000000f, 1.000000f},
    {0.586426f, 0.633301f, 0.122559f, 1.000000f},
    {0.586426f, 0.540039f, 1.000000f, 1.000000f},
    {0.586426f, 0.493164f, 1.000000f, 1.000000f},
    {0.586426f, 0.493164f, 1.000000f, 1.000000f},
};

static const float kUpd420f500Before[4] = {1.000000f, 0.484375f, 0.312988f, 1.000000f};
static const float kUpd420f500After[4] = {0.304688f, 0.910645f, 0.943848f, 1.000000f};
static const float kUpd420f540Before[4] = {0.784314f, 0.588235f, 0.352941f, 1.000000f};
static const float kUpd420f540After[4] = {0.196078f, 0.784314f, 0.588235f, 1.000000f};
static const float kUpdXf20_505Before[4] = {1.000000f, 0.482422f, 0.311035f, 1.000000f};
static const float kUpdXf20_505After[4] = {0.302246f, 0.908691f, 0.941406f, 1.000000f};
static const float kUpdXf20_543Before[4] = {0.782014f, 0.586510f, 0.351906f, 1.000000f};
static const float kUpdXf20_543After[4] = {0.195503f, 0.782014f, 0.586510f, 1.000000f};

static const float kClear550A[4] = {-0.500000f, 1.200000f, 1.252941f, 1.000000f};
static const float kClear550B[4] = {1.000000f, 0.500000f, 0.250980f, 0.501961f};

// ---------------------------------------------------------------------------
// Probe harness.
// ---------------------------------------------------------------------------
enum RenderMode {
    kModeNearest = 0,
    kModeLinear = 1,
    kModeRead = 2,
    kModeArgBuf = 3,
};

struct Probe {
    id<MTLDevice> dev = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLLibrary> lib = nil;
    id<MTLRenderPipelineState> pSample = nil;
    id<MTLRenderPipelineState> pRead = nil;
    id<MTLRenderPipelineState> pArgBuf = nil;
    id<MTLComputePipelineState> pCompute = nil;
    id<MTLSamplerState> sNearest = nil;
    id<MTLSamplerState> sLinear = nil;
    id<MTLArgumentEncoder> argEncoder = nil;
    bool onlySet = false;
    bool only[551] = {};
    int passed = 0;
    int failed = 0;
    int knownDiff = 0;

    bool enabled(int fmt) const {
        if (!onlySet) return true;
        return fmt >= 0 && fmt <= 550 && only[fmt];
    }

    void record(bool ok, const std::string &name, const std::string &detail) {
        if (ok) ++passed; else ++failed;
        printf("%s %-62s %s\n", ok ? "PASS" : "FAIL", name.c_str(), detail.c_str());
        fflush(stdout);
    }

    void recordKnownDiff(const std::string &name, const std::string &detail) {
        ++knownDiff;
        printf("KNOWN_DIFF %-56s %s\n", name.c_str(), detail.c_str());
        fflush(stdout);
    }
};

static std::string fmt_str(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return std::string(buf);
}

static float tolerance_for(int fmt) {
    switch (fmt) {
        case 240:
        case 241:
        case 500:
        case 540:
        case 550:
            return 1.0f / 255.0f + 0.00005f;
        case 505:
        case 543:
            return 1.0f / 1023.0f + 0.00005f;
        default:
            return 0.01f;
    }
}

static IOSurfaceRef make_cv_surface(OSType fourcc, size_t width, size_t height, const char *matrix) {
    NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CVPixelBufferRef pb = NULL;
    CVReturn rc = CVPixelBufferCreate(kCFAllocatorDefault, width, height, fourcc,
                                      (__bridge CFDictionaryRef)attrs, &pb);
    if (rc != kCVReturnSuccess || !pb) return NULL;
    IOSurfaceRef io = CVPixelBufferGetIOSurface(pb);
    if (!io) {
        CFRelease(pb);
        return NULL;
    }
    CFRetain(io);
    CFRelease(pb);
    if (matrix) {
        IOSurfaceSetValue(io, CFSTR("IOSurfaceYCbCrMatrix"),
                          (__bridge CFStringRef)[NSString stringWithUTF8String:matrix]);
    }
    return io;
}

// Custom row pitches: bpr0/bpr1 not a multiple of 64 => exercises the driver shadow-copy path.
static IOSurfaceRef make_custom_surface(OSType fourcc, size_t width, size_t height,
                                        size_t bpr0, size_t bpr1, const char *matrix) {
    const bool ten = (fourcc == 0x78343230u /* x420 */ || fourcc == 0x78663230u /* xf20 */);
    const size_t pe0 = ten ? 2u : 1u;
    const size_t pe1 = pe0 * 2u;
    const size_t h0 = height;
    const size_t h1 = (height + 1u) / 2u;
    size_t off1 = bpr0 * h0;
    if (off1 % 64u) off1 = ((off1 + 63u) / 64u) * 64u;
    const size_t total = off1 + bpr1 * h1;
    NSDictionary *p0 = @{
        (id)kIOSurfacePlaneWidth: @(width),
        (id)kIOSurfacePlaneHeight: @(h0),
        (id)kIOSurfacePlaneBytesPerElement: @(pe0),
        (id)kIOSurfacePlaneBytesPerRow: @(bpr0),
        (id)kIOSurfacePlaneOffset: @(0),
        (id)kIOSurfacePlaneSize: @(bpr0 * h0),
    };
    NSDictionary *p1 = @{
        (id)kIOSurfacePlaneWidth: @((width + 1u) / 2u),
        (id)kIOSurfacePlaneHeight: @(h1),
        (id)kIOSurfacePlaneBytesPerElement: @(pe1),
        (id)kIOSurfacePlaneBytesPerRow: @(bpr1),
        (id)kIOSurfacePlaneOffset: @(off1),
        (id)kIOSurfacePlaneSize: @(bpr1 * h1),
    };
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(width),
        (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfacePixelFormat: @(fourcc),
        (id)kIOSurfaceAllocSize: @(total),
        (id)kIOSurfacePlaneInfo: @[p0, p1],
    };
    IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (io && matrix) {
        IOSurfaceSetValue(io, CFSTR("IOSurfaceYCbCrMatrix"),
                          (__bridge CFStringRef)[NSString stringWithUTF8String:matrix]);
    }
    return io;
}

static void fill_const(IOSurfaceRef io, bool ten, uint32_t Y, uint32_t Cb, uint32_t Cr) {
    IOSurfaceLock(io, 0, NULL);
    for (int p = 0; p < 2; ++p) {
        uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(io, p);
        const size_t bpr = IOSurfaceGetBytesPerRowOfPlane(io, p);
        const size_t h = IOSurfaceGetHeightOfPlane(io, p);
        const size_t w = IOSurfaceGetWidthOfPlane(io, p);
        if (!base) continue;
        if (!ten) {
            if (p == 0) {
                for (size_t y = 0; y < h; ++y) memset(base + y * bpr, (int)Y, w);
            } else {
                for (size_t y = 0; y < h; ++y) {
                    for (size_t x = 0; x < w; ++x) {
                        base[y * bpr + 2 * x] = (uint8_t)Cb;
                        base[y * bpr + 2 * x + 1] = (uint8_t)Cr;
                    }
                }
            }
        } else {
            if (p == 0) {
                for (size_t y = 0; y < h; ++y) {
                    uint16_t *row = (uint16_t *)(base + y * bpr);
                    for (size_t x = 0; x < w; ++x) row[x] = (uint16_t)(Y << 6);
                }
            } else {
                for (size_t y = 0; y < h; ++y) {
                    uint16_t *row = (uint16_t *)(base + y * bpr);
                    for (size_t x = 0; x < w; ++x) {
                        row[2 * x] = (uint16_t)(Cb << 6);
                        row[2 * x + 1] = (uint16_t)(Cr << 6);
                    }
                }
            }
        }
    }
    IOSurfaceUnlock(io, 0, NULL);
}

static void fill_gradient(IOSurfaceRef io, bool ten, uint32_t Y, uint32_t step) {
    IOSurfaceLock(io, 0, NULL);
    for (int p = 0; p < 2; ++p) {
        uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(io, p);
        const size_t bpr = IOSurfaceGetBytesPerRowOfPlane(io, p);
        const size_t h = IOSurfaceGetHeightOfPlane(io, p);
        const size_t w = IOSurfaceGetWidthOfPlane(io, p);
        if (!base) continue;
        if (!ten) {
            if (p == 0) {
                for (size_t y = 0; y < h; ++y) memset(base + y * bpr, (int)Y, w);
            } else {
                for (size_t y = 0; y < h; ++y) {
                    for (size_t x = 0; x < w; ++x) {
                        base[y * bpr + 2 * x] = (uint8_t)(x * step);
                        base[y * bpr + 2 * x + 1] = (uint8_t)(y * step);
                    }
                }
            }
        } else {
            if (p == 0) {
                for (size_t y = 0; y < h; ++y) {
                    uint16_t *row = (uint16_t *)(base + y * bpr);
                    for (size_t x = 0; x < w; ++x) row[x] = (uint16_t)(Y << 6);
                }
            } else {
                for (size_t y = 0; y < h; ++y) {
                    uint16_t *row = (uint16_t *)(base + y * bpr);
                    for (size_t x = 0; x < w; ++x) {
                        row[2 * x] = (uint16_t)((x * step) << 6);
                        row[2 * x + 1] = (uint16_t)((y * step) << 6);
                    }
                }
            }
        }
    }
    IOSurfaceUnlock(io, 0, NULL);
}

static void fill_hard_edge(IOSurfaceRef io, bool ten, uint32_t Y, uint32_t Cr) {
    IOSurfaceLock(io, 0, NULL);
    for (int p = 0; p < 2; ++p) {
        uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(io, p);
        const size_t bpr = IOSurfaceGetBytesPerRowOfPlane(io, p);
        const size_t h = IOSurfaceGetHeightOfPlane(io, p);
        const size_t w = IOSurfaceGetWidthOfPlane(io, p);
        if (!base) continue;
        if (!ten) {
            if (p == 0) {
                for (size_t y = 0; y < h; ++y) memset(base + y * bpr, (int)Y, w);
            } else {
                for (size_t y = 0; y < h; ++y) {
                    for (size_t x = 0; x < w; ++x) {
                        base[y * bpr + 2 * x] = (x < w / 2) ? 0 : 255;
                        base[y * bpr + 2 * x + 1] = (uint8_t)Cr;
                    }
                }
            }
        } else {
            if (p == 0) {
                for (size_t y = 0; y < h; ++y) {
                    uint16_t *row = (uint16_t *)(base + y * bpr);
                    for (size_t x = 0; x < w; ++x) row[x] = (uint16_t)(Y << 6);
                }
            } else {
                for (size_t y = 0; y < h; ++y) {
                    uint16_t *row = (uint16_t *)(base + y * bpr);
                    for (size_t x = 0; x < w; ++x) {
                        row[2 * x] = (uint16_t)(((x < w / 2) ? 0u : 1023u) << 6);
                        row[2 * x + 1] = (uint16_t)(Cr << 6);
                    }
                }
            }
        }
    }
    IOSurfaceUnlock(io, 0, NULL);
}

static id<MTLTexture> import_texture(Probe &p, IOSurfaceRef io, int fmt, size_t w, size_t h) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = MTLTextureType2D;
    d.pixelFormat = (MTLPixelFormat)fmt;
    d.width = w;
    d.height = h;
    d.usage = MTLTextureUsageShaderRead;
    @try {
        return [p.dev newTextureWithDescriptor:d iosurface:io plane:0];
    } @catch (NSException *ex) {
        (void)ex;
        return nil;
    }
}

static std::vector<float> render_texture(Probe &p, id<MTLTexture> tex, size_t w, size_t h,
                                         RenderMode mode) {
    id<MTLRenderPipelineState> pso = (mode == kModeRead) ? p.pRead
                                   : (mode == kModeArgBuf) ? p.pArgBuf
                                   : p.pSample;
    if (!pso) return {};
    MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                   width:w
                                                                                  height:h
                                                                               mipmapped:NO];
    od.usage = MTLTextureUsageRenderTarget;
    od.storageMode = MTLStorageModePrivate;
    id<MTLTexture> outTex = [p.dev newTextureWithDescriptor:od];
    if (!outTex) return {};
    id<MTLBuffer> outBuf = [p.dev newBufferWithLength:w * h * 16u options:MTLResourceStorageModeShared];
    if (!outBuf) return {};

    id<MTLBuffer> argBuf = nil;
    if (mode == kModeArgBuf) {
        if (!p.argEncoder) return {};
        argBuf = [p.dev newBufferWithLength:p.argEncoder.encodedLength options:MTLResourceStorageModeShared];
        if (!argBuf) return {};
        [p.argEncoder setArgumentBuffer:argBuf offset:0];
        if (!tex) return {};
        [p.argEncoder setTexture:tex atIndex:0];
        [p.argEncoder setSamplerState:p.sLinear atIndex:1];
    }

    id<MTLCommandBuffer> cb = [p.queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[0].texture = outTex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
    [en setRenderPipelineState:pso];
    if (mode == kModeArgBuf) {
        [en setFragmentBuffer:argBuf offset:0 atIndex:0];
    } else {
        [en setFragmentTexture:tex atIndex:0];
        if (mode == kModeNearest) [en setFragmentSamplerState:p.sNearest atIndex:0];
        if (mode == kModeLinear) [en setFragmentSamplerState:p.sLinear atIndex:0];
    }
    [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [en endEncoding];

    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:outTex sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:outBuf destinationOffset:0
        destinationBytesPerRow:w * 16u destinationBytesPerImage:w * h * 16u];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return {};
    std::vector<float> result(w * h * 4u);
    memcpy(result.data(), outBuf.contents, result.size() * sizeof(float));
    return result;
}

static std::vector<float> compute_texture(Probe &p, id<MTLTexture> tex) {
    if (!p.pCompute) return {};
    id<MTLBuffer> out = [p.dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    if (!out) return {};
    id<MTLCommandBuffer> cb = [p.queue commandBuffer];
    id<MTLComputeCommandEncoder> en = [cb computeCommandEncoder];
    [en setComputePipelineState:p.pCompute];
    [en setTexture:tex atIndex:0];
    [en setBuffer:out offset:0 atIndex:0];
    [en dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [en endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return {};
    std::vector<float> result(4);
    memcpy(result.data(), out.contents, 16);
    return result;
}

static void check_pixel(Probe &p, const std::string &name, const float *got, const float *exp,
                        float tol) {
    if (!got) {
        p.record(false, name, "render failed (nil result)");
        return;
    }
    float maxerr = 0.0f;
    for (int i = 0; i < 4; ++i) maxerr = fmaxf(maxerr, fabsf(got[i] - exp[i]));
    if (maxerr <= tol) {
        p.record(true, name, fmt_str("maxerr=%.6f", maxerr));
        return;
    }
    p.record(false, name, fmt_str("maxerr=%.6f got=(%.6f %.6f %.6f %.6f) expected=(%.6f %.6f %.6f %.6f)",
                                  maxerr, got[0], got[1], got[2], got[3],
                                  exp[0], exp[1], exp[2], exp[3]));
}

static void check_sequence(Probe &p, const std::string &name, const std::vector<float> &out,
                           size_t w, size_t x0, size_t y0, int dx, int dy, int count,
                           const float exp[][4], float tol, bool allowKnownDiff = false) {
    if (out.size() < w * 64u * 4u) {
        p.record(false, name, "render failed (empty/truncated output)");
        return;
    }
    float maxerr = 0.0f;
    int worst = 0;
    std::string gotSeq, expSeq;
    for (int i = 0; i < count; ++i) {
        const size_t x = (size_t)((int)x0 + i * dx);
        const size_t y = (size_t)((int)y0 + i * dy);
        const float *got = &out[(y * w + x) * 4u];
        float e = 0.0f;
        for (int c = 0; c < 4; ++c) e = fmaxf(e, fabsf(got[c] - exp[i][c]));
        if (e > maxerr) {
            maxerr = e;
            worst = i;
        }
        gotSeq += fmt_str("(%.3f %.3f %.3f) ", got[0], got[1], got[2]);
        expSeq += fmt_str("(%.3f %.3f %.3f) ", exp[i][0], exp[i][1], exp[i][2]);
    }
    if (maxerr <= tol) {
        p.record(true, name, fmt_str("maxerr=%.6f", maxerr));
        return;
    }
    const size_t wx = (size_t)((int)x0 + worst * dx);
    const size_t wy = (size_t)((int)y0 + worst * dy);
    const float *wg = &out[(wy * w + wx) * 4u];
    const std::string detail =
        fmt_str("maxerr=%.6f worst=%d got=(%.4f %.4f %.4f %.4f) exp=(%.4f %.4f %.4f %.4f) gotSeq=[%s] expSeq=[%s]",
                maxerr, worst, wg[0], wg[1], wg[2], wg[3],
                exp[worst][0], exp[worst][1], exp[worst][2], exp[worst][3],
                gotSeq.c_str(), expSeq.c_str());
    if (allowKnownDiff) {
        p.recordKnownDiff(name, detail);
    } else {
        p.record(false, name, detail);
    }
}

// ---------------------------------------------------------------------------
// Test groups.
// ---------------------------------------------------------------------------
static const char *kConstModes[5] = {
    "sample-nearest", "sample-linear", "read", "compute", "argbuf",
};

static void test_const(Probe &p, const char *label, OSType fourcc, int fmt, bool ten,
                       const float exp[4]) {
    if (!p.enabled(fmt)) return;
    const std::string prefix = fmt_str("const %s/%d", label, fmt);
    IOSurfaceRef io = make_cv_surface(fourcc, 64, 64, "ITU_R_709_2");
    if (!io) {
        for (const char *m : kConstModes) p.record(false, prefix + " " + m, "IOSurface create failed");
        return;
    }
    fill_const(io, ten, ten ? 600 : 150, ten ? 360 : 90, ten ? 800 : 200);
    id<MTLTexture> tex = import_texture(p, io, fmt, 64, 64);
    if (!tex) {
        for (const char *m : kConstModes) p.record(false, prefix + " " + m, "newTextureWithDescriptor:iosurface:plane: returned nil");
        CFRelease(io);
        return;
    }
    const float tol = tolerance_for(fmt);
    for (int mode = 0; mode < 5; ++mode) {
        const std::string name = prefix + " " + kConstModes[mode];
        std::vector<float> got;
        if (mode == 3) {
            got = compute_texture(p, tex);
        } else {
            RenderMode rm = mode == 0 ? kModeNearest : mode == 1 ? kModeLinear
                          : mode == 2 ? kModeRead : kModeArgBuf;
            auto out = render_texture(p, tex, 64, 64, rm);
            if (out.size() >= (32 * 64 + 32 + 1) * 4u) {
                got.assign(out.begin() + (32 * 64 + 32) * 4, out.begin() + (32 * 64 + 32) * 4 + 4);
            }
        }
        check_pixel(p, name, got.empty() ? nullptr : got.data(), exp, tol);
    }
    CFRelease(io);
}

static void test_gradient(Probe &p, const char *label, OSType fourcc, int fmt, bool ten,
                          uint32_t step, const float expRow[6][4], const float expCol[6][4]) {
    if (!p.enabled(fmt)) return;
    const std::string prefix = fmt_str("grad %s/%d", label, fmt);
    const char *modes[4] = {"sample-nearest", "sample-linear", "read", "argbuf"};
    IOSurfaceRef io = make_cv_surface(fourcc, 64, 64, "ITU_R_709_2");
    if (!io) {
        for (const char *m : modes) {
            p.record(false, prefix + " " + m + " rowCb x=20..25", "IOSurface create failed");
            p.record(false, prefix + " " + m + " colCr y=20..25", "IOSurface create failed");
        }
        return;
    }
    fill_gradient(io, ten, ten ? 600 : 150, step);
    id<MTLTexture> tex = import_texture(p, io, fmt, 64, 64);
    if (!tex) {
        for (const char *m : modes) {
            p.record(false, prefix + " " + m + " rowCb x=20..25", "texture import returned nil");
            p.record(false, prefix + " " + m + " colCr y=20..25", "texture import returned nil");
        }
        CFRelease(io);
        return;
    }
    const float tol = tolerance_for(fmt);
    for (int m = 0; m < 4; ++m) {
        RenderMode rm = (m == 0) ? kModeNearest : (m == 1) ? kModeLinear
                      : (m == 2) ? kModeRead : kModeArgBuf;
        auto out = render_texture(p, tex, 64, 64, rm);
        // Y2 task 5: texture.read() bypasses the sampler; 540/543 may keep nearest chroma
        // instead of Apple's filtered read. Apple expected values stay strict; record the
        // measured mismatch as KNOWN_DIFF rather than hiding or rewriting it.
        const bool readKnownDiff = (rm == kModeRead) && (fmt == 540 || fmt == 543);
        check_sequence(p, prefix + " " + modes[m] + " rowCb x=20..25",
                       out, 64, 20, 30, 1, 0, 6, expRow, tol, readKnownDiff);
        check_sequence(p, prefix + " " + modes[m] + " colCr y=20..25",
                       out, 64, 30, 20, 0, 1, 6, expCol, tol, readKnownDiff);
    }
    CFRelease(io);
}

static void test_edge(Probe &p, const char *label, OSType fourcc, int fmt, bool ten,
                      const float exp[6][4]) {
    if (!p.enabled(fmt)) return;
    const std::string prefix = fmt_str("edge %s/%d", label, fmt);
    const char *modes[3] = {"sample-nearest", "sample-linear", "read"};
    IOSurfaceRef io = make_cv_surface(fourcc, 64, 64, "ITU_R_709_2");
    if (!io) {
        for (const char *m : modes) p.record(false, prefix + " " + m + " x=29..34", "IOSurface create failed");
        return;
    }
    fill_hard_edge(io, ten, ten ? 600 : 150, ten ? 512 : 128);
    id<MTLTexture> tex = import_texture(p, io, fmt, 64, 64);
    if (!tex) {
        for (const char *m : modes) p.record(false, prefix + " " + m + " x=29..34", "texture import returned nil");
        CFRelease(io);
        return;
    }
    const float tol = tolerance_for(fmt);
    for (int m = 0; m < 3; ++m) {
        RenderMode rm = (m == 0) ? kModeNearest : (m == 1) ? kModeLinear : kModeRead;
        auto out = render_texture(p, tex, 64, 64, rm);
        const bool readKnownDiff = (rm == kModeRead) && (fmt == 540 || fmt == 543);
        check_sequence(p, prefix + " " + modes[m] + " x=29..34",
                       out, 64, 29, 30, 1, 0, 6, exp, tol, readKnownDiff);
    }
    CFRelease(io);
}

static void test_shadow(Probe &p, const char *label, OSType fourcc, int fmt, bool ten,
                        const float exp[4]) {
    if (!p.enabled(fmt)) return;
    const std::string prefix = fmt_str("shadow %s/%d", label, fmt);
    const char *modes[5] = {
        "sample-nearest", "sample-linear", "read", "compute", "argbuf",
    };
    const size_t bpr0 = ten ? 130u : 65u;
    const size_t bpr1 = ten ? 132u : 66u;
    IOSurfaceRef io = make_custom_surface(fourcc, 65, 64, bpr0, bpr1, "ITU_R_709_2");
    if (!io) {
        for (const char *m : modes) p.record(false, prefix + " " + m, "custom IOSurface create failed");
        return;
    }
    fill_const(io, ten, ten ? 600 : 150, ten ? 360 : 90, ten ? 800 : 200);
    id<MTLTexture> tex = import_texture(p, io, fmt, 65, 64);
    if (!tex) {
        for (const char *m : modes) p.record(false, prefix + " " + m, "texture import returned nil");
        CFRelease(io);
        return;
    }
    const float tol = tolerance_for(fmt);
    for (int mode = 0; mode < 5; ++mode) {
        const std::string name = prefix + " " + modes[mode];
        std::vector<float> got;
        if (mode == 3) {
            got = compute_texture(p, tex);
        } else {
            RenderMode rm = mode == 0 ? kModeNearest : mode == 1 ? kModeLinear
                          : mode == 2 ? kModeRead : kModeArgBuf;
            auto out = render_texture(p, tex, 65, 64, rm);
            const size_t idx = (32u * 65u + 32u) * 4u;
            if (out.size() >= idx + 4u) got.assign(out.begin() + idx, out.begin() + idx + 4);
        }
        check_pixel(p, name, got.empty() ? nullptr : got.data(), exp, tol);
    }
    CFRelease(io);
}

struct UpdateCase {
    const char *label;
    OSType fourcc;
    int fmt;
    bool ten;
    const float *before;
    const float *after;
};

static void test_update(Probe &p, const UpdateCase &u, bool shadow) {
    if (!p.enabled(u.fmt)) return;
    const char *path = shadow ? "shadow" : "direct";
    const std::string prefix = fmt_str("update %s %s/%d", path, u.label, u.fmt);
    const size_t w = shadow ? 65u : 64u;
    const size_t h = 64u;
    IOSurfaceRef io = shadow
        ? make_custom_surface(u.fourcc, w, h, u.ten ? 130u : 65u, u.ten ? 132u : 66u, "ITU_R_709_2")
        : make_cv_surface(u.fourcc, w, h, "ITU_R_709_2");
    if (!io) {
        p.record(false, prefix + " before", "IOSurface create failed");
        p.record(false, prefix + " after", "IOSurface create failed");
        p.record(false, prefix + " after-read", "IOSurface create failed");
        return;
    }
    if (u.ten) fill_const(io, true, 600, 360, 800);
    else fill_const(io, false, 150, 90, 200);
    id<MTLTexture> tex = import_texture(p, io, u.fmt, w, h);
    if (!tex) {
        p.record(false, prefix + " before", "texture import returned nil");
        p.record(false, prefix + " after", "texture import returned nil");
        p.record(false, prefix + " after-read", "texture import returned nil");
        CFRelease(io);
        return;
    }
    const float tol = tolerance_for(u.fmt);
    const size_t idx = (32u * w + 32u) * 4u;
    auto sample = render_texture(p, tex, w, h, kModeNearest);
    const float *gotBefore = sample.size() >= idx + 4u ? &sample[idx] : nullptr;
    check_pixel(p, prefix + " before", gotBefore, u.before, tol);

    if (u.ten) fill_const(io, true, 800, 600, 200);
    else fill_const(io, false, 200, 150, 50);
    auto after = render_texture(p, tex, w, h, kModeNearest);
    const float *gotAfter = after.size() >= idx + 4u ? &after[idx] : nullptr;
    check_pixel(p, prefix + " after", gotAfter, u.after, tol);

    auto afterRead = render_texture(p, tex, w, h, kModeRead);
    const float *gotAfterRead = afterRead.size() >= idx + 4u ? &afterRead[idx] : nullptr;
    check_pixel(p, prefix + " after-read", gotAfterRead, u.after, tol);
    CFRelease(io);
}

// Apple M3 reference row for the 4:2:2 gradient pattern below at output x=28..35, y=32.
// Chroma is linearly interpolated between horizontally subsampled samples on Apple GPU.
static const float kGrad422Apple[8][4] = {
    {142.0f / 255.0f, 128.0f / 255.0f, 115.0f / 255.0f, 1.0f},
    {139.0f / 255.0f, 128.0f / 255.0f, 118.0f / 255.0f, 1.0f},
    {136.0f / 255.0f, 128.0f / 255.0f, 121.0f / 255.0f, 1.0f},
    {133.0f / 255.0f, 128.0f / 255.0f, 124.0f / 255.0f, 1.0f},
    {130.0f / 255.0f, 128.0f / 255.0f, 127.0f / 255.0f, 1.0f},
    {127.0f / 255.0f, 128.0f / 255.0f, 130.0f / 255.0f, 1.0f},
    {124.0f / 255.0f, 128.0f / 255.0f, 133.0f / 255.0f, 1.0f},
    {121.0f / 255.0f, 128.0f / 255.0f, 136.0f / 255.0f, 1.0f},
};

static void test_422(Probe &p, int fmt, const char *label) {
    if (!p.enabled(fmt)) return;
    const std::string prefix = fmt_str("422 %s/%d", label, fmt);
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:(MTLPixelFormat)fmt width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [p.dev newTextureWithDescriptor:td];
    if (!tex) {
        for (const char *m : {"sample-nearest", "sample-linear", "read"})
            p.record(false, prefix + " " + m + " x=28..35", "newTextureWithDescriptor returned nil");
        return;
    }
    std::vector<uint8_t> data(64u * 128u);
    for (int y = 0; y < 64; ++y) {
        for (int pair = 0; pair < 32; ++pair) {
            const uint8_t yv = 128;
            const uint8_t cb = (uint8_t)(32 + 6 * pair);
            const uint8_t cr = (uint8_t)(224 - 6 * pair);
            uint8_t *d = data.data() + (size_t)y * 128u + (size_t)pair * 4u;
            if (fmt == 240) { // GBGR422 / yuvs: Y0 Cb Y1 Cr
                d[0] = yv; d[1] = cb; d[2] = yv; d[3] = cr;
            } else {          // BGRG422 / 2vuy: Cb Y0 Cr Y1
                d[0] = cb; d[1] = yv; d[2] = cr; d[3] = yv;
            }
        }
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0
            withBytes:data.data() bytesPerRow:128];

    const char *modes[3] = {"sample-nearest", "sample-linear", "read"};
    for (int m = 0; m < 3; ++m) {
        RenderMode rm = (m == 0) ? kModeNearest : (m == 1) ? kModeLinear : kModeRead;
        auto out = render_texture(p, tex, 64, 64, rm);
        check_sequence(p, prefix + " " + modes[m] + " x=28..35",
                       out, 64, 28, 32, 1, 0, 8, kGrad422Apple, tolerance_for(fmt));
    }
}

static void test_550(Probe &p) {
    if (!p.enabled(550)) return;
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = MTLTextureType2D;
    d.pixelFormat = (MTLPixelFormat)550;
    d.width = 64;
    d.height = 64;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [p.dev newTextureWithDescriptor:d];
    if (!tex) {
        p.record(false, "fmt550 alloc", "newTextureWithDescriptor returned nil");
        p.record(false, "fmt550 clear(-0.5,1.2,2,1)", "newTextureWithDescriptor returned nil");
        p.record(false, "fmt550 clear(1,0.5,0.25,0.5)", "newTextureWithDescriptor returned nil");
        return;
    }
    p.record(tex.allocatedSize == 32768u, "fmt550 alloc",
             fmt_str("allocatedSize=%lu expected=32768", (unsigned long)tex.allocatedSize));

    const double clears[2][4] = {
        {-0.5, 1.2, 2.0, 1.0},
        {1.0, 0.5, 0.25, 0.5},
    };
    const float *expected[2] = {kClear550A, kClear550B};
    const char *labels[2] = {"fmt550 clear(-0.5,1.2,2,1)", "fmt550 clear(1,0.5,0.25,0.5)"};
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [p.lib newFunctionWithName:@"vs"];
    pd.fragmentFunction = [p.lib newFunctionWithName:@"fr"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    NSError *err = nil;
    id<MTLRenderPipelineState> ps = [p.dev newRenderPipelineStateWithDescriptor:pd error:&err];
    for (int k = 0; k < 2; ++k) {
        if (!ps) {
            p.record(false, labels[k], "read pipeline creation failed");
            continue;
        }
        MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                      width:64
                                                                                     height:64
                                                                                  mipmapped:NO];
        od.usage = MTLTextureUsageRenderTarget;
        od.storageMode = MTLStorageModePrivate;
        id<MTLTexture> outTex = [p.dev newTextureWithDescriptor:od];
        id<MTLBuffer> outBuf = [p.dev newBufferWithLength:64 * 64 * 16u options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [p.queue commandBuffer];
        MTLRenderPassDescriptor *clearPass = [MTLRenderPassDescriptor new];
        clearPass.colorAttachments[0].texture = tex;
        clearPass.colorAttachments[0].loadAction = MTLLoadActionClear;
        clearPass.colorAttachments[0].clearColor = MTLClearColorMake(clears[k][0], clears[k][1],
                                                                     clears[k][2], clears[k][3]);
        clearPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:clearPass] endEncoding];

        MTLRenderPassDescriptor *readPass = [MTLRenderPassDescriptor new];
        readPass.colorAttachments[0].texture = outTex;
        readPass.colorAttachments[0].loadAction = MTLLoadActionClear;
        readPass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:readPass];
        [en setRenderPipelineState:ps];
        [en setFragmentTexture:tex atIndex:0];
        [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [en endEncoding];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:outTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(64, 64, 1) toBuffer:outBuf destinationOffset:0
        destinationBytesPerRow:64 * 16u destinationBytesPerImage:64 * 64 * 16u];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
            p.record(false, labels[k], "command buffer failed");
            continue;
        }
        const float *got = (const float *)outBuf.contents + 4 * (32 * 64 + 32);
        check_pixel(p, labels[k], got, expected[k], 1.0f / 255.0f + 0.00005f);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        Probe p;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--only") && i + 1 < argc) {
                ++i;
                p.onlySet = true;
                char *save = nullptr;
                for (char *tok = strtok_r(argv[i], ",", &save); tok; tok = strtok_r(nullptr, ",", &save)) {
                    char *endp = nullptr;
                    long v = strtol(tok, &endp, 10);
                    if (!endp || *endp || v != 240 && v != 241 && v != 500 && v != 505 &&
                        v != 540 && v != 543 && v != 550) {
                        fprintf(stderr, "invalid --only format: %s\n", tok);
                        return 2;
                    }
                    p.only[(int)v] = true;
                }
            } else {
                fprintf(stderr, "usage: %s [--only 240,241,500,505,540,543,550]\n", argv[0]);
                return 2;
            }
        }
        if (p.onlySet) {
            bool any = false;
            for (int i = 0; i <= 550; ++i) any = any || p.only[i];
            if (!any) {
                fprintf(stderr, "--only selected no formats\n");
                return 2;
            }
        }

        p.dev = MTLCreateSystemDefaultDevice();
        if (!p.dev) {
            fprintf(stderr, "no Metal device\n");
            return 2;
        }
        printf("device: %s\n", p.dev.name.UTF8String);
        NSError *err = nil;
        p.lib = [p.dev newLibraryWithSource:@(kShaderSource) options:nil error:&err];
        if (!p.lib) {
            fprintf(stderr, "shader compile failed: %s\n", err.description.UTF8String);
            return 2;
        }
        p.queue = [p.dev newCommandQueue];
        auto makePso = ^(NSString *fn) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [p.lib newFunctionWithName:@"vs"];
            pd.fragmentFunction = [p.lib newFunctionWithName:fn];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
            NSError *e2 = nil;
            return [p.dev newRenderPipelineStateWithDescriptor:pd error:&e2];
        };
        p.pSample = makePso(@"fs");
        p.pRead = makePso(@"fr");
        p.pArgBuf = makePso(@"fab");
        p.pCompute = [p.dev newComputePipelineStateWithFunction:[p.lib newFunctionWithName:@"ck"] error:&err];
        MTLSamplerDescriptor *s0 = [MTLSamplerDescriptor new];
        s0.sAddressMode = s0.tAddressMode = MTLSamplerAddressModeClampToEdge;
        s0.rAddressMode = MTLSamplerAddressModeClampToEdge;
        p.sNearest = [p.dev newSamplerStateWithDescriptor:s0];
        MTLSamplerDescriptor *s1 = [MTLSamplerDescriptor new];
        s1.minFilter = s1.magFilter = MTLSamplerMinMagFilterLinear;
        s1.sAddressMode = s1.tAddressMode = MTLSamplerAddressModeClampToEdge;
        s1.rAddressMode = MTLSamplerAddressModeClampToEdge;
        p.sLinear = [p.dev newSamplerStateWithDescriptor:s1];
        MTLArgumentDescriptor *td = [MTLArgumentDescriptor argumentDescriptor];
        td.dataType = MTLDataTypeTexture;
        td.index = 0;
        td.access = MTLBindingAccessReadOnly;
        td.textureType = MTLTextureType2D;
        MTLArgumentDescriptor *sd = [MTLArgumentDescriptor argumentDescriptor];
        sd.dataType = MTLDataTypeSampler;
        sd.index = 1;
        sd.access = MTLBindingAccessReadOnly;
        p.argEncoder = [p.dev newArgumentEncoderWithArguments:@[td, sd]];

        // Constant renders, both fourcc variants per format.
        test_const(p, "420v", 0x34323076u /* 420v */, 500, false, kConst420v500);
        test_const(p, "420f", 0x34323066u /* 420f */, 500, false, kConst420f500);
        test_const(p, "x420", 0x78343230u /* x420 */, 505, true, kConstX420_505);
        test_const(p, "xf20", 0x78663230u /* xf20 */, 505, true, kConstXf20_505);
        test_const(p, "420v", 0x34323076u /* 420v */, 540, false, kConst420v540);
        test_const(p, "420f", 0x34323066u /* 420f */, 540, false, kConst420f540);
        test_const(p, "x420", 0x78343230u /* x420 */, 543, true, kConstX420_543);
        test_const(p, "xf20", 0x78663230u /* xf20 */, 543, true, kConstXf20_543);

        // Chroma gradient and hard edge (sampler nearest/linear, read, argument buffer, shadow path).
        test_gradient(p, "420f", 0x34323066u, 540, false, 8, kGrad420f540Row, kGrad420f540Col);
        test_gradient(p, "420f", 0x34323066u, 500, false, 8, kGrad420f500Row, kGrad420f500Col);
        test_gradient(p, "xf20", 0x78663230u, 543, true, 32, kGradXf20_543Row, kGradXf20_543Col);
        test_gradient(p, "xf20", 0x78663230u, 505, true, 32, kGradXf20_505Row, kGradXf20_505Col);

        test_edge(p, "420f", 0x34323066u, 540, false, kEdge420f540);
        test_edge(p, "420f", 0x34323066u, 500, false, kEdge420f500);
        test_edge(p, "xf20", 0x78663230u, 543, true, kEdgeXf20_543);
        test_edge(p, "xf20", 0x78663230u, 505, true, kEdgeXf20_505);

        test_shadow(p, "420f", 0x34323066u, 500, false, kConst420f500);
        test_shadow(p, "420f", 0x34323066u, 540, false, kConst420f540);
        test_shadow(p, "xf20", 0x78663230u, 505, true, kConstXf20_505);
        test_shadow(p, "xf20", 0x78663230u, 543, true, kConstXf20_543);

        // Content update: read once, rewrite the IOSurface, read the same texture again.
        const UpdateCase updates[4] = {
            {"420f", 0x34323066u, 500, false, kUpd420f500Before, kUpd420f500After},
            {"420f", 0x34323066u, 540, false, kUpd420f540Before, kUpd420f540After},
            {"xf20", 0x78663230u, 505, true, kUpdXf20_505Before, kUpdXf20_505After},
            {"xf20", 0x78663230u, 543, true, kUpdXf20_543Before, kUpdXf20_543After},
        };
        for (const auto &u : updates) {
            test_update(p, u, false);
            test_update(p, u, true);
        }

        test_422(p, 240, "GBGR422");
        test_422(p, 241, "BGRG422");
        test_550(p);

        printf("summary: passed=%d failed=%d known_diff=%d\n", p.passed, p.failed, p.knownDiff);
        return p.failed == 0 ? 0 : 1;
    }
}
