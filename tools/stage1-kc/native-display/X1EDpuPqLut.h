/* SPDX-License-Identifier: MIT */
/*
 * X1EDpuPqLut.h — Clean-room Qualcomm DPU 9.2 (X1E80100) DSPP0/DSPP1 GC 10-bit
 * 1D LUT programmer for exact Gamma-2.2 -> SMPTE ST 2084 PQ encoding in hardware.
 *
 * Register layout derived from Qualcomm DPU 9.2 / SDM845+ DSPP GC v1.0.8 spec:
 *   DSPP_0 = MDP + 0x54000, GC_0 = DSPP_0 + 0x17C0 = MDP + 0x557C0
 *   DSPP_1 = MDP + 0x56000, GC_1 = DSPP_1 + 0x17C0 = MDP + 0x577C0
 *     +0x00 GC_OP_MODE  (BIT(0)=EN, BIT(1)=8B_ROUND_EN=0 for 10-bit)
 *     +0x04 GC_C0       (512 dwords = 1024 x 10-bit packed even|(odd<<16), Green)
 *     +0x08 GC_C0_INDEX (write 0 before LUT fill)
 *     +0x0C GC_C1       (Blue)
 *     +0x10 GC_C1_INDEX
 *     +0x14 GC_C2       (Red)
 *     +0x18 GC_C2_INDEX
 *     +0x1C GC_LUT_SWAP (write BIT(0) to swap active LUT bank on flush)
 *   CTL_0 = MDP + 0x15000:
 *     +0x13C CTL_DSPP0_FLUSH (BIT(5) = GC)
 *     +0x140 CTL_DSPP1_FLUSH (BIT(5) = GC)
 *     +0x018 CTL_FLUSH       (BIT(29) = DSPP)
 *
 * Pure integer arithmetic (no floating-point instructions in XNU kernel mode):
 *   log2(Y) = log2(peakNits / 10000) + gamma * log2(k / 1023)
 *   PQ^-1(2^x) interpolated from 257-entry Q0.16 table over x in [-28, 0] (<= 1 LSB error).
 */
#pragma once

#include <stdint.h>

