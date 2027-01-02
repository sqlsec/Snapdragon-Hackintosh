// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for the external screen's packets in X1EAudioReach.c: the stream half must be the speakers' packets with other IDs, the
// device half must name the DisplayPort sink, its format and its connector.
//   gcc -std=gnu11 -Wall -DX1E_DP_AUDIO=1 -g -fsanitize=address,undefined test_screen_packets.c X1EAudioReach.c X1EGpr.c -o /tmp/t && /tmp/t
#include "X1EAudioReach.h"
#include "X1EGpr.h"

#include <stdio.h>
#include <string.h>

static int wrong;
static uint32_t word(const uint8_t *p, uint32_t i) { uint32_t v; memcpy(&v, p + 4u * i, 4); return v; }
static uint32_t screenId(uint32_t v)
{
    static const uint32_t map[][2] = { {0x4002, 0x4008}, {0x6010, 0x6070}, {0x6011, 0x6071}, {0x6012, 0x6072}, {0x6052, 0x6073} };
    for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i][0] == v) return map[i][1];
    return v;
}
static void same(const char *name, const uint8_t *a, uint32_t la, const uint8_t *b, uint32_t lb)
{
    X1EGprPacket g;
    uint32_t changed = 0;
    int bad = !la || la != lb || la > X1E_GPR_MAX_PACKET || (la & 3) || x1e_gpr_decode(b, lb, &g) != X1EGprOk;
    for (uint32_t i = 0; !bad && i < la / 4; i++) {
        changed += word(a, i) != word(b, i);
        if (screenId(word(a, i)) != word(b, i)) bad = 1;
    }
    bad |= !changed;
    wrong += bad;
    printf("  %-14s %3u bytes, %2u words differ%s\n", name, la, changed, bad ? "  WRONG" : "");
}
static int has(const uint8_t *p, uint32_t len, const uint32_t *want, uint32_t n) // these words, one after the other, exactly once
{
    int found = 0;
    for (uint32_t i = 0; i + n <= len / 4; i++) {
        uint32_t k = 0;
        while (k < n && word(p, i + k) == want[k]) k++;
        found += k == n;
    }
    return found == 1;
}
static void check(const char *name, int ok) { wrong += !ok; printf("  %-14s %s\n", name, ok ? "ok" : "WRONG"); }

int main(void)
{
    uint8_t a[X1E_GPR_MAX_PACKET], b[X1E_GPR_MAX_PACKET];
    const X1EArFormat f = {48000, 16, 2};
    X1EGprPacket g;
#define ARGS(p) p, sizeof(p), 0x2001, 1
#define SAME(name, speaker, screen) do { const uint32_t la = speaker, lb = screen; same(name, a, la, b, lb); } while (0)
    SAME("open stream", x1e_ar_open_playback_stream(ARGS(a)), x1e_ar_open_screen_stream(ARGS(b)));
    SAME("config stream", x1e_ar_config_playback_stream(ARGS(a), &f), x1e_ar_config_screen_stream(ARGS(b), &f));
    SAME("config input", x1e_ar_config_playback_shmem(ARGS(a), &f), x1e_ar_config_screen_shmem(ARGS(b), &f));
    SAME("write", x1e_ar_write(ARGS(a), 0x111000000ull, 9, 1920), x1e_ar_write_screen(ARGS(b), 0x111000000ull, 9, 1920));
    uint32_t len = x1e_ar_open_screen_device(ARGS(b));
    const uint32_t sink[] = {0x07001069u, 0x6073u};
    check("open device", len && x1e_gpr_decode(b, len, &g) == X1EGprOk && has(b, len, sink, 2));
    for (uint32_t port = 0; port < 3; port++) {
        len = x1e_ar_config_screen_device(ARGS(b), &f, port);
        const uint32_t format[] = {48000u, 2u << 16 | 16u, 1u}, connector[] = {0x6073u, 0x08001154u, 16u, 0u, 0u, 0u, port};
        check("config device", len && x1e_gpr_decode(b, len, &g) == X1EGprOk && has(b, len, format, 3) && has(b, len, connector, 7));
    }
    check("too small", !x1e_ar_config_screen_device(b, 64, 0x2001, 1, &f, 0) && !x1e_ar_open_screen_stream(b, 64, 0x2001, 1));
    printf("wrong: %d\n", wrong);
    return wrong != 0;
}
