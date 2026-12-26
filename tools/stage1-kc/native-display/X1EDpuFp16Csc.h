/* SPDX-License-Identifier: MIT */
/*
 * X1EDpuFp16Csc.h: Clean-room Qualcomm DPU 9.2 (X1E80100) VIG_0/VIG_1 SSPP
 * FP16 Color Space Conversion (SSPP_FP16_CSC) programmer and pure-integer EDR
 * headroom scaling math for macOS Extended Dynamic Range (IOMFB SwapSetDisplayEdr).
 *
 * Hardware register layout (from public Qualcomm DPU 9.x / SDE sde_hw_color_proc_v4
 * and kalama-sde-common.dtsi specifications):
 *   VIG_0 = MDP + 0x4000, VIG_1 = MDP + 0x6000
 *   FP16_CSC sub-block base = VIG_x + 0x200 (0x4200 / 0x6200):
 *     +0x00: FP16_CSC_CFG    BIT(2) = enable (read-modify-write preserves other FP16 bits)
 *     +0x04..+0x18: cfg_param_0[0..11], packed 2x IEEE-754 binary16 per 32-bit register:
 *       3x4 matrix [m00, m01, m02, off0, m10, m11, m12, off1, m20, m21, m22, off2]
 *     +0x1C..+0x28: cfg_param_1[0..7], packed 2x IEEE-754 binary16 per 32-bit register:
 *       clamp bounds [inR_min, inR_max, inG_min, inG_max, inB_min, inB_max, out_min, out_max]
 *   Flushed atomically with VIG_0 | VIG_1 via CTL_0_FLUSH (MDP + 0x15018, bits 0..1 = 0x3).
 *
 * Pure integer kernel math (no FPU/NEON registers used in XNU kernel mode):
 *   - Decodes IEEE-754 binary64 bits from IOMFBSwapRec SwapSetDisplayEdr (edr_factor = 1/headroom)
 *     and SwapSetDisplayEdrHeadroom to Q16.16.
 *   - Maps linear edr_factor in [1/16, 1.0] to gamma-domain diagonal pixel gain
 *     s = edr_factor^(100 / gammaMode) (default gammaMode = 220 for gamma 2.2 ICC TRC),
 *     converts s to round-to-nearest-even IEEE-754 binary16, and scales PCC S3.15 matrices
 *     for non-FP16 surfaces (such as idle XR10 'b3a8' frames at 1.2x headroom).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace x1e_fp16_csc {

static constexpr uint32_t kVig0Base            = 0x4000u;
static constexpr uint32_t kVig1Base            = 0x6000u;
static constexpr uint32_t kFp16CscOff          = 0x0200u;
static constexpr uint32_t kFp16CscEnBit        = (1u << 2);

static constexpr uint16_t kFp16Zero            = 0x0000u; // 0.0
static constexpr uint16_t kFp16One             = 0x3C00u; // 1.0
static constexpr uint16_t kFp16Sixteen         = 0x4C00u; // 16.0 (covers >16x EDR peak)

// Base IOMFBSwapRec offsets (add kBrightnessOffsetDelta: +0x60 on 26C60, +0 on 27.2).
// Verified against 26C60 IOMobileFramebuffer kern_SwapSetDisplayEdr / Headroom:
//   26C60 SwapSetDisplayEdr:         present=0x3BA, double=0x3DE
//   26C60 SwapSetDisplayEdrHeadroom: present=0x3BC, double=0x446
static constexpr size_t   kSwapEdrPresent      = 0x35Au;
static constexpr size_t   kSwapEdrFactor       = 0x37Eu;
static constexpr size_t   kSwapHeadroomPresent = 0x35Cu;
static constexpr size_t   kSwapHeadroomVal     = 0x3E6u;

static constexpr uint32_t kEdrUnitQ16          = 0x010000u; // 1.0
static constexpr uint32_t kEdrMinQ16           = 0x001000u; // 0.0625 (1/16, safety floor)
static constexpr uint32_t kHeadroomMaxQ16      = 0x100000u; // 16.0
static constexpr int      kDefaultGammaMode    = 220;       // gamma 2.2 (LEN8AC2 ICC TRC)

// Precomputed round(65536 * (i / 256)^(1 / 2.2)) for i = 0..256.
static constexpr uint32_t kPowInv22Q16[257] = {
    0u, 5270u, 7222u, 8684u, 9897u, 10953u, 11900u, 12763u, 13562u, 14308u, 15010u, 15674u,
    16307u, 16911u, 17490u, 18047u, 18585u, 19104u, 19607u, 20094u, 20569u, 21030u, 21479u, 21918u,
    22346u, 22764u, 23174u, 23575u, 23968u, 24353u, 24731u, 25103u, 25467u, 25826u, 26179u, 26526u,
    26868u, 27205u, 27537u, 27864u, 28186u, 28504u, 28818u, 29128u, 29434u, 29736u, 30035u, 30330u,
    30621u, 30910u, 31195u, 31477u, 31756u, 32032u, 32306u, 32576u, 32844u, 33109u, 33372u, 33632u,
    33890u, 34146u, 34399u, 34650u, 34899u, 35146u, 35391u, 35634u, 35874u, 36113u, 36350u, 36585u,
    36819u, 37050u, 37280u, 37508u, 37735u, 37960u, 38183u, 38405u, 38625u, 38844u, 39061u, 39277u,
    39491u, 39704u, 39916u, 40126u, 40335u, 40543u, 40749u, 40954u, 41158u, 41361u, 41563u, 41763u,
    41962u, 42160u, 42357u, 42553u, 42748u, 42942u, 43135u, 43326u, 43517u, 43707u, 43895u, 44083u,
    44270u, 44456u, 44641u, 44825u, 45008u, 45190u, 45371u, 45552u, 45731u, 45910u, 46088u, 46265u,
    46442u, 46617u, 46792u, 46966u, 47139u, 47311u, 47483u, 47654u, 47824u, 47994u, 48162u, 48331u,
    48498u, 48665u, 48831u, 48996u, 49160u, 49324u, 49488u, 49650u, 49812u, 49974u, 50135u, 50295u,
    50454u, 50613u, 50772u, 50930u, 51087u, 51243u, 51399u, 51555u, 51710u, 51864u, 52018u, 52171u,
    52324u, 52476u, 52628u, 52779u, 52930u, 53080u, 53229u, 53378u, 53527u, 53675u, 53823u, 53970u,
    54116u, 54263u, 54408u, 54554u, 54698u, 54843u, 54987u, 55130u, 55273u, 55416u, 55558u, 55699u,
    55840u, 55981u, 56122u, 56262u, 56401u, 56540u, 56679u, 56817u, 56955u, 57093u, 57230u, 57367u,
    57503u, 57639u, 57774u, 57910u, 58044u, 58179u, 58313u, 58447u, 58580u, 58713u, 58845u, 58978u,
    59110u, 59241u, 59372u, 59503u, 59634u, 59764u, 59893u, 60023u, 60152u, 60281u, 60409u, 60538u,
    60665u, 60793u, 60920u, 61047u, 61173u, 61300u, 61426u, 61551u, 61677u, 61802u, 61926u, 62051u,
    62175u, 62299u, 62422u, 62545u, 62668u, 62791u, 62913u, 63035u, 63157u, 63279u, 63400u, 63521u,
    63641u, 63762u, 63882u, 64002u, 64121u, 64241u, 64360u, 64478u, 64597u, 64715u, 64833u, 64951u,
    65069u, 65186u, 65303u, 65420u, 65536u,
};

// Precomputed round(65536 * log2(1 + i / 64)) for i = 0..64.
static constexpr uint32_t kLog2FracQ16[65] = {
    0u, 1466u, 2909u, 4331u, 5732u, 7112u, 8473u, 9814u, 11136u, 12440u, 13727u, 14996u,
    16248u, 17484u, 18704u, 19909u, 21098u, 22272u, 23433u, 24579u, 25711u, 26830u, 27936u, 29029u,
    30109u, 31178u, 32234u, 33279u, 34312u, 35334u, 36346u, 37346u, 38336u, 39316u, 40286u, 41246u,
    42196u, 43137u, 44068u, 44990u, 45904u, 46809u, 47705u, 48593u, 49472u, 50344u, 51207u, 52063u,
    52911u, 53751u, 54584u, 55410u, 56229u, 57040u, 57845u, 58643u, 59434u, 60219u, 60997u, 61769u,
    62534u, 63294u, 64047u, 64794u, 65536u,
};

// Precomputed round(65536 * 2^(i / 64)) for i = 0..64.
static constexpr uint32_t kExp2FracQ16[65] = {
    65536u, 66250u, 66971u, 67700u, 68438u, 69183u, 69936u, 70698u, 71468u, 72246u, 73032u, 73828u,
    74632u, 75444u, 76266u, 77096u, 77936u, 78785u, 79642u, 80510u, 81386u, 82273u, 83169u, 84074u,
    84990u, 85915u, 86851u, 87796u, 88752u, 89719u, 90696u, 91684u, 92682u, 93691u, 94711u, 95743u,
    96785u, 97839u, 98905u, 99982u, 101070u, 102171u, 103283u, 104408u, 105545u, 106694u, 107856u, 109031u,
    110218u, 111418u, 112631u, 113858u, 115098u, 116351u, 117618u, 118899u, 120194u, 121502u, 122825u, 124163u,
    125515u, 126882u, 128263u, 129660u, 131072u,
};

// Pure-integer IEEE-754 binary64 -> Q16.16 positive number decoder.
// Rejects NaN, Inf, negative, and zero values so malformed swaps never blank the display.
static inline bool decodePositiveDoubleBitsToQ16(uint64_t bits, uint32_t minQ16, uint32_t maxQ16, uint32_t *outQ16)
{
    if (!outQ16)
        return false;
    const uint64_t sign = bits >> 63;
    const int exp = static_cast<int>((bits >> 52) & 0x7FFu);
    const uint64_t frac = bits & ((1ULL << 52) - 1ULL);
    if (sign != 0ULL || exp == 0x7FF || exp == 0)
        return false; // negative, NaN/Inf, zero, or subnormal
    const int unbiased = exp - 1023;
    uint64_t q16 = 0ULL;
    if (unbiased < -17) {
        q16 = minQ16;
    } else if (unbiased >= 16) {
        q16 = maxQ16;
    } else {
        const uint64_t sig = (1ULL << 52) | frac;
        const int shift = 36 - unbiased; // 52 - 16 - unbiased
        if (shift >= 0)
            q16 = (sig + (shift > 0 ? (1ULL << (shift - 1)) : 0ULL)) >> shift;
        else
            q16 = sig << (-shift);
    }
    if (q16 < minQ16)
        q16 = minQ16;
    if (q16 > maxQ16)
        q16 = maxQ16;
    *outQ16 = static_cast<uint32_t>(q16);
    return true;
}

static inline bool parseEdrFactorBits(uint64_t bits, uint32_t *outQ16)
{
    return decodePositiveDoubleBitsToQ16(bits, kEdrMinQ16, kEdrUnitQ16, outQ16);
}

static inline bool parseHeadroomBits(uint64_t bits, uint32_t *outQ16)
{
    return decodePositiveDoubleBitsToQ16(bits, kEdrUnitQ16, kHeadroomMaxQ16, outQ16);
}

// Compute x^(100 / gammaMode) in Q16.16 for x in [kEdrMinQ16, kEdrUnitQ16].
// gammaMode == 0: bypass (returns 1.0); 100: linear; 220: exact 257-entry gamma-2.2 LUT;
// any other value in [50..400]: pure-integer log2/exp2 power approximation.
static inline uint32_t edrScaleQ16(uint32_t edrQ16, int gammaMode)
{
    if (gammaMode <= 0 || edrQ16 >= kEdrUnitQ16)
        return kEdrUnitQ16;
    if (edrQ16 < kEdrMinQ16)
        edrQ16 = kEdrMinQ16;
    if (gammaMode == 100)
        return edrQ16;
    if (gammaMode == 220) {
        const uint32_t idx = edrQ16 >> 8;     // 0..255
        const uint32_t frac = edrQ16 & 0xFFu; // 0..255
        const uint32_t a = kPowInv22Q16[idx];
        const uint32_t b = kPowInv22Q16[idx + 1u];
        return a + (((b - a) * frac + 128u) >> 8);
    }
    int g = gammaMode;
    if (g < 50) g = 50;
    if (g > 400) g = 400;

    // Normalize edrQ16 to m in [0x10000, 0x20000) so edr = m * 2^(-shift).
    uint32_t m = edrQ16;
    int shift = 0;
    while (m < kEdrUnitQ16) {
        m <<= 1;
        shift++;
    }
    // log2(m / 65536) in Q16.16 using 64-entry LUT on (m - 65536) in [0, 65536).
    const uint32_t rem = m - kEdrUnitQ16;
    const uint32_t li = rem >> 10;     // 0..63
    const uint32_t lf = rem & 0x3FFu;  // 0..1023
    const uint32_t la = kLog2FracQ16[li];
    const uint32_t lb = kLog2FracQ16[li + 1u];
    const int64_t log2Q16 = static_cast<int64_t>(la + (((lb - la) * lf + 512u) >> 10))
                            - (static_cast<int64_t>(shift) << 16); // <= 0

    // scaledLog2 = log2(edr) * 100 / g (<= 0, in Q16.16)
    const int64_t num = log2Q16 * 100LL;
    const int64_t scaledLog2 = (num - (g / 2)) / g; // negative rounding

    // Split scaledLog2 = intPart + fracPart where fracPart in [0, 65536), intPart <= 0.
    int64_t intPart = scaledLog2 >> 16;
    uint32_t fracPart = static_cast<uint32_t>(scaledLog2 - intPart * 65536LL);
    if (intPart < -15)
        return kEdrMinQ16;

    const uint32_t ei = fracPart >> 10;    // 0..63
    const uint32_t ef = fracPart & 0x3FFu; // 0..1023
    const uint32_t ea = kExp2FracQ16[ei];
    const uint32_t eb = kExp2FracQ16[ei + 1u];
    uint32_t val = ea + (((eb - ea) * ef + 512u) >> 10); // in [65536, 131072]

    if (intPart < 0) {
        const uint32_t rsh = static_cast<uint32_t>(-intPart);
        val = (val + (1u << (rsh - 1u))) >> rsh;
    }
    if (val < kEdrMinQ16) val = kEdrMinQ16;
    if (val > kEdrUnitQ16) val = kEdrUnitQ16;
    return val;
}

// Convert non-negative Q16.16 value to exact round-to-nearest-even IEEE-754 binary16.
static inline uint16_t q16ToFp16(uint32_t q16)
{
    if (q16 == 0u)
        return kFp16Zero;
    // Find MSB position (0..31): value = q16 * 2^-16 = (q16 / 2^msb) * 2^(msb - 16).
    int msb = 31 - __builtin_clz(q16);
    int exp = (msb - 16) + 15; // biased FP16 exponent
    if (exp >= 31)
        return 0x7BFFu; // max finite FP16 (65504)
    if (exp <= 0) {
        // Subnormal: value = mant * 2^-24 => mant = q16 * 2^8
        uint32_t mant = q16 << 8;
        if (mant > 0x03FFu) mant = 0x03FFu;
        return static_cast<uint16_t>(mant);
    }
    uint32_t mant = 0u;
    if (msb > 10) {
        const uint32_t shift = static_cast<uint32_t>(msb - 10);
        const uint32_t low = q16 & ((1u << shift) - 1u);
        const uint32_t half = 1u << (shift - 1u);
        mant = (q16 >> shift) & 0x03FFu;
        if (low > half || (low == half && (mant & 1u))) {
            mant++;
            if (mant >= 0x0400u) {
                mant = 0u;
                exp++;
                if (exp >= 31)
                    return 0x7BFFu;
            }
        }
    } else {
        mant = (q16 << (10 - msb)) & 0x03FFu;
    }
    return static_cast<uint16_t>((static_cast<uint32_t>(exp) << 10) | mant);
}

// Pure-integer IEEE-754 binary16 -> signed millivalues (e.g. 1.0 -> 1000, 2.14 -> 2140) for diagnostics.
static inline int32_t fp16ToMilli(uint16_t h)
{
    const bool neg = (h & 0x8000u) != 0;
    const int exp = (h >> 10) & 0x1F;
    const uint32_t frac = h & 0x03FFu;
    if (exp == 0x1F)
        return neg ? -999999 : 999999;
    uint64_t val = 0;
    if (exp == 0) {
        if (frac == 0) return 0;
        // subnormal: frac * 2^-24 * 1000
        val = (static_cast<uint64_t>(frac) * 1000ULL + (1ULL << 23)) >> 24;
    } else {
        const uint64_t sig = 1024ULL | frac;
        const int unbiased = exp - 15;
        const int shift = 10 - unbiased; // value = sig * 2^(-shift)
        if (shift >= 0) {
            if (shift >= 40) val = 0;
            else val = (sig * 1000ULL + (shift > 0 ? (1ULL << (shift - 1)) : 0ULL)) >> shift;
        } else {
            const int lsh = -shift;
            if (lsh > 20) val = 999999;
            else val = (sig * 1000ULL) << lsh;
        }
    }
    if (val > 999999ULL) val = 999999ULL;
    return neg ? -static_cast<int32_t>(val) : static_cast<int32_t>(val);
}

// Scale an S3.15 18-bit masked DSPP PCC 3x3 matrix by uniform gain scaleQ16 in [0, 0x10000].
static inline void scalePccMatrix(const uint32_t inMat[3][3], uint32_t scaleQ16, uint32_t outMat[3][3])
{
    static constexpr uint32_t kMask = 0x3FFFFu;
    if (scaleQ16 >= kEdrUnitQ16) {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                outMat[r][c] = inMat[r][c] & kMask;
        return;
    }
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            const uint32_t m = inMat[r][c] & kMask;
            const int32_t s15 = (m & 0x20000u) ? static_cast<int32_t>(m | ~kMask) : static_cast<int32_t>(m);
            const int64_t prod = static_cast<int64_t>(s15) * static_cast<int64_t>(scaleQ16);
            int64_t scaled = (prod >= 0) ? ((prod + 0x8000LL) >> 16) : -(((-prod) + 0x8000LL) >> 16);
            if (scaled < -0x20000LL) scaled = -0x20000LL;
            if (scaled >  0x1FFFFLL) scaled =  0x1FFFFLL;
            outMat[r][c] = static_cast<uint32_t>(static_cast<int32_t>(scaled)) & kMask;
        }
    }
}

// Program VIG_0 (MDP + 0x4200) and VIG_1 (MDP + 0x6200) SSPP_FP16_CSC with diagonal gain scaleFp16.
// Input clamp = [0.0, 16.0] (preserves extended HDR pixels up to 16.0), output clamp = [0.0, 1.0].
// Caller must hold fDpuCtlLock and flush CTL_0 (VIG_0 | VIG_1 = 0x3) to latch atomically.
static inline void programVig01Fp16CscLocked(volatile uint32_t *mdp, uint16_t scaleFp16, bool enable,
                                             uint32_t *outRbCfg0 = nullptr, uint32_t *outRbParam0 = nullptr)
{
    if (!mdp)
        return;
    static constexpr uint32_t kPipes[2] = { kVig0Base, kVig1Base };
    const uint32_t clampIn  = (static_cast<uint32_t>(kFp16Sixteen) << 16) | kFp16Zero;
    const uint32_t clampOut = (static_cast<uint32_t>(kFp16One) << 16)     | kFp16Zero;

    for (uint32_t i = 0u; i < 2u; ++i) {
        const uint32_t base = kPipes[i] + kFp16CscOff;
        if (enable) {
            // cfg_param_0[0..11]: 3x4 FP16 matrix (diagonal = scaleFp16, off-diagonals/offsets = 0)
            mdp[(base + 0x04u) / 4u] = static_cast<uint32_t>(scaleFp16);          // [m00=s, m01=0]
            mdp[(base + 0x08u) / 4u] = 0u;                                        // [m02=0, off0=0]
            mdp[(base + 0x0Cu) / 4u] = static_cast<uint32_t>(scaleFp16) << 16;    // [m10=0, m11=s]
            mdp[(base + 0x10u) / 4u] = 0u;                                        // [m12=0, off1=0]
            mdp[(base + 0x14u) / 4u] = 0u;                                        // [m20=0, m21=0]
            mdp[(base + 0x18u) / 4u] = static_cast<uint32_t>(scaleFp16);          // [m22=s, off2=0]
            // cfg_param_1[0..7]: input [0.0, 16.0] per channel, output [0.0, 1.0]
            mdp[(base + 0x1Cu) / 4u] = clampIn;                                   // [inR_min, inR_max]
            mdp[(base + 0x20u) / 4u] = clampIn;                                   // [inG_min, inG_max]
            mdp[(base + 0x24u) / 4u] = clampIn;                                   // [inB_min, inB_max]
            mdp[(base + 0x28u) / 4u] = clampOut;                                  // [out_min, out_max]
        }
        uint32_t cfg = mdp[base / 4u];
        cfg = enable ? (cfg | kFp16CscEnBit) : (cfg & ~kFp16CscEnBit);
        mdp[base / 4u] = cfg;
    }
    if (outRbCfg0)
        *outRbCfg0 = mdp[(kVig0Base + kFp16CscOff) / 4u];
    if (outRbParam0)
        *outRbParam0 = mdp[(kVig0Base + kFp16CscOff + 0x04u) / 4u];
}

} // namespace x1e_fp16_csc
