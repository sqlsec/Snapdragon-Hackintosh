// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, host-testable RIFF/WAVE parser & 4-speaker renderer for optional boot chime
// (/private/var/firmware/x1e/chime.wav, 48 kHz 16-bit PCM mono or stereo).
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace x1e_boot_chime {

static constexpr uint32_t kChimeSampleRate   = 48000u;
static constexpr uint32_t kChimeMaxFileBytes = 2u * 1024u * 1024u; // 2 MiB hard cap (~10s stereo, prevents OOM)
static constexpr uint32_t kChimeMaxFrames    = kChimeSampleRate * 6u; // 6 s hard playback cap
static constexpr uint32_t kChimeFadeInFrames = 240u;  // 5 ms fade-in (anti-pop)
static constexpr uint32_t kChimeFadeOutFrames = 480u; // 10 ms fade-out (anti-pop)
static constexpr uint32_t kChimeDefaultGainQ8 = 180u; // ~70% (-3 dB) pleasant startup level

struct ChimeWavInfo {
    uint32_t dataOffset = 0u;
    uint32_t dataBytes  = 0u;
    uint32_t totalFrames = 0u;
    uint16_t channels   = 0u;
    uint32_t sampleRate = 0u;
    uint16_t bitsPerSample = 0u;
};

static inline uint16_t rdLe16(const uint8_t *p)
{
    return static_cast<uint16_t>(uint32_t(p[0]) | (uint32_t(p[1]) << 8));
}

static inline uint32_t rdLe32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

static inline bool tagEq(const uint8_t *p, const char tag[4])
{
    return p[0] == uint8_t(tag[0]) && p[1] == uint8_t(tag[1]) &&
           p[2] == uint8_t(tag[2]) && p[3] == uint8_t(tag[3]);
}

static inline bool parseChimeWav(const uint8_t *buf, uint32_t size, ChimeWavInfo &out)
{
    out = ChimeWavInfo{};
    if (!buf || size < 44u || size > kChimeMaxFileBytes)
        return false;
    if (!tagEq(buf, "RIFF") || !tagEq(buf + 8u, "WAVE"))
        return false;

    bool haveFmt = false, haveData = false;
    uint16_t audioFmt = 0u, channels = 0u, blockAlign = 0u, bps = 0u;
    uint32_t rate = 0u, dataOff = 0u, dataLen = 0u;

    uint32_t off = 12u;
    while (off + 8u <= size) {
        const uint8_t *hdr = buf + off;
        const uint32_t chunkLen = rdLe32(hdr + 4u);
        const uint32_t payloadOff = off + 8u;
        if (chunkLen > size - payloadOff)
            return false;

        if (tagEq(hdr, "fmt ")) {
            if (chunkLen < 16u) return false;
            audioFmt   = rdLe16(buf + payloadOff + 0u);
            channels   = rdLe16(buf + payloadOff + 2u);
            rate       = rdLe32(buf + payloadOff + 4u);
            blockAlign = rdLe16(buf + payloadOff + 12u);
            bps        = rdLe16(buf + payloadOff + 14u);
            haveFmt = true;
        } else if (tagEq(hdr, "data")) {
            dataOff = payloadOff;
            dataLen = chunkLen;
            haveData = true;
            if (haveFmt) break;
        }

        const uint32_t padded = chunkLen + (chunkLen & 1u);
        if (padded < chunkLen || padded > size - payloadOff)
            break;
        off = payloadOff + padded;
    }

    if (!haveFmt || !haveData) return false;
    if (audioFmt != 1u) return false; // PCM only
    if (channels != 1u && channels != 2u) return false;
    if (rate != kChimeSampleRate) return false;
    if (bps != 16u || blockAlign != channels * 2u) return false;

    const uint32_t frames = dataLen / blockAlign;
    if (frames == 0u) return false;

    out.dataOffset    = dataOff;
    out.dataBytes     = dataLen;
    out.totalFrames   = frames > kChimeMaxFrames ? kChimeMaxFrames : frames;
    out.channels      = channels;
    out.sampleRate    = rate;
    out.bitsPerSample = bps;
    return true;
}

static inline int16_t scaleSample(int32_t s, uint32_t frameIdx, uint32_t totalFrames, uint32_t gainQ8)
{
    int64_t v = (int64_t(s) * int64_t(gainQ8)) >> 8;
    if (frameIdx < kChimeFadeInFrames && totalFrames >= kChimeFadeInFrames) {
        v = (v * int64_t(frameIdx)) / int64_t(kChimeFadeInFrames);
    }
    if (totalFrames > kChimeFadeOutFrames) {
        const uint32_t tailStart = totalFrames - kChimeFadeOutFrames;
        if (frameIdx >= tailStart) {
            const uint32_t rem = (frameIdx < totalFrames) ? (totalFrames - 1u - frameIdx) : 0u;
            v = (v * int64_t(rem)) / int64_t(kChimeFadeOutFrames);
        }
    }
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return static_cast<int16_t>(v);
}

// Render one DMA playback period (4-ch [L, L, R, R]) from PCM data; advances cursorFrame.
// Returns true if any non-tail chime frames were rendered in this period.
static inline bool renderChimePeriod(const uint8_t *pcmBytes, uint32_t totalFrames, uint16_t channels,
                                     uint32_t &cursorFrame, int16_t *dst4Ch, uint32_t periodFrames,
                                     uint32_t chMask, uint32_t gainQ8 = kChimeDefaultGainQ8)
{
    if (!dst4Ch || periodFrames == 0u) return false;
    bool active = false;
    const uint32_t stride = uint32_t(channels) * 2u;
    for (uint32_t i = 0u; i < periodFrames; ++i) {
        int16_t l = 0, r = 0;
        if (pcmBytes && cursorFrame < totalFrames) {
            const uint8_t *fp = pcmBytes + uint64_t(cursorFrame) * stride;
            const int16_t rawL = static_cast<int16_t>(rdLe16(fp));
            const int16_t rawR = (channels == 2u) ? static_cast<int16_t>(rdLe16(fp + 2u)) : rawL;
            l = scaleSample(rawL, cursorFrame, totalFrames, gainQ8);
            r = scaleSample(rawR, cursorFrame, totalFrames, gainQ8);
            ++cursorFrame;
            active = true;
        }
        dst4Ch[4u * i + 0u] = (chMask & 1u) ? l : 0; // WSA0 Ch1: Left Woofer
        dst4Ch[4u * i + 1u] = (chMask & 2u) ? l : 0; // WSA0 Ch2: Left Tweeter
        dst4Ch[4u * i + 2u] = (chMask & 4u) ? r : 0; // WSA2 Ch1: Right Woofer
        dst4Ch[4u * i + 3u] = (chMask & 8u) ? r : 0; // WSA2 Ch2: Right Tweeter
    }
    return active;
}

// --- Built-in pure fixed-point Mac-style F#-major startup chord fallback ---
static constexpr uint32_t kBuiltinChimeFrames = kChimeSampleRate * 24u / 10u; // 2.4 s (115200 frames)
static constexpr uint32_t kBuiltinAttackFrames = 960u; // 20 ms warm chord swell

static constexpr int16_t kQuarterSineQ15[257] = {
        0,   201,   402,   603,   804,  1005,  1206,  1407,  1608,  1809,  2009,  2210,  2410,  2611,  2811,  3012,
     3212,  3412,  3612,  3811,  4011,  4210,  4410,  4609,  4808,  5007,  5205,  5404,  5602,  5800,  5998,  6195,
     6393,  6590,  6786,  6983,  7179,  7375,  7571,  7767,  7962,  8157,  8351,  8545,  8739,  8933,  9126,  9319,
     9512,  9704,  9896, 10087, 10278, 10469, 10659, 10849, 11039, 11228, 11417, 11605, 11793, 11980, 12167, 12353,
    12539, 12725, 12910, 13094, 13279, 13462, 13645, 13828, 14010, 14191, 14372, 14553, 14732, 14912, 15090, 15269,
    15446, 15623, 15800, 15976, 16151, 16325, 16499, 16673, 16846, 17018, 17189, 17360, 17530, 17700, 17869, 18037,
    18204, 18371, 18537, 18703, 18868, 19032, 19195, 19357, 19519, 19680, 19841, 20000, 20159, 20317, 20475, 20631,
    20787, 20942, 21096, 21250, 21403, 21554, 21705, 21856, 22005, 22154, 22301, 22448, 22594, 22739, 22884, 23027,
    23170, 23311, 23452, 23592, 23731, 23870, 24007, 24143, 24279, 24413, 24547, 24680, 24811, 24942, 25072, 25201,
    25329, 25456, 25582, 25708, 25832, 25955, 26077, 26198, 26319, 26438, 26556, 26674, 26790, 26905, 27019, 27133,
    27245, 27356, 27466, 27575, 27683, 27790, 27896, 28001, 28105, 28208, 28310, 28411, 28510, 28609, 28706, 28803,
    28898, 28992, 29085, 29177, 29268, 29358, 29447, 29534, 29621, 29706, 29791, 29874, 29956, 30037, 30117, 30195,
    30273, 30349, 30424, 30498, 30571, 30643, 30714, 30783, 30852, 30919, 30985, 31050, 31113, 31176, 31237, 31297,
    31356, 31414, 31470, 31526, 31580, 31633, 31685, 31736, 31785, 31833, 31880, 31926, 31971, 32014, 32057, 32098,
    32137, 32176, 32213, 32250, 32285, 32318, 32351, 32382, 32412, 32441, 32469, 32495, 32521, 32545, 32567, 32589,
    32609, 32628, 32646, 32663, 32678, 32692, 32705, 32717, 32728, 32737, 32745, 32752, 32757, 32761, 32765, 32766,
    32767,
};

static constexpr uint16_t kBodyDecayQ16[65] = {
    65535, 62707, 60000, 57411, 54933, 52562, 50294, 48123, 46046, 44059, 42157, 40338, 38597, 36931, 35337, 33812,
    32353, 30957, 29621, 28342, 27119, 25948, 24829, 23757, 22732, 21751, 20812, 19914, 19054, 18232, 17445, 16692,
    15972, 15282, 14623, 13992, 13388, 12810, 12257, 11728, 11222, 10738, 10274,  9831,  9407,  9001,  8612,  8240,
     7885,  7545,  7219,  6907,  6609,  6324,  6051,  5211,  4432,  3711,  3043,  2427,  1858,  1333,   850,   407,
        0,
};

static constexpr uint16_t kShimmerDecayQ16[65] = {
    65535, 59937, 54818, 50135, 45853, 41936, 38354, 35078, 32082, 29342, 26836, 24543, 22447, 20530, 18776, 17172,
    15706, 14364, 13137, 12015, 10989, 10050,  9192,  8407,  7689,  7032,  6431,  5882,  5379,  4920,  4500,  4115,
     3764,  3442,  3148,  2879,  2633,  2409,  2203,  2015,  1843,  1685,  1541,  1410,  1289,  1179,  1078,   986,
      902,   825,   754,   690,   631,   577,   528,   435,   353,   283,   222,   169,   124,    85,    52,    24,
        0,
};

struct BuiltinVoice {
    uint32_t phaseInc;
    int16_t  ampL;
    int16_t  ampR;
    uint8_t  shimmer;
};

static constexpr BuiltinVoice kBuiltinVoices[10] = {
    {8276670u, 190, 190, 0u},
    {12400913u, 170, 170, 0u},
    {16555642u, 220, 210, 0u},
    {16550861u, 210, 220, 0u},
    {20858234u, 165, 185, 0u},
    {24799050u, 180, 160, 0u},
    {33112240u, 150, 165, 0u},
    {41705626u, 95, 110, 1u},
    {49610904u, 85, 75, 1u},
    {66213095u, 65, 75, 1u},
};

static inline int32_t lutSinQ15(uint32_t phase)
{
    const uint32_t q    = (phase >> 30) & 3u;
    const uint32_t pos  = (phase >> 22) & 0xFFu;
    const uint32_t frac = (phase >> 14) & 0xFFu;
    uint32_t idx0 = 0u, idx1 = 0u;
    if ((q & 1u) == 0u) {
        idx0 = pos;
        idx1 = pos + 1u;
    } else {
        idx0 = 256u - pos;
        idx1 = 255u - pos;
    }
    const int32_t s0 = kQuarterSineQ15[idx0];
    const int32_t s1 = kQuarterSineQ15[idx1];
    const int32_t val = s0 + (((s1 - s0) * int32_t(frac)) >> 8);
    return (q >= 2u) ? -val : val;
}

static inline uint32_t lutDecayQ16(const uint16_t table[65], uint32_t frameIdx)
{
    if (frameIdx >= kBuiltinChimeFrames) return 0u;
    const uint64_t scaled = (uint64_t(frameIdx) << 14) / kBuiltinChimeFrames; // 0 .. 16384 (64 * 256)
    const uint32_t idx = static_cast<uint32_t>(scaled >> 8);
    if (idx >= 64u) return table[64];
    const uint32_t frac = static_cast<uint32_t>(scaled & 0xFFu);
    const int32_t a = table[idx];
    const int32_t b = table[idx + 1u];
    const int32_t v = a + (((b - a) * int32_t(frac)) >> 8);
    return v > 0 ? static_cast<uint32_t>(v) : 0u;
}

// Render one period of the built-in stereo startup chord into 4-channel interleaved 16-bit PCM.
// Pure integer/fixed-point (no FP/NEON in kernel space). Returns true while audio frames remain.
static inline bool renderBuiltinChimePeriod(uint32_t &cursorFrame, int16_t *dst4ch, uint32_t frames,
                                            uint32_t speakerMask, uint32_t gainQ8 = kChimeDefaultGainQ8)
{
    if (!dst4ch || frames == 0u) return false;
    if (cursorFrame >= kBuiltinChimeFrames) {
        for (uint32_t i = 0u; i < frames * 4u; ++i) dst4ch[i] = 0;
        return false;
    }
    const bool lWoofOn  = (speakerMask & 1u) != 0u;
    const bool lTweetOn = (speakerMask & 2u) != 0u;
    const bool rWoofOn  = (speakerMask & 4u) != 0u;
    const bool rTweetOn = (speakerMask & 8u) != 0u;

    for (uint32_t i = 0u; i < frames; ++i) {
        int16_t outL = 0, outR = 0;
        const uint32_t f = cursorFrame;
        if (f < kBuiltinChimeFrames) {
            uint32_t atkQ16 = 65535u;
            if (f < kBuiltinAttackFrames) {
                // Smooth quadratic-like ease-in: u * (2 - u) approximated cleanly in Q16
                const uint32_t u = (f * 65535u) / kBuiltinAttackFrames;
                atkQ16 = static_cast<uint32_t>((uint64_t(u) * (131070u - u)) >> 16);
            }
            const uint32_t envBody = static_cast<uint32_t>((uint64_t(lutDecayQ16(kBodyDecayQ16, f)) * atkQ16) >> 16);
            const uint32_t envShim = static_cast<uint32_t>((uint64_t(lutDecayQ16(kShimmerDecayQ16, f)) * atkQ16) >> 16);

            int64_t accL = 0, accR = 0;
            for (uint32_t v = 0u; v < 10u; ++v) {
                const BuiltinVoice &vo = kBuiltinVoices[v];
                const uint32_t phase = static_cast<uint32_t>(uint64_t(f) * uint64_t(vo.phaseInc));
                const int32_t s = lutSinQ15(phase); // -32767..32767
                const int64_t env = vo.shimmer ? int64_t(envShim) : int64_t(envBody);
                const int64_t sv = (int64_t(s) * env) >> 16; // -32767..32767
                accL += sv * int64_t(vo.ampL);
                accR += sv * int64_t(vo.ampR);
            }
            // Voices amp sum ~1530 (Q10) -> >> 11 yields peak ~0.75 FS before scaleSample gainQ8
            const int32_t rawL = static_cast<int32_t>(accL >> 11);
            const int32_t rawR = static_cast<int32_t>(accR >> 11);
            outL = scaleSample(rawL, f, kBuiltinChimeFrames, gainQ8);
            outR = scaleSample(rawR, f, kBuiltinChimeFrames, gainQ8);
            ++cursorFrame;
        }
        dst4ch[i * 4u + 0u] = lWoofOn  ? outL : 0;
        dst4ch[i * 4u + 1u] = lTweetOn ? outL : 0;
        dst4ch[i * 4u + 2u] = rWoofOn  ? outR : 0;
        dst4ch[i * 4u + 3u] = rTweetOn ? outR : 0;
    }
    return cursorFrame < kBuiltinChimeFrames;
}

} // namespace x1e_boot_chime
