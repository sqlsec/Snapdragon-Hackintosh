// SPDX-License-Identifier: BSD-2-Clause-Patent
//   g++ -std=c++17 -Wall -g -fsanitize=address,undefined test_dp_sound.cpp -o /tmp/t && /tmp/t
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "X1ETypecDp.h"
#include "X1EDpSound.h"
using namespace x1e_typec_dp;
static uint32_t r[0x800];
static uint32_t rd(void *, uint32_t o) { return r[o / 4]; }
static void wr(void *, uint32_t o, uint32_t v) { r[o / 4] = v; }
static void us(void *, uint32_t) {}
int main()
{
    /* All 256 parity bytes agree with the Linux driver (compared once); this is the FNV-1a hash of that table. */
    uint32_t hash = 2166136261u;
    for (uint32_t v = 0; v < 256; v++) hash = (hash ^ dpParity(uint8_t(v))) * 16777619u;
    assert(hash == 0xb9a20705u);
    const MmioOps io{ nullptr, rd, wr, us };
    r[0x444 / 4] = 0xabc; r[0x62c / 4] = 7; r[0x694 / 4] = 0x00330000; r[0x628 / 4] = 1;
    dpSoundOn(io, 5400, 4, 2);
    assert(r[0x600 / 4] == 1 && r[0x610 / 4] == 0x80004120u && r[0x628 / 4] == 0x100067u && r[0x62c / 4] == 4 && r[0x444 / 4] == 0xaa5);
    assert((r[0x640 / 4] & 0xff00ff) == 0x020000 && (r[0x644 / 4] & 0xff00ff) == 0x010000 && (r[0x6ac / 4] & 0xff00ff) == 0x44001b && (r[0x694 / 4] & 0xff00ff) == 0x33000f);
    dpSoundOff(io); assert(r[0x600 / 4] == 0);
    uint8_t e[256] = {}; assert(!edidHasSound(e, 256)); e[128] = 2; e[131] = 0x40; assert(edidHasSound(e, 256) && !edidHasSound(e, 128));
    puts("DisplayPort sound tests passed");
}
