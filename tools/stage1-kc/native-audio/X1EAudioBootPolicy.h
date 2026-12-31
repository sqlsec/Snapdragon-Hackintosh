// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAudioBootPolicy.h — Pure boot-mode and bring-up idempotency policy for X1EAudioEngine.h.
// Kept free of kernel headers so both X1EAudioEngine.h and host ASan/UBSan tests share one source of truth.
#pragma once
#include <stdint.h>

namespace x1e_audio {

// Default native boot mode: wait for full ADSP PAS + adsp_apps GLINK ready (zero MMIO until ready),
// bring up APPS SMMU / PRM / LPASS / AudioReach graphs, and publish X1EAudio IOService so CoreAudio
// HAL hot-adds the device via IOServiceAddMatchingNotification.
static constexpr uint32_t kDefaultBootMode = 3u;

static constexpr uint32_t resolveBootMode(bool hasBootArg, uint32_t bootArgValue)
{
    return hasBootArg ? bootArgValue : kDefaultBootMode;
}

static constexpr bool shouldStartWorker(uint32_t bootMode)
{
    return bootMode != 0u;
}

static constexpr bool shouldAutoBringUp(int32_t bootMode)
{
    return bootMode >= 2;
}

static constexpr bool shouldAutoServe(int32_t bootMode)
{
    return bootMode >= 3;
}

// If initial 60 s wait expired only because ADSP PAS/GLINK was not up yet (stage == -5),
// allow automatic bring-up once GLINK comes up later without spinning on hardware errors.
static constexpr bool shouldRetryWaitForGlink(int32_t bootMode, int32_t stage, bool servicePublished)
{
    return shouldAutoBringUp(bootMode) && stage == -5 && !servicePublished;
}

// Make external/legacy bring-up requests (e.g. sysctl -w debug.x1e_audio_ctrl=50 from
// com.x1e.audio-enable.plist) 100% idempotent once audio is already serving or streaming,
// while always allowing DOUT trial/restore commands (60/61).
static constexpr bool shouldIgnoreBringUpStep(uint32_t stepReq, int32_t stage,
                                              bool spkRunning, bool micRunning,
                                              bool servicePublished)
{
    if (stepReq == 0u || stepReq == 60u || stepReq == 61u)
        return false;
    return spkRunning || micRunning || stage == 70 || servicePublished;
}

} // namespace x1e_audio