namespace x1e_pq_lut {

static constexpr uint32_t kDspp0GcOff       = 0x557C0u;
static constexpr uint32_t kDspp1GcOff       = 0x577C0u;
static constexpr uint32_t kGcOpModeOff      = 0x00u;
static constexpr uint32_t kGcC0Off          = 0x04u;
static constexpr uint32_t kGcC0IndexOff     = 0x08u;
static constexpr uint32_t kGcC1Off          = 0x0Cu;
static constexpr uint32_t kGcC1IndexOff     = 0x10u;
static constexpr uint32_t kGcC2Off          = 0x14u;
static constexpr uint32_t kGcC2IndexOff     = 0x18u;
static constexpr uint32_t kGcLutSwapOff     = 0x1Cu;
static constexpr uint32_t kGcOpEnable10Bit  = 0x01u; // BIT(0)=EN, BIT(1)=0 (10-bit)
static constexpr uint32_t kGcLutPairs       = 512u;  // 512 dwords = 1024 entries

static constexpr uint32_t kCtl0Off          = 0x15000u;
static constexpr uint32_t kCtlDspp0FlushOff = 0x13Cu;
static constexpr uint32_t kCtlDspp1FlushOff = 0x140u;
static constexpr uint32_t kCtlFlushOff      = 0x018u;
static constexpr uint32_t kDsppGcFlushBit   = (1u << 5);
static constexpr uint32_t kCtlFlushDsppBit  = (1u << 29);

// log2(1023) in Q16.16 = 9.99858919 * 65536 = 655268
static constexpr int32_t  kLog2_1023_Q16    = 655268;
// log2(10000) in Q16.16 = 13.28771238 * 65536 = 870823
static constexpr int32_t  kLog2_10000_Q16   = 870823;
// log2(10000000) in Q16.16 = 23.25349666 * 65536 = 1523941 (10000 nits in milliNits)
static constexpr int32_t  kLog2_10M_Q16     = 1523941;
// log2 domain for kPqInvLog2Lut: [-28.0, 0.0] in Q16.16
static constexpr int32_t  kPqLogMinQ16      = -28 * 65536;
static constexpr int32_t  kPqLogSpanQ16     =  28 * 65536;

static constexpr uint32_t kLog2FracLut[257] = {
    0u, 369u, 736u, 1102u, 1466u, 1829u, 2190u, 2551u, 2909u, 3267u, 3623u, 3978u,
    4331u, 4683u, 5034u, 5384u, 5732u, 6079u, 6425u, 6769u, 7112u, 7454u, 7795u, 8134u,
    8473u, 8810u, 9146u, 9480u, 9814u, 10146u, 10477u, 10807u, 11136u, 11464u, 11791u, 12116u,
    12440u, 12764u, 13086u, 13407u, 13727u, 14046u, 14363u, 14680u, 14996u, 15310u, 15624u, 15937u,
    16248u, 16559u, 16868u, 17177u, 17484u, 17791u, 18096u, 18401u, 18704u, 19007u, 19308u, 19609u,
    19909u, 20207u, 20505u, 20802u, 21098u, 21393u, 21687u, 21980u, 22272u, 22564u, 22854u, 23144u,
    23433u, 23720u, 24007u, 24293u, 24579u, 24863u, 25146u, 25429u, 25711u, 25992u, 26272u, 26551u,
    26830u, 27108u, 27384u, 27660u, 27936u, 28210u, 28484u, 28757u, 29029u, 29300u, 29571u, 29840u,
    30109u, 30378u, 30645u, 30912u, 31178u, 31443u, 31707u, 31971u, 32234u, 32496u, 32758u, 33019u,
    33279u, 33538u, 33797u, 34055u, 34312u, 34569u, 34825u, 35080u, 35334u, 35588u, 35841u, 36094u,
    36346u, 36597u, 36847u, 37097u, 37346u, 37595u, 37842u, 38090u, 38336u, 38582u, 38827u, 39072u,
    39316u, 39559u, 39802u, 40044u, 40286u, 40527u, 40767u, 41006u, 41246u, 41484u, 41722u, 41959u,
    42196u, 42432u, 42667u, 42902u, 43137u, 43370u, 43603u, 43836u, 44068u, 44300u, 44530u, 44761u,
    44990u, 45220u, 45448u, 45676u, 45904u, 46131u, 46357u, 46583u, 46809u, 47034u, 47258u, 47482u,
    47705u, 47928u, 48150u, 48372u, 48593u, 48813u, 49034u, 49253u, 49472u, 49691u, 49909u, 50127u,
    50344u, 50560u, 50776u, 50992u, 51207u, 51422u, 51636u, 51850u, 52063u, 52276u, 52488u, 52700u,
    52911u, 53122u, 53332u, 53542u, 53751u, 53960u, 54169u, 54377u, 54584u, 54791u, 54998u, 55204u,
    55410u, 55615u, 55820u, 56025u, 56229u, 56432u, 56635u, 56838u, 57040u, 57242u, 57443u, 57644u,
    57845u, 58045u, 58245u, 58444u, 58643u, 58841u, 59039u, 59237u, 59434u, 59631u, 59827u, 60023u,
    60219u, 60414u, 60609u, 60803u, 60997u, 61190u, 61384u, 61576u, 61769u, 61961u, 62152u, 62343u,
    62534u, 62725u, 62915u, 63104u, 63294u, 63483u, 63671u, 63859u, 64047u, 64234u, 64421u, 64608u,
    64794u, 64980u, 65166u, 65351u, 65536u,
};

static constexpr uint16_t kPqInvLog2Lut[257] = {
    61u, 64u, 67u, 70u, 73u, 76u, 80u, 83u, 87u, 91u, 95u, 100u,
    104u, 109u, 114u, 119u, 125u, 130u, 136u, 143u, 149u, 156u, 163u, 170u,
    178u, 186u, 194u, 203u, 212u, 222u, 232u, 242u, 253u, 264u, 276u, 288u,
    301u, 314u, 328u, 342u, 357u, 373u, 389u, 406u, 424u, 442u, 461u, 481u,
    502u, 523u, 545u, 569u, 593u, 618u, 644u, 671u, 699u, 728u, 758u, 789u,
    822u, 855u, 890u, 926u, 964u, 1003u, 1043u, 1085u, 1128u, 1173u, 1219u, 1267u,
    1316u, 1368u, 1421u, 1475u, 1532u, 1590u, 1651u, 1713u, 1778u, 1844u, 1913u, 1984u,
    2057u, 2132u, 2210u, 2290u, 2372u, 2457u, 2545u, 2635u, 2727u, 2823u, 2921u, 3022u,
    3126u, 3233u, 3343u, 3456u, 3571u, 3690u, 3813u, 3938u, 4067u, 4199u, 4335u, 4473u,
    4616u, 4762u, 4912u, 5065u, 5222u, 5382u, 5547u, 5715u, 5887u, 6064u, 6244u, 6428u,
    6616u, 6808u, 7005u, 7205u, 7410u, 7619u, 7833u, 8050u, 8272u, 8499u, 8730u, 8965u,
    9205u, 9449u, 9698u, 9951u, 10209u, 10471u, 10738u, 11009u, 11285u, 11566u, 11852u, 12142u,
    12436u, 12736u, 13040u, 13348u, 13661u, 13979u, 14302u, 14629u, 14961u, 15297u, 15638u, 15984u,
    16334u, 16688u, 17047u, 17411u, 17779u, 18152u, 18529u, 18910u, 19296u, 19686u, 20081u, 20479u,
    20882u, 21289u, 21700u, 22115u, 22535u, 22958u, 23385u, 23816u, 24251u, 24690u, 25133u, 25579u,
    26029u, 26482u, 26939u, 27399u, 27863u, 28330u, 28800u, 29274u, 29751u, 30230u, 30713u, 31199u,
    31687u, 32179u, 32673u, 33169u, 33669u, 34170u, 34674u, 35181u, 35690u, 36201u, 36714u, 37229u,
    37747u, 38266u, 38787u, 39309u, 39834u, 40360u, 40887u, 41416u, 41947u, 42478u, 43011u, 43545u,
    44080u, 44616u, 45153u, 45691u, 46229u, 46769u, 47308u, 47849u, 48390u, 48931u, 49472u, 50014u,
    50556u, 51098u, 51640u, 52183u, 52725u, 53266u, 53808u, 54349u, 54890u, 55431u, 55971u, 56510u,
    57049u, 57587u, 58124u, 58661u, 59196u, 59731u, 60265u, 60797u, 61329u, 61859u, 62388u, 62916u,
    63443u, 63968u, 64492u, 65014u, 65535u,
};

// Exact integer log2(v) in Q16.16 for v >= 1 (error < 1e-4).
static inline int32_t log2Q16(uint32_t v)
{
    if (v <= 1u)
        return 0;
    const unsigned msb = 31u - static_cast<unsigned>(__builtin_clz(v));
    // Shift mantissa so bit 16 is the implicit 1 (16 fractional bits, top 8 = LUT index, bottom 8 = interp)
    uint32_t frac16;
    if (msb >= 16u)
        frac16 = (v >> (msb - 16u)) & 0xFFFFu;
    else
        frac16 = (v << (16u - msb)) & 0xFFFFu;
    const uint32_t idx = frac16 >> 8;
    const uint32_t rem = frac16 & 0xFFu;
    const uint32_t y0  = kLog2FracLut[idx];
    const uint32_t y1  = kLog2FracLut[idx + 1u];
    const uint32_t f   = y0 + (((y1 - y0) * rem + 128u) >> 8);
    return static_cast<int32_t>((msb << 16) + f);
}

// Evaluate Gamma-to-SMPTE ST 2084 PQ 10-bit code for input k in [0..1023].
// peakMilliNits: optical luminance at k=1023 in milliNits (1..10000000, e.g. 5000..993000).
// gammaX100: input display gamma * 100 (default 220 = gamma 2.20).
static inline uint16_t gammaToPqCode10MilliNits(uint32_t k, uint32_t peakMilliNits, uint32_t gammaX100 = 220u)
{
    if (k == 0u || peakMilliNits == 0u)
        return 0u;
    if (k > 1023u)
        k = 1023u;
    if (peakMilliNits > 10000000u)
        peakMilliNits = 10000000u;

    // log2(k / 1023) in Q16.16 (<= 0)
    const int64_t logK    = static_cast<int64_t>(log2Q16(k)) - static_cast<int64_t>(kLog2_1023_Q16);
    // log2(peakMilliNits / 10000000) in Q16.16
    const int64_t logPeak = static_cast<int64_t>(log2Q16(peakMilliNits)) - static_cast<int64_t>(kLog2_10M_Q16);
    // x = log2(Y) in Q16.16
    const int64_t xQ16    = logPeak + (logK * static_cast<int64_t>(gammaX100)) / 100LL;

    if (xQ16 <= kPqLogMinQ16)
        return 0u;
    if (xQ16 >= 0LL)
        return 1023u;

    // Map xQ16 in [-28*65536, 0] -> pos in [0, 256] in Q16.16
    const uint64_t offQ16 = static_cast<uint64_t>(xQ16 - kPqLogMinQ16);
    const uint64_t posQ16 = (offQ16 * 256ULL) / 28ULL;
    const uint32_t idx    = static_cast<uint32_t>(posQ16 >> 16);
    const uint32_t frac   = static_cast<uint32_t>(posQ16 & 0xFFFFu);
    if (idx >= 256u)
        return 1023u;

    const uint32_t v0   = kPqInvLog2Lut[idx];
    const uint32_t v1   = kPqInvLog2Lut[idx + 1u];
    const uint32_t val16 = v0 + (((v1 - v0) * frac + 32768u) >> 16);
    const uint32_t code  = (val16 * 1023u + 32767u) / 65535u;
    return static_cast<uint16_t>(code > 1023u ? 1023u : code);
}

static inline uint16_t gammaToPqCode10(uint32_t k, uint32_t peakNits, uint32_t gammaX100 = 220u)
{
    if (peakNits > 10000u)
        peakNits = 10000u;
    return gammaToPqCode10MilliNits(k, peakNits * 1000u, gammaX100);
}

// Program both DSPP_0 and DSPP_1 GC 10-bit LUTs and atomically flush via CTL_0.
// peakMilliNits == 0 disables/bypasses GC (restores SDR passthrough).
template <typename ReadFn, typename WriteFn>
static inline void applyDsppPqLutMilliNits(ReadFn readMdp, WriteFn writeMdp,
                                           uint32_t peakMilliNits, uint32_t gammaX100 = 220u)
{
    const uint32_t gcBases[2] = { kDspp0GcOff, kDspp1GcOff };
    if (peakMilliNits == 0u) {
        for (unsigned i = 0u; i < 2u; ++i)
            writeMdp(gcBases[i] + kGcOpModeOff, 0u);
    } else {
        for (unsigned i = 0u; i < 2u; ++i) {
            const uint32_t base = gcBases[i];
            writeMdp(base + kGcC0IndexOff, 0u);
            writeMdp(base + kGcC1IndexOff, 0u);
            writeMdp(base + kGcC2IndexOff, 0u);
            for (uint32_t pair = 0u; pair < kGcLutPairs; ++pair) {
                const uint32_t even = gammaToPqCode10MilliNits(pair * 2u,      peakMilliNits, gammaX100);
                const uint32_t odd  = gammaToPqCode10MilliNits(pair * 2u + 1u, peakMilliNits, gammaX100);
                const uint32_t packed = (even & 0x3FFu) | ((odd & 0x3FFu) << 16);
                writeMdp(base + kGcC0Off, packed);
                writeMdp(base + kGcC1Off, packed);
                writeMdp(base + kGcC2Off, packed);
            }
            writeMdp(base + kGcLutSwapOff, 1u);
            writeMdp(base + kGcOpModeOff, kGcOpEnable10Bit);
        }
    }

    // Atomic CTL_0 DSPP_0 + DSPP_1 GC flush (same sequence as X1EDpuPcc.h)
    writeMdp(kCtl0Off + kCtlDspp0FlushOff, readMdp(kCtl0Off + kCtlDspp0FlushOff) | kDsppGcFlushBit);
    writeMdp(kCtl0Off + kCtlDspp1FlushOff, readMdp(kCtl0Off + kCtlDspp1FlushOff) | kDsppGcFlushBit);
    writeMdp(kCtl0Off + kCtlFlushOff,      readMdp(kCtl0Off + kCtlFlushOff)      | kCtlFlushDsppBit);
}

template <typename ReadFn, typename WriteFn>
static inline void applyDsppPqLut(ReadFn readMdp, WriteFn writeMdp,
                                  uint32_t peakNits, uint32_t gammaX100 = 220u)
{
    if (peakNits > 10000u)
        peakNits = 10000u;
    applyDsppPqLutMilliNits(readMdp, writeMdp, peakNits * 1000u, gammaX100);
}

enum class PqUpdateAction : uint8_t {
    kSkipOff = 0,
    kExitPq,
    kFullEnterPq,
    kSteadyLutOnly,
};

// Serialized decision helper for x1eEdpSetPqHdrMilliNits() (called under gX1EEdpAuxLock):
//   - Prevents an in-flight apply() racing with clamshell sleep from re-enabling DSPP_GC
//     PQ LUT or restoring gX1EPqHdrMilliNits after DPCD 0x0344 was reset to 0x00.
//   - Guarantees full TCON 0x51 + HDR SDP re-entry on wake (forceReinit) or whenever
//     actual gX1EEdpHdrCtrl != 0x51.
static inline PqUpdateAction decidePqUpdate(uint32_t targetMilliNits,
                                            bool displayOff,
                                            uint32_t activeMilliNits,
                                            uint8_t activeHdrCtrl,
                                            bool forceReinit)
{
    if (targetMilliNits == 0u)
        return PqUpdateAction::kExitPq;
    if (displayOff)
        return PqUpdateAction::kSkipOff;
    if (!forceReinit && activeMilliNits != 0u && activeHdrCtrl == 0x51u)
        return PqUpdateAction::kSteadyLutOnly;
    return PqUpdateAction::kFullEnterPq;
}

} // namespace x1e_pq_lut

