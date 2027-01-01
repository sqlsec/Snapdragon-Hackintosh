// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "X1EBootChimeWav.h"

static void putLe16(std::vector<uint8_t> &v, uint16_t x) { v.push_back(x & 0xFFu); v.push_back((x >> 8) & 0xFFu); }
static void putLe32(std::vector<uint8_t> &v, uint32_t x) {
    v.push_back(x & 0xFFu); v.push_back((x >> 8) & 0xFFu);
    v.push_back((x >> 16) & 0xFFu); v.push_back((x >> 24) & 0xFFu);
}
static void putTag(std::vector<uint8_t> &v, const char t[4]) { for (int i = 0; i < 4; ++i) v.push_back(uint8_t(t[i])); }

static std::vector<uint8_t> makeWav(uint16_t ch, uint32_t rate, uint16_t bps, uint32_t frames, bool extraChunk = false)
{
    std::vector<uint8_t> v;
    putTag(v, "RIFF"); putLe32(v, 0u); putTag(v, "WAVE");
    if (extraChunk) {
        // Odd-length LIST/JUNK chunk to verify padding alignment
        putTag(v, "JUNK"); putLe32(v, 5u);
        for (int i = 0; i < 6; ++i) v.push_back(0u);
    }
    putTag(v, "fmt "); putLe32(v, 16u);
    putLe16(v, 1u); putLe16(v, ch); putLe32(v, rate);
    const uint16_t ba = static_cast<uint16_t>(ch * (bps / 8u));
    putLe32(v, rate * ba); putLe16(v, ba); putLe16(v, bps);
    putTag(v, "data"); putLe32(v, frames * ba);
    for (uint32_t f = 0; f < frames; ++f) {
        int16_t l = 10000, r = -10000;
        putLe16(v, static_cast<uint16_t>(l));
        if (ch == 2u) putLe16(v, static_cast<uint16_t>(r));
    }
    const uint32_t riffSz = static_cast<uint32_t>(v.size() - 8u);
    memcpy(v.data() + 4u, &riffSz, 4u);
    return v;
}

