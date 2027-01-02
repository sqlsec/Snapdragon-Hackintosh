// SPDX-License-Identifier: MIT
// Host ASan/UBSan tests for Qualcomm DPU 9.2 HW FP16 (RGhA) scanout, lossless 10-bit '&b38',
// bit-exact 64 KiB LUT fallback, and 48 MiB internal SMMU slot geometry.
#include "X1EDpu10Bit.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

int main()
{
    using namespace x1e_10bit;

    // 1. Hardware SSPP_SRC_FORMAT / UNPACK_PATTERN encodings (DPU 9.2 spec)
    static_assert(kSrcFmtBgra8      == 0x000237FFu, "AR24");
    static_assert(kSrcFmtAr30       == 0x000277FFu, "AR30");
    static_assert(kSrcFmtXr30       == 0x000276FFu, "XR30");
    static_assert(kSrcFmtFp16       == 0x000337FFu, "ABGR16161616F");
    static_assert(kSrcFmtFp16Opaque == 0x000336FFu, "XBGR16161616F");
    static_assert(kUnpackBgra       == 0x03020001u, "BGRA unpack");
    static_assert(kUnpackRgba       == 0x03010002u, "RGBA unpack");

    // 2. Format classification across all modes (including default fp16HwMode=0 compatibility)
    {
        auto fDefault = classifyFormat(kFourccRGhA, true);
        assert(fDefault.kind == kScanFp16To10 && fDefault.srcFmt == kSrcFmtAr30 &&
               fDefault.unpack == kUnpackBgra && fDefault.bpp == 8u);

        auto f1 = classifyFormat(kFourccRGhA, true, 1);
        assert(f1.kind == kScanFp16Hw && f1.srcFmt == kSrcFmtFp16 &&
               f1.unpack == kUnpackRgba && f1.bpp == 8u);

        auto f2 = classifyFormat(kFourccRGhA, true, 2);
        assert(f2.kind == kScanFp16Hw && f2.srcFmt == kSrcFmtFp16Opaque &&
               f2.unpack == kUnpackRgba && f2.bpp == 8u);

        auto fOff = classifyFormat(kFourccRGhA, false, 1);
        assert(fOff.kind == kScanUnsupported);

        auto fB38 = classifyFormat(kFourccLosslessB3A8, true, 1);
        assert(fB38.kind == kScan10Bit && fB38.srcFmt == kSrcFmtAr30 &&
               fB38.unpack == kUnpackBgra && fB38.bpp == 4u);

        auto fB3A8 = classifyFormat(kFourccB3A8, true, 1);
        assert(fB3A8.kind == kScan10Bit && fB3A8.srcFmt == kSrcFmtAr30 && fB3A8.bpp == 4u);

        auto fW30R = classifyFormat(kFourccW30R, true, 1);
        assert(fW30R.kind == kScanXr10 && fW30R.srcFmt == kSrcFmtXr30 && fW30R.bpp == 4u);

        auto fBg = classifyFormat(kFourccBGRA, false, 1);
        assert(fBg.kind == kScanBgra8 && fBg.srcFmt == kSrcFmtBgra8 && fBg.bpp == 4u);
    }

    // 3. Exhaustive 65,536/65,536 bit-exact equivalence: convertRghaToL10rLut == convertRghaToL10r
    uint16_t lut[32768];
    buildHalfTo10BitLut(lut);

    constexpr uint32_t W = 256, H = 256;
    std::vector<uint16_t> src(W * H * 4);
    for (uint32_t i = 0; i < W * H; ++i) {
        src[i * 4 + 0] = static_cast<uint16_t>(i);
        src[i * 4 + 1] = static_cast<uint16_t>((i * 257u + 13u) & 0xFFFFu);
        src[i * 4 + 2] = static_cast<uint16_t>((65535u - i) & 0xFFFFu);
        src[i * 4 + 3] = 0x3C00u;
    }

    std::vector<uint32_t> ref(W * H), fast(W * H);
    std::vector<uint64_t> row(W);
    convertRghaToL10r(reinterpret_cast<const uint8_t *>(src.data()), W * 8u,
                      reinterpret_cast<uint8_t *>(ref.data()), W * 4u, W, H);
    convertRghaToL10rLut(reinterpret_cast<const uint8_t *>(src.data()), W * 8u,
                         reinterpret_cast<uint8_t *>(fast.data()), W * 4u, W, H,
                         row.data(), lut);

    for (uint32_t i = 0; i < W * H; ++i) {
        if (ref[i] != fast[i]) {
            std::fprintf(stderr, "MISMATCH at %u: ref=%#x fast=%#x\n", i, ref[i], fast[i]);
            return 1;
        }
    }

    // 4. 48 MiB internal DPU SMMU slot geometry for 2944x1840x8 RGhA
    constexpr uint32_t kWin = 0x0C000000u;
    constexpr uint32_t kSlots = 4u;
    constexpr uint32_t kSlotBytes = 48u << 20;
    constexpr uint32_t kCur = 0x18000000u;
    static_assert(kWin + kSlots * kSlotBytes == kCur, "4x48 MiB fits before cursor IOVA");
    constexpr uint32_t rghaBytes = 2944u * 8u * 1840u;
    static_assert(rghaBytes == 43335680u && rghaBytes < kSlotBytes, "RGhA fits in 48 MiB slot");
    static_assert(2944u * 8u <= 0xFFFFu, "RGhA stride fits in 16-bit SSPP_SRC_YSTRIDE0");

    std::printf("test_dpu_fp16_hw: PASS (65536/65536 bit-exact)\n");
    return 0;
}
