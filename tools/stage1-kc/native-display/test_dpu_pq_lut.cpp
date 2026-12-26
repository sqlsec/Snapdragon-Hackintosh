// SPDX-License-Identifier: MIT
#include "X1EDpuPqLut.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <unordered_map>

static double exactPqInv(double y)
{
    if (y <= 0.0) return 0.0;
    if (y >= 1.0) return 1.0;
    constexpr double m1 = 2610.0 / 16384.0;
    constexpr double m2 = (2523.0 / 4096.0) * 128.0;
    constexpr double c1 = 3424.0 / 4096.0;
    constexpr double c2 = (2413.0 / 4096.0) * 32.0;
    constexpr double c3 = (2392.0 / 4096.0) * 32.0;
    const double ym1 = pow(y, m1);
    return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

int main()
{
    using namespace x1e_pq_lut;

    // 1. Accuracy & monotonicity across all 1024 codes from 5.000 nits to 10000 nits (milliNits)
    const uint32_t peakMilliNits[] = {
        5000u, 9702u, 15450u, 30000u, 100000u, 140000u, 347373u,
        429050u, 500000u, 533480u, 667000u, 800000u, 993000u, 10000000u
    };
    int worstErr = 0;
    uint16_t prevTop = 0u;
    for (uint32_t pm : peakMilliNits) {
        uint16_t prev = 0u;
        for (uint32_t k = 0u; k < 1024u; ++k) {
            const uint16_t got = gammaToPqCode10MilliNits(k, pm, 220u);
            const double y = (static_cast<double>(pm) / 10000000.0) *
                             pow(static_cast<double>(k) / 1023.0, 2.2);
            const int exact = static_cast<int>(llround(exactPqInv(y) * 1023.0));
            const int err = abs(static_cast<int>(got) - exact);
            if (err > worstErr) worstErr = err;
            assert(got >= prev);
            assert(err <= 1);
            prev = got;
        }
        assert(gammaToPqCode10MilliNits(0u, pm, 220u) == 0u);
        const uint16_t top = gammaToPqCode10MilliNits(1023u, pm, 220u);
        assert(top > prevTop); // strictly increasing across all 16 notches + HDR peak
        prevTop = top;
    }
    assert(gammaToPqCode10(1023u, 993u, 220u) == gammaToPqCode10MilliNits(1023u, 993000u, 220u));
    printf("Accuracy verified: worst error = %d LSB across all 1024 codes (5..10000 nits, milliNit precision)\n", worstErr);
    printf("Sample @5 nits: k=1023->%u | @140 nits: k=1023->%u | @667 nits: k=1023->%u | @993 nits: k=0->%u k=16->%u k=128->%u k=512->%u k=1023->%u\n",
           gammaToPqCode10MilliNits(1023, 5000), gammaToPqCode10MilliNits(1023, 140000),
           gammaToPqCode10MilliNits(1023, 667000),
           gammaToPqCode10(0, 993), gammaToPqCode10(16, 993),
           gammaToPqCode10(128, 993), gammaToPqCode10(512, 993),
           gammaToPqCode10(1023, 993));

    // 2. MMIO register sequence check
    std::unordered_map<uint32_t, uint32_t> regs;
    uint32_t c0Writes = 0, c1Writes = 0, c2Writes = 0;
    auto rd = [&](uint32_t off) -> uint32_t { return regs[off]; };
    auto wr = [&](uint32_t off, uint32_t val) {
        regs[off] = val;
        if (off == kDspp0GcOff + kGcC0Off || off == kDspp1GcOff + kGcC0Off) c0Writes++;
        if (off == kDspp0GcOff + kGcC1Off || off == kDspp1GcOff + kGcC1Off) c1Writes++;
        if (off == kDspp0GcOff + kGcC2Off || off == kDspp1GcOff + kGcC2Off) c2Writes++;
    };

    applyDsppPqLut(rd, wr, 993u, 220u);
    assert(c0Writes == 1024u && c1Writes == 1024u && c2Writes == 1024u);
    assert(regs[kDspp0GcOff + kGcOpModeOff] == kGcOpEnable10Bit);
    assert(regs[kDspp1GcOff + kGcOpModeOff] == kGcOpEnable10Bit);
    assert(regs[kDspp0GcOff + kGcLutSwapOff] == 1u);
    assert(regs[kDspp1GcOff + kGcLutSwapOff] == 1u);
    assert((regs[kCtl0Off + kCtlDspp0FlushOff] & kDsppGcFlushBit) == kDsppGcFlushBit);
    assert((regs[kCtl0Off + kCtlDspp1FlushOff] & kDsppGcFlushBit) == kDsppGcFlushBit);
    assert((regs[kCtl0Off + kCtlFlushOff] & kCtlFlushDsppBit) == kCtlFlushDsppBit);

    // 3. Bypass check
    applyDsppPqLut(rd, wr, 0u);
    assert(regs[kDspp0GcOff + kGcOpModeOff] == 0u);
    assert(regs[kDspp1GcOff + kGcOpModeOff] == 0u);

    printf("ALL X1EDpuPqLut UNIT TESTS PASSED\n");
    return 0;
}