int main()
{
    using namespace x1e_boot_chime;
    ChimeWavInfo info{};

    // Case 1: valid stereo 48kHz 16-bit WAV with odd-length JUNK chunk
    auto w2 = makeWav(2u, 48000u, 16u, 1200u, true);
    assert(parseChimeWav(w2.data(), static_cast<uint32_t>(w2.size()), info));
    assert(info.channels == 2u && info.sampleRate == 48000u && info.totalFrames == 1200u);
    int16_t dst[480 * 4]{};
    uint32_t cur = 0u;
    assert(renderChimePeriod(w2.data() + info.dataOffset, info.totalFrames, info.channels, cur, dst, 480u, 0xFu));
    assert(cur == 480u);
    // Frame 0 faded to 0 (anti-pop); frame 300 past fade-in -> positive L on ch0/ch1, negative R on ch2/ch3
    assert(dst[0] == 0 && dst[1] == 0 && dst[2] == 0 && dst[3] == 0);
    assert(dst[300 * 4 + 0] > 5000 && dst[300 * 4 + 1] == dst[300 * 4 + 0]);
    assert(dst[300 * 4 + 2] < -5000 && dst[300 * 4 + 3] == dst[300 * 4 + 2]);
    // Drain remaining 2 periods + silence
    assert(renderChimePeriod(w2.data() + info.dataOffset, info.totalFrames, info.channels, cur, dst, 480u, 0xFu));
    assert(renderChimePeriod(w2.data() + info.dataOffset, info.totalFrames, info.channels, cur, dst, 480u, 0xFu));
    assert(cur == 1200u);
    // Tail frame (index 239 of 3rd period = frame 1199) faded to 0; trailing pad frames 240..479 are 0
    assert(dst[239 * 4 + 0] == 0 && dst[240 * 4 + 0] == 0);
    assert(!renderChimePeriod(w2.data() + info.dataOffset, info.totalFrames, info.channels, cur, dst, 480u, 0xFu));

    // Case 2: valid mono 48kHz 16-bit WAV -> mirrored to L & R, gated by chMask
    auto w1 = makeWav(1u, 48000u, 16u, 600u, false);
    assert(parseChimeWav(w1.data(), static_cast<uint32_t>(w1.size()), info));
    assert(info.channels == 1u && info.totalFrames == 600u);
    cur = 0u;
    assert(renderChimePeriod(w1.data() + info.dataOffset, info.totalFrames, info.channels, cur, dst, 480u, 0x5u));
    assert(dst[300 * 4 + 0] > 0 && dst[300 * 4 + 1] == 0 && dst[300 * 4 + 2] == dst[300 * 4 + 0] && dst[300 * 4 + 3] == 0);

    // Case 3: invalid sample rate / channels / truncated / huge chunkLen rejected safely
    auto badRate = makeWav(2u, 44100u, 16u, 480u);
    assert(!parseChimeWav(badRate.data(), static_cast<uint32_t>(badRate.size()), info));
    auto badCh = makeWav(4u, 48000u, 16u, 480u);
    assert(!parseChimeWav(badCh.data(), static_cast<uint32_t>(badCh.size()), info));
    assert(!parseChimeWav(w2.data(), 20u, info));
    // Corrupt chunkLen to 0xFFFFFFFF -> no integer overflow / OOB read
    auto badLen = w2;
    badLen[16] = 0xFFu; badLen[17] = 0xFFu; badLen[18] = 0xFFu; badLen[19] = 0xFFu;
    assert(!parseChimeWav(badLen.data(), static_cast<uint32_t>(badLen.size()), info));

    // 4. Built-in fixed-point startup chord fallback: full playback, no clipping, smooth fade-in/out, clean stereo & tail
    {
        uint32_t cur = 0u;
        int16_t period[480 * 4];
        int32_t maxAbsL = 0, maxAbsR = 0;
        int32_t maxDiffL = 0, prevL = 0;
        uint32_t activePeriods = 0u;
        bool stereoDiff = false;
        while (renderBuiltinChimePeriod(cur, period, 480u, 0xFu)) {
            ++activePeriods;
            for (uint32_t i = 0u; i < 480u; ++i) {
                const int32_t l = period[i * 4u + 0u];
                const int32_t r = period[i * 4u + 2u];
                assert(period[i * 4u + 1u] == l && period[i * 4u + 3u] == r);
                if (activePeriods == 1u && i == 0u) assert(l == 0 && r == 0);
                if (l != r) stereoDiff = true;
                const int32_t al = l < 0 ? -l : l;
                const int32_t ar = r < 0 ? -r : r;
                if (al > maxAbsL) maxAbsL = al;
                if (ar > maxAbsR) maxAbsR = ar;
                const int32_t d = l - prevL;
                const int32_t ad = d < 0 ? -d : d;
                if (ad > maxDiffL) maxDiffL = ad;
                prevL = l;
            }
        }
        // Final period returned false at cursor == kBuiltinChimeFrames; check final samples decay to near-zero
        assert(cur == kBuiltinChimeFrames);
        assert(activePeriods == (kBuiltinChimeFrames / 480u) - 1u);
        assert(maxAbsL >= 6000 && maxAbsL <= 24000);
        assert(maxAbsR >= 6000 && maxAbsR <= 24000);
        assert(maxDiffL < 2500); // smooth waveform, no phase discontinuities across period boundaries
        assert(stereoDiff);      // genuine stereo chorus spread
        const int32_t endL = period[479u * 4u + 0u];
        assert(endL >= -10 && endL <= 10);

        // Next call after completion outputs pure silence and returns false
        assert(!renderBuiltinChimePeriod(cur, period, 480u, 0xFu));
        for (int16_t s : period) assert(s == 0);

        // Speaker mask respected on built-in renderer ([L_woof, L_tweet, R_woof, R_tweet])
        cur = 4800u;
        assert(renderBuiltinChimePeriod(cur, period, 480u, 0x3u)); // left woofer + left tweeter only
        for (uint32_t i = 0u; i < 480u; ++i) {
            assert(period[i * 4u + 0u] == period[i * 4u + 1u]);
            assert(period[i * 4u + 2u] == 0 && period[i * 4u + 3u] == 0);
        }
    }

    puts("test_boot_chime: ALL_PASSED");
    return 0;
}
