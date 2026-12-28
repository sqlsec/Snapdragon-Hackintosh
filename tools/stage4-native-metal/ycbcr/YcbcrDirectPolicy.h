// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Pure policy for zero-copy bi-planar YCbCr IOSurface imports (540/543 direct read).
// Rules follow docs/YOGA-NEXT-GOAL/index.md Y2 and the Apple GPU behavior measured by
// tools/stage4-native-metal/probes/ycbcr_format_probe.mm on macOS 27.3 (26C62).
#pragma once

#include <cstdint>

namespace nmv2_ycbcr {

// IOSurface fourCC values.
constexpr uint32_t kFourCC420v = 0x34323076u; // '420v' video-range 8-bit bi-planar
constexpr uint32_t kFourCC420f = 0x34323066u; // '420f' full-range 8-bit bi-planar
constexpr uint32_t kFourCCx420 = 0x78343230u; // 'x420' video-range 10-bit bi-planar
constexpr uint32_t kFourCCxf20 = 0x78663230u; // 'xf20' full-range 10-bit bi-planar

// Metal MTLTextureType2D and MTLTextureUsage bits (mirrored to keep this header host-only).
constexpr uint32_t kTextureType2D = 2u;
constexpr uint64_t kUsageShaderRead = 1ull << 0;
constexpr uint64_t kUsagePixelFormatView = 1ull << 4;

// Swizzle selector values match NM_A740_SWIZ_* in descriptors_a740.h so the frontend can
// pass them directly to nm_v2_compose_tex_swizzle.
enum SwizzleSelector : uint8_t {
    kSwizDefault = 0,
    kSwizZero = 1,
    kSwizOne = 2,
    kSwizRed = 3,
    kSwizGreen = 4,
    kSwizBlue = 5,
    kSwizAlpha = 6,
};

struct DirectBindRequest {
    uint64_t rawMtlFormat;
    uint32_t surfaceFourCC;
    uint32_t planeCount;
    uint32_t plane;
    uint32_t textureType;
    uint32_t mipmapLevelCount;
    uint32_t arrayLength;
    uint32_t depth;
    uint64_t usage;
};

constexpr bool is8BitBiPlanarFourCC(uint32_t fourCC) {
    return fourCC == kFourCC420v || fourCC == kFourCC420f;
}

constexpr bool is10BitBiPlanarFourCC(uint32_t fourCC) {
    return fourCC == kFourCCx420 || fourCC == kFourCCxf20;
}

constexpr bool isBiPlanarFourCC(uint32_t fourCC) {
    return is8BitBiPlanarFourCC(fourCC) || is10BitBiPlanarFourCC(fourCC);
}

// Exact format/fourCC pairing for the zero-copy direct import path:
//   500 / 540 -> 420v, 420f (8-bit); 505 / 543 -> x420, xf20 (10-bit).
// Invalid (0) preserves the pre-existing explicit bi-planar request compatibility.
constexpr bool isDirectBiPlanarFormat(uint64_t rawMtlFormat, uint32_t surfaceFourCC) {
    if (rawMtlFormat == 500ull || rawMtlFormat == 540ull) return is8BitBiPlanarFourCC(surfaceFourCC);
    if (rawMtlFormat == 505ull || rawMtlFormat == 543ull) return is10BitBiPlanarFourCC(surfaceFourCC);
    if (rawMtlFormat == 0ull) return isBiPlanarFourCC(surfaceFourCC);
    return false;
}

// Direct binding is allowed only for a full single-level 2D bi-planar plane-0 view whose
// usage is ShaderRead or ShaderRead | PixelFormatView. Everything else keeps the old
// rejection path (unmapped/unsupported format or dimension error).
constexpr bool shouldDirectBind(const DirectBindRequest &r) {
    if (!isDirectBiPlanarFormat(r.rawMtlFormat, r.surfaceFourCC)) return false;
    if (r.planeCount != 2u || r.plane != 0u) return false;
    if (r.textureType != kTextureType2D) return false;
    if (r.mipmapLevelCount != 1u || r.arrayLength != 1u || r.depth != 1u) return false;
    return r.usage == kUsageShaderRead ||
           r.usage == (kUsageShaderRead | kUsagePixelFormatView);
}

// Base channel order appended under the caller's swizzle.
// 540/543 hardware supplies raw (R=Y, G=Cb, B=Cr); Metal's YCbCr 420 presentation is
// (R=Cr, G=Y, B=Cb, A=1), i.e. select {BLUE, RED, GREEN, ONE}.
// Other direct formats keep the legacy identity order.
constexpr bool usesDirect540Or543Order(uint64_t rawMtlFormat) {
    return rawMtlFormat == 540ull || rawMtlFormat == 543ull;
}

constexpr void baseSwizzleOrder(uint64_t rawMtlFormat, uint8_t out[4]) {
    if (usesDirect540Or543Order(rawMtlFormat)) {
        out[0] = kSwizBlue;
        out[1] = kSwizRed;
        out[2] = kSwizGreen;
        out[3] = kSwizOne;
    } else {
        out[0] = kSwizRed;
        out[1] = kSwizGreen;
        out[2] = kSwizBlue;
        out[3] = kSwizAlpha;
    }
}

} // namespace nmv2_ycbcr
