/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EVideoEffects.metal: Pure standard Mac2/Common2 Metal Compute shaders for
 * X1ECameraExtension native stream-side video effects:
 *   - BT.709 420v (R8Unorm + RG8Unorm) and BGRA8Unorm ingest & direct output
 *   - Joint Bilateral luma-guided person mask upsampling + adaptive temporal EMA
 *   - Background-aware Dual-Kawase + aperture-scaled Bokeh blur (Portrait Blur)
 *   - Foreground lift + background dim & radial vignette (Studio Lighting)
 *   - Aspect-fill 420v/BGRA replacement + linear-space premultiplied composite (Background Replacement)
 *   - Depth-layered procedural particle shaders for all 8 macOS Reaction effects
 *
 * Adreno X1-85 (NativeAdrenoMetalV2 Mac2/Common2) compatibility invariants:
 *   - ZERO MTLPixelFormatYCBCR8_420_2P (500)
 *   - ZERO MTLStorageModeMemoryless
 *   - ZERO Apple* TBDR imageblock / tile shaders / simdgroup matrix intrinsics
 *   - Precompiled at build time into default.metallib (zero runtime Clang compilation)
 */
#include <metal_stdlib>
using namespace metal;

constant uint kReactionNone       = 0u;
constant uint kReactionThumbsUp   = 1u;
constant uint kReactionThumbsDown = 2u;
constant uint kReactionBalloons   = 3u;
constant uint kReactionHeart      = 4u;
constant uint kReactionFireworks  = 5u;
constant uint kReactionRain       = 6u;
constant uint kReactionConfetti   = 7u;
constant uint kReactionLasers     = 8u;

struct X1EMaskRefineParams {
    uint width;
    uint height;
    uint resetTemporal;
    float sigmaRange;
};

struct X1EKawaseParams {
    uint dstWidth;
    uint dstHeight;
    float offset;
    uint maskWeightBg;
};

struct X1EBokehParams {
    uint width;
    uint height;
    float stepPx;
    uint horizontal;
};

struct X1EBgPrepareParams {
    uint dstWidth;
    uint dstHeight;
    uint srcWidth;
    uint srcHeight;
    uint fullRange;
};

struct X1EReactionSlot {
    uint kind;
    float progress;
    uint seed;
    float pad;
};

struct X1ECompositeParams {
    uint width;
    uint height;
    uint flags;          /* bit0=portrait, bit1=studioLight, bit2=bgReplace, bit3=reactions */
    float blurStrength;  /* [0..1] derived from PortraitEffectAperture (f/1.4..f/16.0) */
    float studioIntensity;
    uint reactionCount;
    float timeSec;
    float pad;
    X1EReactionSlot reactions[8];
};

static inline float3 bt709ToRgb(float yNorm, float2 uvNorm)
{
    float yy = (yNorm * 255.0f - 16.0f) / 219.0f;
    float cb = (uvNorm.x * 255.0f - 128.0f) / 224.0f;
    float cr = (uvNorm.y * 255.0f - 128.0f) / 224.0f;
    float r = yy + 1.5748f * cr;
    float g = yy - 0.1873f * cb - 0.4681f * cr;
    float b = yy + 1.8556f * cb;
    return saturate(float3(r, g, b));
}

static inline float3 bt709FullToRgb(float yNorm, float2 uvNorm)
{
    float yy = yNorm;
    float cb = (uvNorm.x * 255.0f - 128.0f) / 255.0f;
    float cr = (uvNorm.y * 255.0f - 128.0f) / 255.0f;
    float r = yy + 1.5748f * cr;
    float g = yy - 0.1873f * cb - 0.4681f * cr;
    float b = yy + 1.8556f * cb;
    return saturate(float3(r, g, b));
}

static inline float rgbToBt709Y(float3 rgb)
{
    float y = (16.0f + 219.0f * (0.2126f * rgb.r + 0.7152f * rgb.g + 0.0722f * rgb.b)) / 255.0f;
    return clamp(y, 16.0f / 255.0f, 235.0f / 255.0f);
}

static inline float2 rgbToBt709UV(float3 rgb)
{
    float cb = (128.0f + 224.0f * (-0.114572f * rgb.r - 0.385428f * rgb.g + 0.5f * rgb.b)) / 255.0f;
    float cr = (128.0f + 224.0f * (0.5f * rgb.r - 0.454153f * rgb.g - 0.045847f * rgb.b)) / 255.0f;
    return clamp(float2(cb, cr), 16.0f / 255.0f, 240.0f / 255.0f);
}

static inline float3 srgbToLinear(float3 c)
{
    float3 lo = c / 12.92f;
    float3 hi = pow(max((c + 0.055f) / 1.055f, float3(0.0f)), float3(2.4f));
    return select(hi, lo, c <= 0.04045f);
}

