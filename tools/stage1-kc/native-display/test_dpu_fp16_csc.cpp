/* SPDX-License-Identifier: MIT */
#include "X1EDpuFp16Csc.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static uint64_t dblBits(double v)
{
    uint64_t b = 0;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

static double fp16ToDouble(uint16_t h)
{
    const int sign = (h >> 15) & 1;
    const int exp = (h >> 10) & 0x1F;
    const int frac = h & 0x3FF;
    double val = 0.0;
    if (exp == 0)
        val = std::ldexp(static_cast<double>(frac), -24);
    else if (exp < 31)
        val = std::ldexp(static_cast<double>(1024 + frac), exp - 25);
    else
        val = INFINITY;
    return sign ? -val : val;
}

static void testDoubleDecoding()
{
    uint32_t q16 = 0;
    // Exact nominal EDR factors: 1.0, 0.833333 (1/1.2), 0.670941 (1/1.49044), 0.186916 (1/5.35), 0.0625 (1/16)
    assert(x1e_fp16_csc::parseEdrFactorBits(dblBits(1.0), &q16) && q16 == 0x10000u);
    assert(x1e_fp16_csc::parseEdrFactorBits(dblBits(1.0 / 1.2), &q16) && std::abs(int(q16) - 54613) <= 1);
    assert(x1e_fp16_csc::parseEdrFactorBits(dblBits(1.0 / 1.49044), &q16) && std::abs(int(q16) - 43971) <= 1);
    assert(x1e_fp16_csc::parseEdrFactorBits(dblBits(1.0 / 5.35), &q16) && std::abs(int(q16) - 12250) <= 1);
    assert(x1e_fp16_csc::parseEdrFactorBits(dblBits(0.0625), &q16) && q16 == 0x01000u);

    // Clamping: >1.0 clamps to 1.0; tiny positive clamps to 1/16 floor.
    assert(x1e_fp16_csc::parseEdrFactorBits(dblBits(2.5), &q16) && q16 == 0x10000u);
    assert(x1e_fp16_csc::parseEdrFactorBits(dblBits(0.001), &q16) && q16 == 0x01000u);

    // Safety rejections: 0.0, -0.0, negative, NaN, +Inf, -Inf must return false (never blank display!).
    assert(!x1e_fp16_csc::parseEdrFactorBits(dblBits(0.0), &q16));
    assert(!x1e_fp16_csc::parseEdrFactorBits(dblBits(-0.0), &q16));
    assert(!x1e_fp16_csc::parseEdrFactorBits(dblBits(-0.5), &q16));
    assert(!x1e_fp16_csc::parseEdrFactorBits(dblBits(NAN), &q16));
    assert(!x1e_fp16_csc::parseEdrFactorBits(dblBits(INFINITY), &q16));
    assert(!x1e_fp16_csc::parseEdrFactorBits(dblBits(-INFINITY), &q16));

    // Headroom parsing: 1.0..16.0
    assert(x1e_fp16_csc::parseHeadroomBits(dblBits(5.35), &q16) && std::abs(int(q16) - int(std::llround(5.35 * 65536))) <= 1);
    assert(x1e_fp16_csc::parseHeadroomBits(dblBits(0.5), &q16) && q16 == 0x10000u);
    assert(x1e_fp16_csc::parseHeadroomBits(dblBits(32.0), &q16) && q16 == 0x100000u);
    assert(!x1e_fp16_csc::parseHeadroomBits(dblBits(0.0), &q16));
}

static void testGammaScaleAccuracy()
{
    // Bypass mode
    assert(x1e_fp16_csc::edrScaleQ16(12250u, 0) == 0x10000u);
    // Linear mode
    assert(x1e_fp16_csc::edrScaleQ16(12250u, 100) == 12250u);
    // Gamma 2.2 LUT across full range [1/16, 1.0]
    double maxErr22 = 0.0;
    for (uint32_t q = 0x1000u; q <= 0x10000u; q += 17u) {
        const uint32_t out = x1e_fp16_csc::edrScaleQ16(q, 220);
        const double expect = std::pow(static_cast<double>(q) / 65536.0, 1.0 / 2.2);
        const double got = static_cast<double>(out) / 65536.0;
        const double err = std::fabs(got - expect);
        if (err > maxErr22) maxErr22 = err;
    }
    assert(maxErr22 < 0.00015);

    // General gamma modes (180, 200, 240, 260) via pure-integer log2/exp2
    for (int g : {180, 200, 240, 260}) {
        double maxErr = 0.0;
        for (uint32_t q = 0x1000u; q <= 0x10000u; q += 64u) {
            const uint32_t out = x1e_fp16_csc::edrScaleQ16(q, g);
            const double expect = std::pow(static_cast<double>(q) / 65536.0, 100.0 / static_cast<double>(g));
            const double got = static_cast<double>(out) / 65536.0;
            const double err = std::fabs(got - expect);
            if (err > maxErr) maxErr = err;
        }
        assert(maxErr < 0.001);
    }

    // End-to-end physical luminance check at 5.35x headroom (142.8 nit SDR -> 764 nit panel):
    // SDR white (1.0) * scale -> (1.0 * s)^2.2 * 764 ~= 142.8 nits
    // HDR peak (5.35^(1/2.2)) * scale -> 1.0^2.2 * 764 = 764 nits
    uint32_t edrQ16 = 0;
    assert(x1e_fp16_csc::parseEdrFactorBits(dblBits(1.0 / 5.35), &edrQ16));
    const uint32_t scQ16 = x1e_fp16_csc::edrScaleQ16(edrQ16, 220);
    const uint16_t scFp16 = x1e_fp16_csc::q16ToFp16(scQ16);
    const double s = fp16ToDouble(scFp16);
    const double sdrNits = std::pow(1.0 * s, 2.2) * (142.779 * 5.35);
    const double hdrPeakIn = std::pow(5.35, 1.0 / 2.2);
    const double hdrOut = hdrPeakIn * s;
    assert(std::fabs(sdrNits - 142.779) < 0.3);
    assert(std::fabs(hdrOut - 1.0) < 0.002);
}

static void testFp16Conversions()
{
    assert(x1e_fp16_csc::q16ToFp16(0u) == 0x0000u);
    assert(x1e_fp16_csc::q16ToFp16(0x10000u) == 0x3C00u);
    assert(x1e_fp16_csc::q16ToFp16(0x08000u) == 0x3800u);
    assert(x1e_fp16_csc::q16ToFp16(0x04000u) == 0x3400u);
    assert(x1e_fp16_csc::q16ToFp16(0x01000u) == 0x2C00u);

    // Sweep every Q16 in [0x1000..0x10000] against IEEE-754 binary16 relative error <= 2^-11 (~0.049%)
    for (uint32_t q = 0x1000u; q <= 0x10000u; q += 7u) {
        const uint16_t h = x1e_fp16_csc::q16ToFp16(q);
        const double expected = static_cast<double>(q) / 65536.0;
        const double got = fp16ToDouble(h);
        assert(std::fabs(got - expected) <= expected * 0.00051);
    }

    assert(x1e_fp16_csc::fp16ToMilli(0x0000u) == 0);
    assert(x1e_fp16_csc::fp16ToMilli(0x3C00u) == 1000);
    assert(x1e_fp16_csc::fp16ToMilli(0x4000u) == 2000);
    assert(x1e_fp16_csc::fp16ToMilli(0x4C00u) == 16000);
    assert(x1e_fp16_csc::fp16ToMilli(0xBC00u) == -1000);
}

static void testRegisterProgrammingAndPccCompose()
{
    std::vector<uint32_t> mdp(0x8000u / 4u, 0u);
    // Pre-populate an unrelated bit (e.g. BIT(0)) in FP16_CSC_CFG to verify read-modify-write preserves it.
    mdp[(0x4200u) / 4u] = 0x1u;
    mdp[(0x6200u) / 4u] = 0x1u;

    const uint16_t sc = x1e_fp16_csc::q16ToFp16(x1e_fp16_csc::edrScaleQ16(12250u, 220));
    uint32_t rbCfg = 0, rbP0 = 0;
    x1e_fp16_csc::programVig01Fp16CscLocked(mdp.data(), sc, true, &rbCfg, &rbP0);

    assert(rbCfg == 0x5u);
    assert(rbP0 == sc);
    for (uint32_t base : {0x4200u, 0x6200u}) {
        assert(mdp[(base + 0x00u) / 4u] == 0x5u);
        assert(mdp[(base + 0x04u) / 4u] == sc);
        assert(mdp[(base + 0x08u) / 4u] == 0u);
        assert(mdp[(base + 0x0Cu) / 4u] == (uint32_t(sc) << 16));
        assert(mdp[(base + 0x10u) / 4u] == 0u);
        assert(mdp[(base + 0x14u) / 4u] == 0u);
        assert(mdp[(base + 0x18u) / 4u] == sc);
        assert(mdp[(base + 0x1Cu) / 4u] == 0x4C000000u);
        assert(mdp[(base + 0x20u) / 4u] == 0x4C000000u);
        assert(mdp[(base + 0x24u) / 4u] == 0x4C000000u);
        assert(mdp[(base + 0x28u) / 4u] == 0x3C000000u);
    }

    // Disable must clear BIT(2) while preserving BIT(0).
    x1e_fp16_csc::programVig01Fp16CscLocked(mdp.data(), x1e_fp16_csc::kFp16One, false, &rbCfg, &rbP0);
    assert(rbCfg == 0x1u);
    assert(mdp[0x4200u / 4u] == 0x1u);
    assert(mdp[0x6200u / 4u] == 0x1u);

    // PCC matrix scaling preserves sign and scales identity/off-diagonals cleanly.
    const uint32_t mat[3][3] = {
        {0x08000u, 0x3FF00u /* -256 */, 0u},
        {0u,       0x07000u,            0u},
        {0u,       0u,                  0x06000u},
    };
    uint32_t scaled[3][3] = {};
    x1e_fp16_csc::scalePccMatrix(mat, 0x08000u /* 0.5 */, scaled);
    assert(scaled[0][0] == 0x04000u);
    assert(scaled[0][1] == (uint32_t(-128) & 0x3FFFFu));
    assert(scaled[1][1] == 0x03800u);
    assert(scaled[2][2] == 0x03000u);
}

int main()
{
    testDoubleDecoding();
    testGammaScaleAccuracy();
    testFp16Conversions();
    testRegisterProgrammingAndPccCompose();
    std::printf("test_dpu_fp16_csc: ALL_PASSED\n");
    return 0;
}
