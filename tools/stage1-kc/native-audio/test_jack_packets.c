// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the headphone jack packets in X1EAudioReach.c: every one must be the packet that works for the speakers or
// built-in microphones with nothing but the graph and module IDs and the codec interface changed.
//   gcc -std=gnu11 -Wall -DX1E_WCD9385=1 -g -fsanitize=address,undefined test_jack_packets.c X1EAudioReach.c X1EGpr.c -o /tmp/t && /tmp/t
#include "X1EAudioReach.h"
#include "X1EGpr.h"

#include <stdio.h>
#include <string.h>

static int wrong;

static uint32_t jackId(uint32_t v)
{
    static const uint32_t map[][2] = {
        {0x4005, 0x4006}, {0x4002, 0x4003}, {0x6010, 0x6020}, {0x6011, 0x6021}, {0x6012, 0x6022}, {0x6052, 0x6062},
        {0x4018, 0x4010}, {0x4004, 0x4007}, {0x6180, 0x6090}, {0x6032, 0x6042}, {0x6033, 0x6043}, {0x6034, 0x6044},
    };
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i][0] == v)
            return map[i][1];
    return v;
}

// intf: words that may differ beyond the IDs, in this order, as {old, new}; ends with {0, 0}
static void compare(const char *name, const uint8_t *a, uint32_t la, const uint8_t *b, uint32_t lb, const uint32_t (*intf)[2])
{
    X1EGprPacket g;
    uint32_t changed = 0;
    int bad = !la || la != lb || la > X1E_GPR_MAX_PACKET || (la & 3) || x1e_gpr_decode(b, lb, &g) != X1EGprOk;
    for (uint32_t i = 0; !bad && i < la; i += 4) {
        uint32_t x, y;
        memcpy(&x, a + i, 4);
        memcpy(&y, b + i, 4);
        changed += x != y;
        if (jackId(x) == y)
            continue;
        if (intf && (*intf)[0] == x && (*intf)[1] == y && x)
            intf++;
        else
            bad = 1;
    }
    bad |= !changed || (intf && (*intf)[0]);
    wrong += bad;
    printf("  %-18s %3u bytes, %2u words differ%s\n", name, la, changed, bad ? "  WRONG" : "");
}

int main(void)
{
    uint8_t a[X1E_GPR_MAX_PACKET], b[X1E_GPR_MAX_PACKET];
    const X1EArFormat stereo = {48000, 16, 2}, mono = {48000, 16, 1};
    static const uint32_t rx[][2] = {{2, 1}, {0, 0}};         // WSA -> RXTX, still RX 0
    static const uint32_t tx[][2] = {{3, 1}, {1, 4}, {0, 0}}; // VA TX 0 -> RXTX TX 3
#define SAME(name, intf, builtin, jack)                                                                                \
    do {                                                                                                               \
        const uint32_t la = builtin, lb = jack;                                                                        \
        compare(name, a, la, b, lb, intf);                                                                             \
    } while (0)
#define ARGS(p) p, sizeof(p), 0x2001, 1
    SAME("open phones", 0, x1e_ar_open_speaker_device(ARGS(a)), x1e_ar_open_phones_device(ARGS(b)));
    SAME("config phones", rx, x1e_ar_config_speaker_device(ARGS(a), &stereo, 3), x1e_ar_config_phones_device(ARGS(b), &stereo, 3));
    SAME("open stream", 0, x1e_ar_open_playback_stream(ARGS(a)), x1e_ar_open_phones_stream(ARGS(b)));
    SAME("config stream", 0, x1e_ar_config_playback_stream(ARGS(a), &stereo), x1e_ar_config_phones_stream(ARGS(b), &stereo));
    SAME("config input", 0, x1e_ar_config_playback_shmem(ARGS(a), &stereo), x1e_ar_config_phones_shmem(ARGS(b), &stereo));
    SAME("write", 0, x1e_ar_write(ARGS(a), 0x111000000ull, 9, 1920), x1e_ar_write_phones(ARGS(b), 0x111000000ull, 9, 1920));
    SAME("open mic", 0, x1e_ar_open_mic_device(ARGS(a)), x1e_ar_open_hsmic_device(ARGS(b)));
    SAME("config mic", tx, x1e_ar_config_mic_device(ARGS(a), &mono, 1), x1e_ar_config_hsmic_device(ARGS(b), &mono, 1));
    SAME("open mic stream", 0, x1e_ar_open_capture_stream(ARGS(a)), x1e_ar_open_hsmic_stream(ARGS(b)));
    SAME("config mic stream", 0, x1e_ar_config_capture_stream(ARGS(a), &mono), x1e_ar_config_hsmic_stream(ARGS(b), &mono));
    SAME("read", 0, x1e_ar_read(ARGS(a), 0x111018000ull, 9, 960), x1e_ar_read_hsmic(ARGS(b), 0x111018000ull, 9, 960));
    printf("wrong: %d\n", wrong);
    return wrong != 0;
}
