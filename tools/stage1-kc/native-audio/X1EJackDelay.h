// SPDX-License-Identifier: BSD-2-Clause-Patent
// Headphone jack: how far macOS stays away from "now" and how the sound is cut into blocks (all in frames at 48 kHz).
// A block is read when it is queued, "depth" blocks ahead at most: out > depth * period + lateness. A recorded block arrives when
// it is full: in > period + lateness.
#pragma once
#include <stdint.h>
namespace x1e_jack {
struct Delay { uint32_t depth, period, out, in; };
// debug.x1e_audio_ctrl 78 cautious, 79 normal, 80 to 83 shorter and shorter (83 is the default)
static constexpr Delay kDelay[] = { { 4u, 480u, 6720u, 6720u }, { 2u, 480u, 1920u, 1440u }, { 2u, 240u, 840u, 420u },
                                    { 3u, 120u, 540u, 264u }, { 2u, 120u, 384u, 216u }, { 3u, 48u, 240u, 120u } };
static constexpr uint32_t kDelays = sizeof(kDelay) / sizeof(kDelay[0]);
static constexpr uint32_t pollUs(const Delay &d) { return d.period >= 480u ? 3000u : d.period * 4u; } // a fifth of a block

// Follows the smallest delay seen in 64 blocks: reactions may be late, never early. A step in it means that the other side paused.
struct Anchor {
    int64_t low = 0, ref = 0;
    uint32_t n = 0;
    bool settled = false;
    // true: 64 blocks are over and the delay moved by "by" against the reference (first time: against "want")
    bool step(int64_t delay, int64_t limit, int64_t &by) {
        if (!n || delay < low) low = delay;
        if (++n < 64u) return false;
        n = 0;
        by = low - ref;
        return by > limit || by < -limit;
    }
};
}