static inline float3 linearToSrgb(float3 c)
{
    c = max(c, float3(0.0f));
    float3 lo = c * 12.92f;
    float3 hi = 1.055f * pow(c, float3(1.0f / 2.4f)) - 0.055f;
    return saturate(select(hi, lo, c <= 0.0031308f));
}

static inline float hash11(float p)
{
    p = fract(p * 0.1031f);
    p *= p + 33.33f;
    p *= p + p;
    return fract(p);
}

static inline float2 hash21(float p)
{
    float3 p3 = fract(float3(p) * float3(0.1031f, 0.1030f, 0.0973f));
    p3 += dot(p3, p3.yzx + 33.33f);
    return fract((p3.xx + p3.yz) * p3.zy);
}

static inline float3 paletteColor(float t)
{
    return 0.52f + 0.48f * cos(6.2831853f * (t + float3(0.0f, 0.33f, 0.67f)));
}

/* Heart signed distance in local coords centered near (0,0), y-up. */
static inline float sdHeart(float2 p)
{
    p.x = abs(p.x);
    if (p.y + p.x > 1.0f) {
        return sqrt(dot(p - float2(0.25f, 0.75f), p - float2(0.25f, 0.75f))) - 0.35355339f;
    }
    float d1 = dot(p - float2(0.0f, 1.0f), p - float2(0.0f, 1.0f));
    float m = 0.5f * max(p.x + p.y, 0.0f);
    float d2 = dot(p - float2(m, m), p - float2(m, m));
    return sqrt(min(d1, d2)) * sign(p.x - p.y);
}

/* --------------------------------------------------------------------------
 * 1. Ingest kernels (420v R8+RG8 or BGRA -> working RGBA8 + R8 luma guide)
 * -------------------------------------------------------------------------- */
