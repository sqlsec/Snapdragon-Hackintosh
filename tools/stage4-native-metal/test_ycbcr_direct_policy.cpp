// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for the pure YCbCr 540/543 direct-import policy.
#include "YcbcrDirectPolicy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using namespace nmv2_ycbcr;

static int failures = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

static DirectBindRequest req(uint64_t fmt, uint32_t fourCC) {
    return DirectBindRequest{fmt, fourCC, 2u, 0u, kTextureType2D, 1u, 1u, 1u, kUsageShaderRead};
}

// Reference of the production nm_v2_compose_tex_swizzle() mapping: caller channel
// selectors are resolved through the base order; Zero/One pass through unchanged.
static uint8_t composeCaller(uint8_t child, const uint8_t base[4]) {
    switch (child) {
        case kSwizRed:   return base[0];
        case kSwizGreen: return base[1];
        case kSwizBlue:  return base[2];
        case kSwizAlpha: return base[3];
        default:         return child;
    }
}

int main() {
    const uint32_t four8[] = {kFourCC420v, kFourCC420f};
    const uint32_t four10[] = {kFourCCx420, kFourCCxf20};
    const uint32_t allFour[] = {kFourCC420v, kFourCC420f, kFourCCx420, kFourCCxf20};

    // 1. Allowed 540/543 combinations with both usage masks and every valid fourCC.
    for (uint32_t fc : four8) {
        DirectBindRequest r = req(540, fc);
        CHECK(shouldDirectBind(r));
        r.usage = kUsageShaderRead | kUsagePixelFormatView;
        CHECK(shouldDirectBind(r));
    }
    for (uint32_t fc : four10) {
        DirectBindRequest r = req(543, fc);
        CHECK(shouldDirectBind(r));
        r.usage = kUsageShaderRead | kUsagePixelFormatView;
        CHECK(shouldDirectBind(r));
    }

    // 2. Exact bit-depth pairing: 540 rejects 10-bit fourCCs, 543 rejects 8-bit fourCCs.
    for (uint32_t fc : four10) CHECK(!shouldDirectBind(req(540, fc)));
    for (uint32_t fc : four8) CHECK(!shouldDirectBind(req(543, fc)));

    // 3. 500 only pairs with 8-bit, 505 only with 10-bit; 501..504 / 506+ stay rejected.
    for (uint32_t fc : four8) CHECK(shouldDirectBind(req(500, fc)));
    for (uint32_t fc : four10) CHECK(!shouldDirectBind(req(500, fc)));
    for (uint32_t fc : four10) CHECK(shouldDirectBind(req(505, fc)));
    for (uint32_t fc : four8) CHECK(!shouldDirectBind(req(505, fc)));
    for (uint64_t fmt : {501ull, 502ull, 503ull, 504ull, 506ull, 507ull, 520ull, 541ull, 542ull, 544ull, 545ull, 550ull}) {
        for (uint32_t fc : allFour) CHECK(!shouldDirectBind(req(fmt, fc)));
    }
    // Legacy explicit bi-planar request with MTLPixelFormatInvalid (0) still accepted.
    for (uint32_t fc : allFour) CHECK(shouldDirectBind(req(0ull, fc)));
    // Non-YCbCr fourCC is never accepted.
    CHECK(!shouldDirectBind(req(540, 0x42475241u /* 'BGRA' */)));
    CHECK(!shouldDirectBind(req(543, 0x34323076u /* 420v (wrong depth) */)));

    // 4. Shape requirements: 2D, two planes, plane 0, one mip, one array layer, depth 1.
    for (uint64_t fmt : {500ull, 505ull, 540ull, 543ull}) {
        const uint32_t fc = (fmt == 500ull || fmt == 540ull) ? kFourCC420f : kFourCCxf20;
        DirectBindRequest r = req(fmt, fc);
        r.textureType = 3u; // MTLTextureType2DArray
        CHECK(!shouldDirectBind(r));
        r = req(fmt, fc); r.planeCount = 1u; CHECK(!shouldDirectBind(r));
        r = req(fmt, fc); r.planeCount = 3u; CHECK(!shouldDirectBind(r));
        r = req(fmt, fc); r.plane = 1u; CHECK(!shouldDirectBind(r));
        r = req(fmt, fc); r.mipmapLevelCount = 2u; CHECK(!shouldDirectBind(r));
        r = req(fmt, fc); r.arrayLength = 2u; CHECK(!shouldDirectBind(r));
        r = req(fmt, fc); r.depth = 2u; CHECK(!shouldDirectBind(r));
    }

    // 5. Usage requirements: only ShaderRead or ShaderRead|PixelFormatView.
    for (uint64_t fmt : {500ull, 505ull, 540ull, 543ull}) {
        const uint32_t fc = (fmt == 500ull || fmt == 540ull) ? kFourCC420v : kFourCCx420;
        for (uint64_t usage : {0ull, kUsagePixelFormatView, 1ull << 1 /* ShaderWrite */, 1ull << 2 /* RenderTarget */,
                               kUsageShaderRead | (1ull << 1), kUsageShaderRead | (1ull << 2),
                               kUsageShaderRead | kUsagePixelFormatView | (1ull << 2)}) {
            DirectBindRequest r = req(fmt, fc);
            r.usage = usage;
            CHECK(!shouldDirectBind(r));
        }
        DirectBindRequest r = req(fmt, fc);
        r.usage = kUsageShaderRead | kUsagePixelFormatView;
        CHECK(shouldDirectBind(r));
    }

    // 6. Channel order: 540/543 base order is R<-hardware blue (Cr), G<-hardware red (Y),
    // B<-hardware green (Cb), A<-ONE. Other direct formats keep identity.
    uint8_t base[4]{};
    baseSwizzleOrder(540, base);
    CHECK(base[0] == kSwizBlue && base[1] == kSwizRed && base[2] == kSwizGreen && base[3] == kSwizOne);
    baseSwizzleOrder(543, base);
    CHECK(base[0] == kSwizBlue && base[1] == kSwizRed && base[2] == kSwizGreen && base[3] == kSwizOne);
    baseSwizzleOrder(500, base);
    CHECK(base[0] == kSwizRed && base[1] == kSwizGreen && base[2] == kSwizBlue && base[3] == kSwizAlpha);
    baseSwizzleOrder(505, base);
    CHECK(base[0] == kSwizRed && base[1] == kSwizGreen && base[2] == kSwizBlue && base[3] == kSwizAlpha);

    // Default caller swizzle (Red,Green,Blue,Alpha) over 540/543 yields the base order itself.
    baseSwizzleOrder(540, base);
    const uint8_t callerDefault[4] = {kSwizRed, kSwizGreen, kSwizBlue, kSwizAlpha};
    uint8_t composed[4]{};
    for (int i = 0; i < 4; ++i) composed[i] = composeCaller(callerDefault[i], base);
    CHECK(composed[0] == kSwizBlue && composed[1] == kSwizRed && composed[2] == kSwizGreen && composed[3] == kSwizOne);

    // Caller overrides are layered on the base order: caller red=Green selects the
    // logical green channel (hardware red/Y); caller alpha=Alpha resolves to ONE.
    const uint8_t callerCustom[4] = {kSwizGreen, kSwizBlue, kSwizRed, kSwizAlpha};
    for (int i = 0; i < 4; ++i) composed[i] = composeCaller(callerCustom[i], base);
    CHECK(composed[0] == kSwizRed && composed[1] == kSwizGreen && composed[2] == kSwizBlue && composed[3] == kSwizOne);
    // Zero/One overrides stay literal.
    const uint8_t callerLiteral[4] = {kSwizZero, kSwizOne, kSwizAlpha, kSwizAlpha};
    for (int i = 0; i < 4; ++i) composed[i] = composeCaller(callerLiteral[i], base);
    CHECK(composed[0] == kSwizZero && composed[1] == kSwizOne && composed[2] == kSwizOne && composed[3] == kSwizOne);

    if (failures != 0) {
        std::fprintf(stderr, "FAIL: %d YCbCr direct-policy checks failed\n", failures);
        return 1;
    }
    std::printf("PASS: ycbcr direct policy (540/543 predicates + channel order)\n");
    return 0;
}
