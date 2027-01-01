/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioAbi.h — Shared memory ABI between kernel IOService X1EAudio and
 * user-space CoreAudio AudioServerPlugIn X1EAudio.driver.
 * Adapted from UniXNU-sheng (package/ShengAudioAbi.h, BSD-2-Clause-Patent).
 */
#ifndef X1E_AUDIO_ABI_H
#define X1E_AUDIO_ABI_H
#include <stdint.h>

#define X1E_AUDIO_CLASS         "X1EAudio"
#define X1E_AUDIO_MAGIC         0x58314155u  /* 'X1AU' */
#define X1E_AUDIO_VERSION       1u
#define X1E_AUDIO_RATE          48000u
#define X1E_AUDIO_OUT_CHANNELS  2u
#define X1E_AUDIO_IN_CHANNELS   2u
#define X1E_AUDIO_PERIOD_FRAMES 480u         /* 10 ms */
#define X1E_AUDIO_RING_FRAMES   65536u       /* 1.365 s */

enum { X1EAudioMemoryControl = 0, X1EAudioMemoryOutput = 1, X1EAudioMemoryInput = 2 };
enum { X1EAudioStartOutput = 0, X1EAudioStopOutput = 1, X1EAudioStartInput = 2, X1EAudioStopInput = 3 };
enum {
    X1EAudioOutputRunning = 1u << 0,
    X1EAudioInputRunning  = 1u << 1,
    X1EAudioOutputReady   = 1u << 2,
    X1EAudioInputReady    = 1u << 3
};

typedef struct {
    uint32_t magic, version;
    uint32_t rate, out_channels, in_channels, period_frames, ring_frames, lead_frames;
    volatile uint32_t state;
    uint32_t reserved0;
    uint64_t ticks_per_frame_q32;
    volatile uint64_t out_anchor_host, in_anchor_host;
    volatile uint64_t out_frames, in_frames;
    volatile uint32_t out_late, in_late;
    volatile uint32_t out_seq, in_seq;
    volatile uint64_t out_written;
    volatile uint64_t in_written;
    volatile uint64_t out_written_host;
    volatile uint32_t out_holes;
} X1EAudioControl;

#define X1E_AUDIO_DIAG_OFFSET   2048u
#define X1E_AUDIO_DIAG_SLOTS    32u
typedef struct {
    volatile uint32_t count, loads;
    volatile uint32_t selector[X1E_AUDIO_DIAG_SLOTS], where[X1E_AUDIO_DIAG_SLOTS];
    volatile uint32_t volume_milli, volume_sets;
    volatile uint32_t mix_peak;
    volatile uint32_t in_misses;
    volatile int32_t  ahead_min, ahead_max, behind_min, behind_max;
    volatile uint32_t io_frames, writes;
    volatile uint32_t overlaps, overlap_max;
    volatile uint32_t frames_total, gaps, gap_frames;
    volatile uint32_t interval[6];
    volatile uint64_t last_end, last_host;
    volatile int32_t  skew_min, skew_max;
    volatile int32_t  io_pri, io_base, io_policy, io_tc, io_pri_min;
    volatile uint32_t io_period, io_computation, io_constraint;
    volatile uint32_t host_clock;
    volatile int32_t  host_clock_result;
} X1EAudioDiag;

/* Headphone jack (opt-in kernel build X1E_WCD9385=1): only there if magic is set. plug_seq grows with every change of plug. */
enum { X1EAudioMemoryJackOutput = 3, X1EAudioMemoryJackInput = 4 }; /* stereo and mono, RING_FRAMES each */
enum { X1EAudioStartJackOutput = 4, X1EAudioStopJackOutput = 5, X1EAudioStartJackInput = 6, X1EAudioStopJackInput = 7 };
enum { X1EAudioPlugNothing = 0, X1EAudioPlugHeadphones = 1, X1EAudioPlugHeadset = 2 };
#define X1E_AUDIO_JACK_OFFSET   3072u
#define X1E_AUDIO_JACK_MAGIC    0x584A434Bu
#define X1E_AUDIO_JACK_VERSION  1u
typedef struct {
    volatile uint32_t magic;
    uint32_t version;
    volatile uint32_t plug, plug_seq;
    volatile uint32_t state;            /* bit 0 sound on, bit 1 microphone on */
    volatile uint32_t loads, volume_milli, shown_seq; /* written by the plug-in */
    volatile uint64_t out_written, in_written;
    volatile uint32_t out_offset, in_offset; /* distance from "now" in frames, 0 = as the speakers */
} X1EAudioJack;

#endif