kernel void x1e_ingest_420v(
    texture2d<float, access::sample> srcY   [[texture(0)]],
    texture2d<float, access::sample> srcUV  [[texture(1)]],
    texture2d<float, access::write>  dstRgb [[texture(2)]],
    texture2d<float, access::write>  dstLum [[texture(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint w = dstRgb.get_width();
    uint h = dstRgb.get_height();
    if (gid.x >= w || gid.y >= h) return;

    constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = (float2(gid) + 0.5f) / float2(w, h);
    float yv = srcY.sample(lin, uv).r;
    float2 cbcr = srcUV.sample(lin, uv).rg;
    float3 rgb = bt709ToRgb(yv, cbcr);
    dstRgb.write(float4(rgb, 1.0f), gid);
    float luma = dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
    dstLum.write(float4(luma, 0.0f, 0.0f, 1.0f), gid);
}

kernel void x1e_ingest_bgra(
    texture2d<float, access::read>  srcBgra [[texture(0)]],
    texture2d<float, access::write> dstRgb  [[texture(1)]],
    texture2d<float, access::write> dstLum  [[texture(2)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint w = dstRgb.get_width();
    uint h = dstRgb.get_height();
    if (gid.x >= w || gid.y >= h) return;

    float4 px = srcBgra.read(gid);
    dstRgb.write(float4(px.rgb, 1.0f), gid);
    float luma = dot(px.rgb, float3(0.2126f, 0.7152f, 0.0722f));
    dstLum.write(float4(luma, 0.0f, 0.0f, 1.0f), gid);
}

/* --------------------------------------------------------------------------
 * 2. Joint Bilateral luma-guided mask refinement + adaptive temporal EMA
 * -------------------------------------------------------------------------- */
kernel void x1e_mask_refine_guided(
    texture2d<float, access::sample> rawMask  [[texture(0)]],
    texture2d<float, access::read>   prevMask [[texture(1)]],
    texture2d<float, access::read>   lumaTex  [[texture(2)]],
    texture2d<float, access::write>  outMask  [[texture(3)]],
    constant X1EMaskRefineParams &p           [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.width || gid.y >= p.height) return;

    constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 invSize = 1.0f / float2(p.width, p.height);
    float centerLuma = lumaTex.read(gid).r;
    float invTwoSigmaR2 = 1.0f / max(2.0f * p.sigmaRange * p.sigmaRange, 1e-4f);

    float sumW = 0.0f;
    float sumM = 0.0f;
    const int step = 2;
    for (int dy = -2; dy <= 2; ++dy) {
        int ny = clamp(int(gid.y) + dy * step, 0, int(p.height) - 1);
        for (int dx = -2; dx <= 2; ++dx) {
            int nx = clamp(int(gid.x) + dx * step, 0, int(p.width) - 1);
            float nLuma = lumaTex.read(uint2(nx, ny)).r;
            float dL = nLuma - centerLuma;
            float wRange = exp(-(dL * dL) * invTwoSigmaR2);
            float wSpat = exp(-float(dx * dx + dy * dy) * 0.25f);
            float w = wRange * wSpat;
            float2 nuv = (float2(float(nx), float(ny)) + 0.5f) * invSize;
            float m = rawMask.sample(lin, nuv).r;
            sumW += w;
            sumM += w * m;
        }
    }

    float guided = (sumW > 1e-5f) ? saturate(sumM / sumW) : rawMask.sample(lin, (float2(gid) + 0.5f) * invSize).r;
    /* Mild S-curve contrast cleanup to suppress wispy background noise while preserving soft hair transitions. */
    guided = smoothstep(0.06f, 0.94f, guided);

    float finalMask = guided;
    if (p.resetTemporal == 0u) {
        float prev = prevMask.read(gid).r;
        float delta = abs(guided - prev);
        float alpha = mix(0.28f, 0.85f, smoothstep(0.06f, 0.35f, delta));
        finalMask = mix(prev, guided, alpha);
    }

    outMask.write(float4(finalMask, 0.0f, 0.0f, 1.0f), gid);
}

/* --------------------------------------------------------------------------
 * 3. Background replacement preparation (aspect-fill center-crop)
 * -------------------------------------------------------------------------- */
static inline float2 aspectFillUv(uint2 gid, uint dstW, uint dstH, uint srcW, uint srcH)
{
    float2 uv = (float2(gid) + 0.5f) / float2(dstW, dstH);
    float dstAspect = float(dstW) / max(float(dstH), 1.0f);
    float srcAspect = float(srcW) / max(float(srcH), 1.0f);
    if (srcAspect > dstAspect) {
        float scale = dstAspect / srcAspect;
        uv.x = (uv.x - 0.5f) * scale + 0.5f;
    } else {
        float scale = srcAspect / dstAspect;
        uv.y = (uv.y - 0.5f) * scale + 0.5f;
    }
    return saturate(uv);
}

kernel void x1e_prepare_bg_bgra(
    texture2d<float, access::sample> srcBg  [[texture(0)]],
    texture2d<float, access::write>  dstBg  [[texture(1)]],
    constant X1EBgPrepareParams &p          [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstWidth || gid.y >= p.dstHeight) return;
    constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = aspectFillUv(gid, p.dstWidth, p.dstHeight, p.srcWidth, p.srcHeight);
    float4 c = srcBg.sample(lin, uv);
    dstBg.write(float4(c.rgb, 1.0f), gid);
}

kernel void x1e_prepare_bg_420v(
    texture2d<float, access::sample> srcY   [[texture(0)]],
    texture2d<float, access::sample> srcUV  [[texture(1)]],
    texture2d<float, access::write>  dstBg  [[texture(2)]],
    constant X1EBgPrepareParams &p          [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstWidth || gid.y >= p.dstHeight) return;
    constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = aspectFillUv(gid, p.dstWidth, p.dstHeight, p.srcWidth, p.srcHeight);
    float yv = srcY.sample(lin, uv).r;
    float2 cbcr = srcUV.sample(lin, uv).rg;
    float3 rgb = (p.fullRange != 0u) ? bt709FullToRgb(yv, cbcr) : bt709ToRgb(yv, cbcr);
    dstBg.write(float4(rgb, 1.0f), gid);
}

kernel void x1e_prepare_bg_fallback(
    texture2d<float, access::write> dstBg [[texture(0)]],
    constant X1EBgPrepareParams &p        [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstWidth || gid.y >= p.dstHeight) return;
    float2 uv = (float2(gid) + 0.5f) / float2(p.dstWidth, p.dstHeight);
    float2 d = uv - float2(0.5f, 0.42f);
    float radial = exp(-dot(d, d) * 2.2f);
    float3 c = mix(float3(0.08f, 0.10f, 0.14f), float3(0.20f, 0.24f, 0.30f), radial);
    dstBg.write(float4(c, 1.0f), gid);
}

/* --------------------------------------------------------------------------
 * 4. Dual-Kawase pyramid + separable bokeh blur for Portrait mode
 * -------------------------------------------------------------------------- */
kernel void x1e_kawase_downsample(
    texture2d<float, access::sample> srcTex  [[texture(0)]],
    texture2d<float, access::sample> maskTex [[texture(1)]],
    texture2d<float, access::write>  dstTex  [[texture(2)]],
    constant X1EKawaseParams &p              [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstWidth || gid.y >= p.dstHeight) return;

    constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = (float2(gid) + 0.5f) / float2(p.dstWidth, p.dstHeight);
    float2 hp = float2(p.offset) / float2(srcTex.get_width(), srcTex.get_height());

    float2 offs[5] = {
        float2(0.0f, 0.0f),
        float2(-hp.x, -hp.y),
        float2( hp.x, -hp.y),
        float2(-hp.x,  hp.y),
        float2( hp.x,  hp.y),
    };
    float baseW[5] = { 4.0f, 1.0f, 1.0f, 1.0f, 1.0f };

    float3 sumC = float3(0.0f);
    float sumW = 0.0f;
    for (int i = 0; i < 5; ++i) {
        float2 suv = saturate(uv + offs[i]);
        float3 c = srcTex.sample(lin, suv).rgb;
        float w = baseW[i];
        if (p.maskWeightBg != 0u) {
            float bgW = 1.0f - maskTex.sample(lin, suv).r;
            /* Keep small floor so completely foreground tiles still have valid fallback color. */
            w *= max(bgW, 0.04f);
        }
        sumC += c * w;
        sumW += w;
    }
    dstTex.write(float4(sumC / max(sumW, 1e-4f), 1.0f), gid);
}

kernel void x1e_bokeh_blur(
    texture2d<float, access::sample> srcTex [[texture(0)]],
    texture2d<float, access::write>  dstTex [[texture(1)]],
    constant X1EBokehParams &p              [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.width || gid.y >= p.height) return;

    constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 invSize = 1.0f / float2(p.width, p.height);
    float2 uv = (float2(gid) + 0.5f) * invSize;
    float2 dir = (p.horizontal != 0u) ? float2(invSize.x * p.stepPx, 0.0f) : float2(0.0f, invSize.y * p.stepPx);

    /* 13-tap smooth bokeh/gaussian profile (disc-like broad center with soft falloff). */
    const float weights[7] = { 0.145f, 0.135f, 0.115f, 0.088f, 0.056f, 0.028f, 0.0055f };
    float3 acc = srcTex.sample(lin, uv).rgb * weights[0];
    float wSum = weights[0];
    for (int i = 1; i <= 6; ++i) {
        float2 d = dir * float(i);
        acc += srcTex.sample(lin, saturate(uv + d)).rgb * weights[i];
        acc += srcTex.sample(lin, saturate(uv - d)).rgb * weights[i];
        wSum += 2.0f * weights[i];
    }
    dstTex.write(float4(acc / wSum, 1.0f), gid);
}

kernel void x1e_kawase_upsample(
    texture2d<float, access::sample> srcTex [[texture(0)]],
    texture2d<float, access::write>  dstTex [[texture(1)]],
    constant X1EKawaseParams &p             [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstWidth || gid.y >= p.dstHeight) return;

    constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = (float2(gid) + 0.5f) / float2(p.dstWidth, p.dstHeight);
    float2 hp = float2(p.offset) / float2(srcTex.get_width(), srcTex.get_height());

    float3 sum = float3(0.0f);
    sum += srcTex.sample(lin, saturate(uv + float2(-hp.x * 2.0f, 0.0f))).rgb;
    sum += srcTex.sample(lin, saturate(uv + float2(-hp.x, hp.y))).rgb * 2.0f;
    sum += srcTex.sample(lin, saturate(uv + float2(0.0f, hp.y * 2.0f))).rgb;
    sum += srcTex.sample(lin, saturate(uv + float2(hp.x, hp.y))).rgb * 2.0f;
    sum += srcTex.sample(lin, saturate(uv + float2(hp.x * 2.0f, 0.0f))).rgb;
    sum += srcTex.sample(lin, saturate(uv + float2(hp.x, -hp.y))).rgb * 2.0f;
    sum += srcTex.sample(lin, saturate(uv + float2(0.0f, -hp.y * 2.0f))).rgb;
    sum += srcTex.sample(lin, saturate(uv + float2(-hp.x, -hp.y))).rgb * 2.0f;
    dstTex.write(float4(sum / 12.0f, 1.0f), gid);
}

/* --------------------------------------------------------------------------
 * 5. Procedural depth-layered Reaction effects (all 8 standard macOS types)
 * -------------------------------------------------------------------------- */
static inline void blendOver(thread float4 &dst, float3 col, float alpha)
{
    float a = saturate(alpha);
    dst.rgb = dst.rgb + col * a * (1.0f - dst.a);
    dst.a = dst.a + a * (1.0f - dst.a);
}

static inline void blendOverPremul(thread float4 &dst, float4 srcPremul)
{
    float a = saturate(srcPremul.a);
    dst.rgb = dst.rgb + srcPremul.rgb * (1.0f - dst.a);
    dst.a = saturate(dst.a + a * (1.0f - dst.a));
}

static inline float4 evalSingleReaction(uint kind, float p, uint seed, float2 uv, float aspect, bool fgLayer)
{
    float env = smoothstep(0.0f, 0.08f, p) * (1.0f - smoothstep(0.84f, 1.0f, p));
    if (env <= 0.001f) return float4(0.0f);

    float4 acc = float4(0.0f);
    float sBase = float(seed) * 17.31f;

    if (kind == kReactionBalloons) {
        int startI = fgLayer ? 8 : 0;
        int endI = fgLayer ? 16 : 8;
        for (int i = startI; i < endI; ++i) {
            float fi = float(i) + sBase;
            float2 h = hash21(fi * 1.37f);
            float r = fgLayer ? (0.055f + 0.025f * h.y) : (0.040f + 0.022f * h.y);
            float bx = 0.08f + 0.84f * h.x + 0.045f * sin(p * 7.0f + fi);
            float by = 1.22f - p * (1.50f + 0.35f * h.y) - 0.12f * hash11(fi + 3.1f);
            float2 d = (uv - float2(bx, by)) * float2(aspect, 1.0f);
            float2 ell = d / float2(r * 0.86f, r * 1.08f);
            float dist = length(ell);
            if (dist < 1.0f) {
                float3 col = paletteColor(h.x * 1.7f + 0.1f * float(i));
                float shade = 0.55f + 0.45f * sqrt(max(0.0f, 1.0f - dot(ell, ell)));
                float spec = exp(-dot(ell - float2(-0.32f, -0.34f), ell - float2(-0.32f, -0.34f)) * 14.0f);
                float edgeA = smoothstep(1.0f, 0.88f, dist) * 0.88f * env;
                blendOver(acc, col * shade + float3(0.85f) * spec, edgeA);
            }
            /* Balloon string below bulb */
            if (d.y > r * 0.95f && d.y < r * 2.5f) {
                float sx = d.x - 0.008f * sin(d.y * 45.0f + p * 8.0f);
                float sw = smoothstep(0.0045f, 0.001f, abs(sx)) * 0.55f * env;
                blendOver(acc, float3(0.92f, 0.92f, 0.95f), sw);
            }
        }
    } else if (kind == kReactionConfetti) {
        int startI = fgLayer ? 14 : 0;
        int endI = fgLayer ? 28 : 14;
        for (int i = startI; i < endI; ++i) {
            float fi = float(i) + sBase;
            float2 h = hash21(fi * 2.13f);
            float cx = fract(h.x + 0.12f * sin(p * 5.5f + fi));
            float cy = -0.15f + p * (1.40f + 0.45f * h.y) + 0.10f * hash11(fi + 5.7f);
            float ang = p * (6.0f + 5.0f * h.y) + fi;
            float spin = 0.35f + 0.65f * abs(cos(ang * 1.3f));
            float2 d = (uv - float2(cx, cy)) * float2(aspect, 1.0f);
            float ca = cos(ang), sa = sin(ang);
            float2 rd = float2(ca * d.x - sa * d.y, sa * d.x + ca * d.y);
            float2 halfSz = float2(0.016f, 0.008f * spin) * (fgLayer ? 1.25f : 0.95f);
            float2 q = abs(rd) - halfSz;
            float boxD = max(q.x, q.y);
            if (boxD < 0.003f) {
                float3 col = paletteColor(h.x + 0.19f * float(i));
                float a = smoothstep(0.003f, -0.001f, boxD) * 0.92f * env;
                blendOver(acc, col, a);
            }
        }
    } else if (kind == kReactionHeart) {
        int startI = fgLayer ? 6 : 0;
        int endI = fgLayer ? 12 : 6;
        for (int i = startI; i < endI; ++i) {
            float fi = float(i) + sBase;
            float2 h = hash21(fi * 3.17f);
            float hx = 0.12f + 0.76f * h.x + 0.05f * sin(p * 6.0f + fi);
            float hy = 1.15f - p * (1.35f + 0.35f * h.y);
            float pulse = 1.0f + 0.10f * sin(p * 14.0f + fi);
            float sz = (fgLayer ? 0.075f : 0.055f) * (0.85f + 0.35f * h.y) * pulse;
            float2 d = (uv - float2(hx, hy)) * float2(aspect, 1.0f);
            float2 lp = float2(d.x, -d.y) / sz + float2(0.0f, 0.55f);
            float sd = sdHeart(lp);
            if (sd < 0.25f) {
                float core = smoothstep(0.04f, -0.04f, sd);
                float glow = exp(-max(sd, 0.0f) * 8.0f) * 0.45f;
                float3 col = mix(float3(1.0f, 0.22f, 0.45f), float3(1.0f, 0.06f, 0.20f), h.y);
                blendOver(acc, col + float3(0.35f, 0.15f, 0.20f) * core, (core * 0.88f + glow) * env);
            }
        }
    } else if (kind == kReactionFireworks) {
        int startB = fgLayer ? 2 : 0;
        int endB = fgLayer ? 4 : 2;
        for (int b = startB; b < endB; ++b) {
            float fb = float(b) + sBase;
            float t0 = 0.08f * float(b);
            float bp = saturate((p - t0) / 0.78f);
            if (bp <= 0.0f || bp >= 1.0f) continue;
            float2 h = hash21(fb * 4.71f);
            float2 center = float2(0.18f + 0.64f * h.x, 0.20f + 0.36f * h.y);
            float bEnv = smoothstep(0.0f, 0.06f, bp) * (1.0f - smoothstep(0.60f, 1.0f, bp));
            float3 bCol = paletteColor(h.x * 1.3f + 0.25f * float(b));
            for (int k = 0; k < 14; ++k) {
                float ang = (float(k) / 14.0f) * 6.2831853f + 0.3f * h.y;
                float spd = 0.28f + 0.14f * hash11(fb + float(k) * 1.7f);
                float2 vel = float2(cos(ang), sin(ang)) * spd;
                float2 pos = center + vel * bp + float2(0.0f, 0.22f * bp * bp);
                float2 d = (uv - pos) * float2(aspect, 1.0f);
                float dist = length(d);
                float spark = exp(-dist * 75.0f) * bEnv;
                if (spark > 0.005f) {
                    blendOver(acc, mix(bCol, float3(1.0f, 0.96f, 0.85f), 0.45f), spark * 0.95f);
                }
            }
        }
    } else if (kind == kReactionRain) {
        if (!fgLayer) {
            /* Moody overcast tint behind person */
            blendOver(acc, float3(0.10f, 0.16f, 0.28f), 0.24f * env);
        }
        int cols = fgLayer ? 18 : 26;
        float speed = fgLayer ? 3.8f : 2.6f;
        float2 puv = float2(uv.x * aspect + uv.y * 0.24f, uv.y);
        float gx = puv.x * float(cols);
        float cell = floor(gx);
        float fx = fract(gx) - 0.5f;
        float rnd = hash11(cell + sBase + (fgLayer ? 71.0f : 13.0f));
        float gy = fract(puv.y * (fgLayer ? 2.6f : 3.8f) - p * speed - rnd);
        float streak = smoothstep(0.12f, 0.0f, abs(fx)) * smoothstep(0.0f, 0.18f, gy) * smoothstep(0.55f, 0.18f, gy);
        float a = streak * (fgLayer ? 0.65f : 0.45f) * env;
        blendOver(acc, float3(0.70f, 0.85f, 1.0f), a);
    } else if (kind == kReactionLasers) {
        int startI = fgLayer ? 3 : 0;
        int endI = fgLayer ? 6 : 3;
        for (int i = startI; i < endI; ++i) {
            float fi = float(i) + sBase;
            float2 origin = float2((i & 1) == 0 ? 0.0f : 1.0f, (i < 3) ? 0.12f : 0.88f);
            float sweep = -0.65f + 1.30f * sin(p * 7.5f + fi * 1.4f);
            float2 dir = normalize(float2(((i & 1) == 0 ? 1.0f : -1.0f), sweep));
            float2 rel = (uv - origin) * float2(aspect, 1.0f);
            float proj = dot(rel, dir);
            if (proj > 0.0f) {
                float perp = abs(rel.x * dir.y - rel.y * dir.x);
                float core = exp(-perp * 110.0f);
                float glow = exp(-perp * 22.0f) * 0.42f;
                float3 col = paletteColor(0.15f * float(i) + p * 0.6f);
                blendOver(acc, col + float3(0.6f) * core, (core * 0.90f + glow) * env);
            }
        }
    } else if (kind == kReactionThumbsUp) {
        if (!fgLayer) {
            /* Golden celebratory starburst behind person */
            float2 d = (uv - float2(0.5f, 0.48f)) * float2(aspect, 1.0f);
            float r = length(d);
            float ang = atan2(d.y, d.x) + p * 2.2f;
            float rays = pow(max(0.0f, cos(ang * 10.0f)), 4.0f) * exp(-r * 2.2f);
            blendOver(acc, float3(1.0f, 0.82f, 0.28f), rays * 0.55f * env);
        } else {
            /* Rising warm golden orbs + glowing badge pulse in front */
            for (int i = 0; i < 10; ++i) {
                float fi = float(i) + sBase;
                float2 h = hash21(fi * 2.73f);
                float ox = 0.14f + 0.72f * h.x + 0.03f * sin(p * 8.0f + fi);
                float oy = 1.08f - p * (1.25f + 0.30f * h.y);
                float dist = length((uv - float2(ox, oy)) * float2(aspect, 1.0f));
                float orb = exp(-dist * 34.0f) * 0.85f * env;
                blendOver(acc, float3(1.0f, 0.86f, 0.32f), orb);
            }
            float2 badgeD = (uv - float2(0.18f, 0.24f - 0.04f * sin(p * 6.28318f))) * float2(aspect, 1.0f);
            float br = length(badgeD);
            float ring = exp(-abs(br - 0.075f) * 65.0f) + smoothstep(0.078f, 0.068f, br) * 0.55f;
            blendOver(acc, float3(1.0f, 0.80f, 0.18f), ring * 0.80f * env);
        }
    } else if (kind == kReactionThumbsDown) {
        if (!fgLayer) {
            /* Cool blue-indigo storm pulse behind person */
            float2 d = (uv - float2(0.5f, 0.35f)) * float2(aspect, 1.0f);
            float cloud = exp(-dot(d, d) * 3.5f);
            blendOver(acc, float3(0.22f, 0.36f, 0.68f), cloud * 0.42f * env);
        } else {
            /* Descending cool droplets + downward slate-blue emblem */
            for (int i = 0; i < 10; ++i) {
                float fi = float(i) + sBase;
                float2 h = hash21(fi * 3.41f);
                float ox = 0.14f + 0.72f * h.x;
                float oy = -0.08f + p * (1.25f + 0.30f * h.y);
                float dist = length((uv - float2(ox, oy)) * float2(aspect, 1.0f));
                float drop = exp(-dist * 36.0f) * 0.80f * env;
                blendOver(acc, float3(0.35f, 0.58f, 0.96f), drop);
            }
            float2 badgeD = (uv - float2(0.82f, 0.24f + 0.04f * sin(p * 6.28318f))) * float2(aspect, 1.0f);
            float br = length(badgeD);
            float ring = exp(-abs(br - 0.075f) * 65.0f) + smoothstep(0.078f, 0.068f, br) * 0.55f;
            blendOver(acc, float3(0.30f, 0.52f, 0.92f), ring * 0.80f * env);
        }
    }

    return acc;
}

/* --------------------------------------------------------------------------
 * 6. Unified linear-space compositing & effects kernel
 * -------------------------------------------------------------------------- */
kernel void x1e_composite_and_effects(
    texture2d<float, access::read>   srcRgb     [[texture(0)]],
    texture2d<float, access::sample> blurredBg  [[texture(1)]],
    texture2d<float, access::read>   replaceBg  [[texture(2)]],
    texture2d<float, access::read>   maskTex    [[texture(3)]],
    texture2d<float, access::write>  outRgb     [[texture(4)]],
    constant X1ECompositeParams &p              [[buffer(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.width || gid.y >= p.height) return;

    constexpr sampler lin(coord::normalized, address::clamp_to_edge, filter::linear);
    float2 uv = (float2(gid) + 0.5f) / float2(p.width, p.height);
    float aspect = float(p.width) / max(float(p.height), 1.0f);

    bool portraitOn   = (p.flags & 1u) != 0u;
    bool studioOn     = (p.flags & 2u) != 0u;
    bool bgReplaceOn  = (p.flags & 4u) != 0u;
    bool reactionsOn  = (p.flags & 8u) != 0u;

    float3 fgSrgb = srcRgb.read(gid).rgb;
    float mask = saturate(maskTex.read(gid).r);

    /* Choose base background: replaced background (blurred if Portrait also ON), blurred original, or sharp original. */
    float3 bgSharp = bgReplaceOn ? replaceBg.read(gid).rgb : fgSrgb;
    float3 bgSrgb = bgSharp;
    if (portraitOn) {
        float3 blurred = blurredBg.sample(lin, uv).rgb;
        float blendAmt = smoothstep(0.0f, 0.22f, p.blurStrength);
        bgSrgb = mix(bgSharp, blurred, blendAmt);
    }

    float3 fgLin = srgbToLinear(fgSrgb);
    float3 bgLin = srgbToLinear(bgSrgb);

    /* Studio Lighting: brighten foreground gently + dim background with natural radial vignette. */
    if (studioOn && p.studioIntensity > 0.001f) {
        float k = saturate(p.studioIntensity);
        /* Foreground key light lift with soft highlight shoulder */
        float3 fgLifted = fgLin * (1.0f + 0.34f * k) + float3(0.020f, 0.018f, 0.014f) * k;
        fgLin = fgLifted / (1.0f + 0.14f * k * fgLifted);

        /* Background studio dim + radial vignette */
        float2 dv = (uv - float2(0.5f, 0.44f)) * float2(aspect * 0.72f, 1.0f);
        float dist2 = dot(dv, dv);
        float dim = max(0.24f, 1.0f - (0.34f + 0.38f * dist2) * k);
        bgLin *= dim;
    }

    /* Background-depth reactions (occluded behind foreground person mask). */
    if (reactionsOn && p.reactionCount > 0u) {
        float4 bgFx = float4(0.0f);
        uint n = min(p.reactionCount, 8u);
        for (uint i = 0u; i < n; ++i) {
            float4 fx = evalSingleReaction(p.reactions[i].kind, p.reactions[i].progress, p.reactions[i].seed, uv, aspect, false);
            blendOverPremul(bgFx, fx);
        }
        if (bgFx.a > 0.001f) {
            bgLin = mix(bgLin, srgbToLinear(saturate(bgFx.rgb / max(bgFx.a, 1e-3f))), bgFx.a);
        }
    }

    /* Gentle edge despill on semi-transparent boundary when background differs from foreground. */
    if (bgReplaceOn) {
        float edge = 4.0f * mask * (1.0f - mask);
        float lumaFg = dot(fgLin, float3(0.2126f, 0.7152f, 0.0722f));
        fgLin = mix(fgLin, mix(fgLin, float3(lumaFg), 0.18f), edge * 0.35f);
    }

    /* Linear-space Premultiplied Alpha foreground-over-background composite. */
    float3 compLin = fgLin * mask + bgLin * (1.0f - mask);

    /* Foreground-depth reactions (floating in front of the person). */
    if (reactionsOn && p.reactionCount > 0u) {
        float4 fgFx = float4(0.0f);
        uint n = min(p.reactionCount, 8u);
        for (uint i = 0u; i < n; ++i) {
            float4 fx = evalSingleReaction(p.reactions[i].kind, p.reactions[i].progress, p.reactions[i].seed, uv, aspect, true);
            blendOverPremul(fgFx, fx);
        }
        if (fgFx.a > 0.001f) {
            compLin = mix(compLin, srgbToLinear(saturate(fgFx.rgb / max(fgFx.a, 1e-3f))), fgFx.a);
        }
    }

    outRgb.write(float4(linearToSrgb(compLin), 1.0f), gid);
}

/* --------------------------------------------------------------------------
 * 7. Output encoders (RGBA8 -> BT.709 420v R8+RG8 or BGRA8Unorm)
 * -------------------------------------------------------------------------- */
kernel void x1e_output_420v(
    texture2d<float, access::read>  srcRgb [[texture(0)]],
    texture2d<float, access::write> dstY   [[texture(1)]],
    texture2d<float, access::write> dstUV  [[texture(2)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint cw = dstUV.get_width();
    uint ch = dstUV.get_height();
    if (gid.x >= cw || gid.y >= ch) return;

    uint x0 = gid.x * 2u;
    uint y0 = gid.y * 2u;
    uint w = dstY.get_width();
    uint h = dstY.get_height();
    uint x1 = min(x0 + 1u, w - 1u);
    uint y1 = min(y0 + 1u, h - 1u);

    float3 c00 = srcRgb.read(uint2(x0, y0)).rgb;
    float3 c10 = srcRgb.read(uint2(x1, y0)).rgb;
    float3 c01 = srcRgb.read(uint2(x0, y1)).rgb;
    float3 c11 = srcRgb.read(uint2(x1, y1)).rgb;

    dstY.write(float4(rgbToBt709Y(c00), 0.0f, 0.0f, 1.0f), uint2(x0, y0));
    if (x0 + 1u < w) dstY.write(float4(rgbToBt709Y(c10), 0.0f, 0.0f, 1.0f), uint2(x1, y0));
    if (y0 + 1u < h) dstY.write(float4(rgbToBt709Y(c01), 0.0f, 0.0f, 1.0f), uint2(x0, y1));
    if (x0 + 1u < w && y0 + 1u < h) dstY.write(float4(rgbToBt709Y(c11), 0.0f, 0.0f, 1.0f), uint2(x1, y1));

    float3 avgRgb = 0.25f * (c00 + c10 + c01 + c11);
    float2 uv = rgbToBt709UV(avgRgb);
    dstUV.write(float4(uv.x, uv.y, 0.0f, 1.0f), gid);
}

kernel void x1e_output_bgra(
    texture2d<float, access::read>  srcRgb  [[texture(0)]],
    texture2d<float, access::write> dstBgra [[texture(1)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint w = dstBgra.get_width();
    uint h = dstBgra.get_height();
    if (gid.x >= w || gid.y >= h) return;

    float3 c = srcRgb.read(gid).rgb;
    dstBgra.write(float4(c, 1.0f), gid);
}
