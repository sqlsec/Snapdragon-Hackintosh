// SPDX-License-Identifier: MIT
// Host ASan + UBSan + TSan unit tests for X1EMemlat SKU frequency-map calibration,
// SCMI PERF v4 1-OPP/page pagination, 32-bit wraparound protection, and X1EGopDisplay
// integration invariants:
//   - X1E-78-100 (3417 MHz): low-power anchors (999/1440 MHz) preserved, top DDR/LLCC
//     anchor calibrated to 3050..3100 MHz (90% elastic), DDR_QOS=1 trigger in 2700..2760 MHz.
//   - X1E-84-100 (3860 MHz & >=3800 MHz): 100% unchanged reference table.
//   - X1P-64-100 (2976 MHz): strictly monotonic calibration reaching 4224/1066/DDR_QOS=1.
//   - Escape hatch x1e-memlat-sku-scale=0 (skuScaleOverride=0): exact 3860 MHz fallback.
//   - Boundary / overflow / monotonicity guards + SCMI PERF probeMaxCpuMhz().

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "X1EMemlat.h"

namespace {

struct CapturedMsg {
    uint8_t proto;
    uint8_t msgId;
    std::vector<uint32_t> payload;
};

struct MockCpucpFull {
    alignas(64) uint8_t txRegs[0x200];
    alignas(64) uint8_t shmem[0x400];
    std::vector<CapturedMsg> log;
    uint32_t perfVer = 0x00040000u;
    uint32_t perfSustKhz = 3417600u;
    uint32_t perfSustLvl = 12u;
    uint32_t perfTopIndKhz = 3417600u;
    uint32_t perfTotalOpps = 2u;
    uint32_t perfMaxPerPage = 0u;
    uint32_t perfDescStopAfter = 0u;
    uint32_t perfDescCalls = 0u;
    std::vector<uint32_t> perfExplicitKhz;
    bool perfExplicitIndZero = false;
    bool perfV3Mode = false;
    uint32_t perfV3TopPerfVal = 12u;
    bool perfFail = false;

    void reset()
    {
        std::memset(txRegs, 0, sizeof(txRegs));
        std::memset(shmem, 0, sizeof(shmem));
        log.clear();
        perfDescCalls = 0u;
        auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(shmem);
        shm->channel_status = x1e_cpufreq::kChanFree;
    }

    void processPending()
    {
        auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(shmem);
        if (shm->channel_status & x1e_cpufreq::kChanFree)
            return;

        const uint32_t hdr = shm->msg_header;
        const uint8_t msgId = hdr & 0xffu;
        const uint8_t proto = (hdr >> 10) & 0xffu;
        const uint32_t len = shm->length;
        assert(len >= 4u && len <= 0x200u);
        const uint32_t nWords = (len - 4u) / 4u;

        CapturedMsg cm{proto, msgId, {}};
        cm.payload.resize(nWords);
        for (uint32_t i = 0; i < nWords; ++i)
            cm.payload[i] = shm->msg_payload[i];
        log.push_back(cm);

        if (proto == x1e_cpufreq::kProtoPerf) {
            if (perfFail) {
                shm->msg_payload[0] = static_cast<uint32_t>(-1); // SCMI_NOT_SUPPORTED
                shm->length = 8u;
            } else if (msgId == x1e_cpufreq::kMsgVersion) {
                shm->msg_payload[0] = 0u;
                shm->msg_payload[1] = perfVer;
                shm->length = 12u;
            } else if (msgId == x1e_cpufreq::kMsgDomAttrs) {
                shm->msg_payload[0] = 0u;
                shm->msg_payload[1] = 0u;
                shm->msg_payload[2] = 0u;
                shm->msg_payload[3] = perfSustKhz;
                shm->msg_payload[4] = perfSustLvl;
                shm->length = 8u + 4u * 4u;
            } else if (msgId == x1e_cpufreq::kMsgDescLevels) {
                ++perfDescCalls;
                const uint32_t startIdx = (nWords >= 2u) ? cm.payload[1] : 0u;
                const uint32_t total = !perfExplicitKhz.empty()
                    ? static_cast<uint32_t>(perfExplicitKhz.size())
                    : ((perfTotalOpps > 0u) ? perfTotalOpps : 2u);
                if (perfDescStopAfter > 0u && perfDescCalls > perfDescStopAfter) {
                    shm->msg_payload[0] = static_cast<uint32_t>(-1);
                    shm->length = 8u;
                } else {
                    const uint32_t avail = (startIdx < total) ? (total - startIdx) : 0u;
                    const uint32_t ret = (perfMaxPerPage > 0u && avail > perfMaxPerPage)
                        ? perfMaxPerPage
                        : avail;
                    const uint32_t rem = (avail > ret) ? (avail - ret) : 0u;
                    shm->msg_payload[0] = 0u;
                    shm->msg_payload[1] = (rem << 16) | ret;
                    const uint32_t stride = perfV3Mode ? 3u : 5u;
                    uint32_t wordsWritten = 1u;
                    for (uint32_t j = 0; j < ret; ++j) {
                        const uint32_t oppIdx = startIdx + j;
                        const uint32_t base = 2u + j * stride;
                        if (base + stride > 112u) break;
                        if (perfV3Mode) {
                            shm->msg_payload[base + 0u] = (oppIdx + 1u == total) ? perfV3TopPerfVal : oppIdx;
                            shm->msg_payload[base + 1u] = 100u + oppIdx;
                            shm->msg_payload[base + 2u] = 10u;
                        } else if (!perfExplicitKhz.empty()) {
                            const uint32_t khz = perfExplicitKhz[oppIdx];
                            shm->msg_payload[base + 0u] = khz;
                            shm->msg_payload[base + 1u] = 100u + oppIdx * 50u;
                            shm->msg_payload[base + 2u] = 10u;
                            shm->msg_payload[base + 3u] = perfExplicitIndZero ? 0u : khz;
                            shm->msg_payload[base + 4u] = oppIdx;
                        } else {
                            const uint32_t indKhz = (oppIdx + 1u == total)
                                ? perfTopIndKhz
                                : (710400u + oppIdx * 100000u);
                            shm->msg_payload[base + 0u] = oppIdx;
                            shm->msg_payload[base + 1u] = 100u + oppIdx * 50u;
                            shm->msg_payload[base + 2u] = 10u;
                            shm->msg_payload[base + 3u] = indKhz;
                            shm->msg_payload[base + 4u] = oppIdx;
                        }
                        wordsWritten += stride;
                    }
                    shm->length = 8u + wordsWritten * 4u;
                }
            } else {
                shm->msg_payload[0] = 0u;
                shm->length = 8u;
            }
        } else if (proto == x1e_memlat::kProtoQcomGeneric && msgId == x1e_memlat::kMsgVersion) {
            shm->msg_payload[0] = 0u;
            shm->msg_payload[1] = 0x00010000u;
            shm->length = 12u;
        } else {
            shm->msg_payload[0] = 0u;
            shm->length = 8u;
        }
        shm->channel_status = x1e_cpufreq::kChanFree;
    }
};

static MockCpucpFull gMock;
static void mockDelayUs(uint32_t) { gMock.processPending(); }

static void verifyMonotonicAndMemPreserved(const x1e_memlat::FreqMapRow *src,
                                           const x1e_memlat::FreqMapRow *dst,
                                           uint32_t n,
                                           uint32_t maxCpuMhz)
{
    for (uint32_t i = 0; i < n; ++i) {
        assert(dst[i].memMhz == src[i].memMhz);
        if (src[i].cpuMhz <= x1e_memlat::kLowAnchorCutoffMhz) {
            assert(dst[i].cpuMhz == src[i].cpuMhz);
        }
        if (i > 0u) {
            assert(dst[i].cpuMhz > dst[i - 1u].cpuMhz);
        }
        if (maxCpuMhz >= x1e_memlat::kMinPlausibleMaxCpuMhz) {
            assert(dst[i].cpuMhz <= maxCpuMhz);
        }
    }
}

static void testYogaX1e78Calibration()
{
    using namespace x1e_memlat;
    const uint32_t maxMhz = 3417u;

    // DDR mon_0: low-power 999/1440 preserved, top anchor in 3050..3100 MHz (90% elastic) -> 4224 MHz DDR
    FreqMapRow ddr[kMaxMapRows]{};
    assert(calibrateFreqMap(kHwDdr, kHamoaDdrMonitors[0].map, kHamoaDdrMonitors[0].mapLen, maxMhz, true, ddr));
    verifyMonotonicAndMemPreserved(kHamoaDdrMonitors[0].map, ddr, kHamoaDdrMonitors[0].mapLen, maxMhz);
    assert(ddr[0].cpuMhz == 999u && ddr[0].memMhz == 547u);
    assert(ddr[1].cpuMhz == 1440u && ddr[1].memMhz == 768u);
    assert(ddr[5].cpuMhz >= 3050u && ddr[5].cpuMhz <= 3100u && ddr[5].memMhz == 4224u);

    // DDR passive mon_3
    FreqMapRow ddr3[kMaxMapRows]{};
    assert(calibrateFreqMap(kHwDdr, kHamoaDdrMonitors[3].map, kHamoaDdrMonitors[3].mapLen, maxMhz, true, ddr3));
    verifyMonotonicAndMemPreserved(kHamoaDdrMonitors[3].map, ddr3, kHamoaDdrMonitors[3].mapLen, maxMhz);
    assert(ddr3[0].cpuMhz == 1440u);
    assert(ddr3[3].cpuMhz >= 3050u && ddr3[3].cpuMhz <= 3100u && ddr3[3].memMhz == 2092u);

    // LLCC mon_0: top anchor in 3050..3100 MHz (90% elastic) -> 1066 MHz LLCC
    FreqMapRow llcc[kMaxMapRows]{};
    assert(calibrateFreqMap(kHwLlcc, kHamoaLlccMonitors[0].map, kHamoaLlccMonitors[0].mapLen, maxMhz, true, llcc));
    verifyMonotonicAndMemPreserved(kHamoaLlccMonitors[0].map, llcc, kHamoaLlccMonitors[0].mapLen, maxMhz);
    assert(llcc[0].cpuMhz == 999u && llcc[1].cpuMhz == 1440u);
    assert(llcc[5].cpuMhz >= 3050u && llcc[5].cpuMhz <= 3100u && llcc[5].memMhz == 1066u);

    // DDR_QOS: row 1 (qos=1) falls inside 80% elastic window 2700..2760 MHz (2733 MHz on 3417 MHz SKU)
    FreqMapRow qos[kMaxMapRows]{};
    assert(calibrateFreqMap(kHwDdrQosCompute, kHamoaDdrQosMonitors[0].map, kHamoaDdrQosMonitors[0].mapLen, maxMhz, true, qos));
    verifyMonotonicAndMemPreserved(kHamoaDdrQosMonitors[0].map, qos, kHamoaDdrQosMonitors[0].mapLen, maxMhz);
    assert(qos[0].memMhz == 0u && qos[1].memMhz == 1u);
    assert(qos[1].cpuMhz >= 2700u && qos[1].cpuMhz <= 2760u);
}

static void testX1e84Unchanged()
{
    using namespace x1e_memlat;
    for (uint32_t maxMhz : {3800u, 3860u, 4200u, UINT32_MAX}) {
        for (uint32_t g = 0; g < 3u; ++g) {
            const auto &grp = kHamoaGroups[g];
            for (uint32_t m = 0; m < grp.monCount; ++m) {
                FreqMapRow out[kMaxMapRows]{};
                assert(!calibrateFreqMap(grp.hwType, grp.monitors[m].map, grp.monitors[m].mapLen, maxMhz, true, out));
                for (uint32_t r = 0; r < grp.monitors[m].mapLen; ++r) {
                    assert(out[r].cpuMhz == grp.monitors[m].map[r].cpuMhz);
                    assert(out[r].memMhz == grp.monitors[m].map[r].memMhz);
                }
            }
        }
    }
}

static void testX1p64Calibration()
{
    using namespace x1e_memlat;
    const uint32_t maxMhz = 2976u;
    for (uint32_t g = 0; g < 3u; ++g) {
        const auto &grp = kHamoaGroups[g];
        for (uint32_t m = 0; m < grp.monCount; ++m) {
            FreqMapRow out[kMaxMapRows]{};
            assert(calibrateFreqMap(grp.hwType, grp.monitors[m].map, grp.monitors[m].mapLen, maxMhz, true, out));
            verifyMonotonicAndMemPreserved(grp.monitors[m].map, out, grp.monitors[m].mapLen, maxMhz);
            if (grp.hwType == kHwDdrQosCompute) {
                assert(out[1].cpuMhz >= 2350u && out[1].cpuMhz <= 2450u);
            } else {
                const uint32_t last = grp.monitors[m].mapLen - 1u;
                assert(out[last].cpuMhz >= 2650u && out[last].cpuMhz <= 2720u);
            }
        }
    }
}

static void testBoundaryAndOverflowGuards()
{
    using namespace x1e_memlat;

    // Below-floor bogus CPU freq safely clamps to 1800 MHz & stays strictly monotonic
    for (uint32_t badMhz : {1u, 500u, 1200u, 1799u, 1800u}) {
        FreqMapRow ddr[kMaxMapRows]{};
        assert(calibrateFreqMap(kHwDdr, kHamoaDdrMonitors[0].map, kHamoaDdrMonitors[0].mapLen, badMhz, true, ddr));
        for (uint32_t i = 1u; i < kHamoaDdrMonitors[0].mapLen; ++i)
            assert(ddr[i].cpuMhz > ddr[i - 1u].cpuMhz);
        assert(ddr[0].cpuMhz == 999u && ddr[1].cpuMhz == 1440u);

        FreqMapRow qos[kMaxMapRows]{};
        assert(calibrateFreqMap(kHwDdrQosCompute, kHamoaDdrQosMonitors[0].map, kHamoaDdrQosMonitors[0].mapLen, badMhz, true, qos));
        assert(qos[1].cpuMhz > qos[0].cpuMhz);
    }

    // maxCpuMhz == 0 or skuScaleEnabled == false returns verbatim reference table
    FreqMapRow out[kMaxMapRows]{};
    assert(!calibrateFreqMap(kHwDdr, kHamoaDdrMonitors[0].map, kHamoaDdrMonitors[0].mapLen, 0u, true, out));
    assert(out[5].cpuMhz == 3860u);
    assert(!calibrateFreqMap(kHwDdr, kHamoaDdrMonitors[0].map, kHamoaDdrMonitors[0].mapLen, 3417u, false, out));
    assert(out[5].cpuMhz == 3860u);

    // Null pointer safety
    assert(!calibrateFreqMap(kHwDdr, nullptr, 6u, 3417u, true, out));
    assert(!calibrateFreqMap(kHwDdr, kHamoaDdrMonitors[0].map, 6u, 3417u, true, nullptr));
}

static void testWireLevelStartHamoaAndEscapeHatch()
{
    using namespace x1e_memlat;

    // 1. startHamoa with explicit maxCpuMhz=3417 sends calibrated wire rows
    gMock.reset();
    State st = {};
    uint16_t tok = 1u;
    int rc = startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st,
                        kSampleMsDefault, kAllCpuMask, 3417u, 1);
    assert(rc == 0 && st.running && st.skuScaleApplied && st.calibratedMaxCpuMhz == 3417u);

    uint32_t ddrMaps = 0u, llccMaps = 0u, qosMaps = 0u;
    for (const auto &cm : gMock.log) {
        if (cm.proto != kProtoQcomGeneric || cm.msgId != kMsgSetParam || cm.payload.size() < 9u)
            continue;
        if (cm.payload[3] != kParamSetFreqMap)
            continue;
        const uint32_t hw = cm.payload[4];
        const uint32_t nr = cm.payload[6];
        const uint16_t topCpu = static_cast<uint16_t>(cm.payload[7u + nr - 1u] & 0xFFFFu);
        const uint16_t topMem = static_cast<uint16_t>(cm.payload[7u + nr - 1u] >> 16);
        if (hw == kHwDdr) {
            ddrMaps++;
            assert(topCpu >= 3050u && topCpu <= 3100u);
        } else if (hw == kHwLlcc) {
            llccMaps++;
            assert(topCpu >= 3050u && topCpu <= 3100u && topMem == 1066u);
        } else if (hw == kHwDdrQosCompute) {
            qosMaps++;
            assert(topCpu >= 2700u && topCpu <= 2760u && topMem == 1u);
        }
    }
    assert(ddrMaps == 4u && llccMaps == 3u && qosMaps == 3u);

    // 2. Escape hatch x1e-memlat-sku-scale=0 (skuScaleOverride=0) reverts 100% to 3860 MHz
    gMock.reset();
    State stOff = {};
    rc = startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, stOff,
                    kSampleMsDefault, kAllCpuMask, 3417u, 0);
    assert(rc == 0 && stOff.running && !stOff.skuScaleApplied && stOff.calibratedMaxCpuMhz == 0u);
    for (const auto &cm : gMock.log) {
        if (cm.proto == kProtoQcomGeneric && cm.msgId == kMsgSetParam &&
            cm.payload.size() >= 9u && cm.payload[3] == kParamSetFreqMap) {
            const uint32_t nr = cm.payload[6];
            const uint16_t topCpu = static_cast<uint16_t>(cm.payload[7u + nr - 1u] & 0xFFFFu);
            assert(topCpu == 3860u);
        }
    }

    // 3. Auto-probe via SCMI PERF (0x13) with skuScaleOverride=1 and maxCpuMhz=0
    gMock.reset();
    gMock.perfFail = false;
    gMock.perfTopIndKhz = 3417600u;
    State stAuto = {};
    rc = startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, stAuto,
                    kSampleMsDefault, kAllCpuMask, 0u, 1);
    assert(rc == 0 && stAuto.running && stAuto.skuScaleApplied && stAuto.calibratedMaxCpuMhz == 3417u);

    // 4. SCMI PERF probe failure falls back safely to 3417 (12-core) or 2976 (10-core 0x77f)
    gMock.reset();
    gMock.perfFail = true;
    assert(probeMaxCpuMhz(gMock.txRegs, gMock.shmem, tok, mockDelayUs, kAllCpuMask) == 3417u);
    assert(probeMaxCpuMhz(gMock.txRegs, gMock.shmem, tok, mockDelayUs, 0x77fu) == 2976u);

    // 5. 20-OPP SCMI v4 single-page response (101 words -> truncated to rxWords=96):
    //    must keep stride=5 (NOT misclassify as stride=3) and advance idx=19 to read entry 19 (3417 MHz).
    gMock.reset();
    gMock.perfFail = false;
    gMock.perfV3Mode = false;
    gMock.perfVer = 0x00040000u;
    gMock.perfTotalOpps = 20u;
    gMock.perfTopIndKhz = 3417600u;
    assert(probeMaxCpuMhz(gMock.txRegs, gMock.shmem, tok, mockDelayUs, kAllCpuMask) == 3417u);

    // Same 20-OPP v4 truncation even when PERF_VERSION reports 0 (heuristics fallback)
    gMock.reset();
    gMock.perfVer = 0u;
    assert(probeMaxCpuMhz(gMock.txRegs, gMock.shmem, tok, mockDelayUs, kAllCpuMask) == 3417u);

    // 6. sustLvl >= 0x80000000u must NOT wrap 32-bit sustLvl * 2u
    gMock.reset();
    gMock.perfV3Mode = true;
    gMock.perfVer = 0x00030000u;
    gMock.perfTotalOpps = 2u;
    gMock.perfSustKhz = 3000000u;
    gMock.perfSustLvl = 0x80000000u;
    gMock.perfV3TopPerfVal = 0x90000000u; // 1.125x sustLvl -> 3375 MHz
    assert(probeMaxCpuMhz(gMock.txRegs, gMock.shmem, tok, mockDelayUs, kAllCpuMask) == 3375u);
    gMock.perfV3Mode = false;
}

static void testLiveX1e78OneOppPerPage13Opps()
{
    using namespace x1e_memlat;

    // Live X1E-78-100 CPUCP SCMI PERF v4 behavior:
    //   ver=0x40000, sust=3417600 kHz / lvl=12, 1 OPP per PERF_DESCRIBE_LEVELS page,
    //   performance_value in kHz (710400..3417600). Previously page < 4u stopped at
    //   OPP 3 (1190400 kHz -> sku_mhz=1190).
    static const std::vector<uint32_t> kLiveOppsKhz = {
        710400u,  806400u,  998400u,  1190400u, 1440000u,
        1670400u, 1920000u, 2188800u, 2515200u, 2707200u,
        2976000u, 3206400u, 3417600u
    };

    uint16_t tok = 100u;
    gMock.reset();
    gMock.perfFail = false;
    gMock.perfV3Mode = false;
    gMock.perfVer = 0x00040000u;
    gMock.perfSustKhz = 3417600u;
    gMock.perfSustLvl = 12u;
    gMock.perfMaxPerPage = 1u;
    gMock.perfDescStopAfter = 0u;
    gMock.perfExplicitKhz = kLiveOppsKhz;
    gMock.perfExplicitIndZero = true;

    const uint32_t probedMhz = probeMaxCpuMhz(gMock.txRegs, gMock.shmem, tok, mockDelayUs, kAllCpuMask);
    assert(probedMhz == 3417u);
    assert(gMock.perfDescCalls == 13u);

    // End-to-end startHamoa auto-probe: DDR/LLCC top anchor == 3075 MHz (90%), DDR_QOS=1 == 2733 MHz (80%)
    gMock.reset();
    State st = {};
    const int rc = startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st,
                              kSampleMsDefault, kAllCpuMask, 0u, 1);
    assert(rc == 0 && st.running && st.skuScaleApplied && st.calibratedMaxCpuMhz == 3417u);
    assert(gMock.perfDescCalls == 13u);

    uint32_t ddrMaps = 0u, llccMaps = 0u, qosMaps = 0u;
    for (const auto &cm : gMock.log) {
        if (cm.proto != kProtoQcomGeneric || cm.msgId != kMsgSetParam || cm.payload.size() < 9u)
            continue;
        if (cm.payload[3] != kParamSetFreqMap)
            continue;
        const uint32_t hw = cm.payload[4];
        const uint32_t nr = cm.payload[6];
        const uint16_t topCpu = static_cast<uint16_t>(cm.payload[7u + nr - 1u] & 0xFFFFu);
        const uint16_t topMem = static_cast<uint16_t>(cm.payload[7u + nr - 1u] >> 16);
        if (hw == kHwDdr) {
            ddrMaps++;
            assert(topCpu == 3075u);
        } else if (hw == kHwLlcc) {
            llccMaps++;
            assert(topCpu == 3075u && topMem == 1066u);
        } else if (hw == kHwDdrQosCompute) {
            qosMaps++;
            assert(topCpu == 2733u && topMem == 1u);
        }
    }
    assert(ddrMaps == 4u && llccMaps == 3u && qosMaps == 3u);

    // Pagination must genuinely reach OPP 12 even when sustKhz is lower than top boost OPP
    gMock.reset();
    gMock.perfSustKhz = 3000000u;
    assert(probeMaxCpuMhz(gMock.txRegs, gMock.shmem, tok, mockDelayUs, kAllCpuMask) == 3417u);
    assert(gMock.perfDescCalls == 13u);

    // sustKhz lower-bound protection: if DESCRIBE_LEVELS fails after OPP 3 (1190400 kHz),
    // probeMaxCpuMhz() must NEVER drop below sustKhz / 1000u (3417 MHz)
    gMock.reset();
    gMock.perfSustKhz = 3417600u;
    gMock.perfDescStopAfter = 4u;
    assert(probeMaxCpuMhz(gMock.txRegs, gMock.shmem, tok, mockDelayUs, kAllCpuMask) == 3417u);

    gMock.perfMaxPerPage = 0u;
    gMock.perfDescStopAfter = 0u;
    gMock.perfExplicitKhz.clear();
    gMock.perfExplicitIndZero = false;
}

static void testGopDisplayIntegrationGuards()
{
    std::string dir(__FILE__);
    const size_t slash = dir.find_last_of('/');
    const std::string gopPath = (slash == std::string::npos ? "" : dir.substr(0, slash + 1)) + "X1EGopDisplay.cpp";
    std::ifstream in(gopPath);
    assert(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string src = ss.str();

    // 1. 64-bit OPP-to-kHz helper and 32-page SCMI v4 probe loop
    assert(src.find("x1eCpuOppToKhz(") != std::string::npos);
    assert(src.find("(uint64_t)lvl * gX1ECpuSustainedKhz") != std::string::npos);
    assert(src.find("page < 32") != std::string::npos);

    // 2. Per-cluster thermal policy and reentry guard wired
    assert(src.find("gX1EThermalPolicy") != std::string::npos);
    assert(src.find("gX1EThermalClusterMaxLvl") != std::string::npos);
    assert(src.find("gX1ECpuGovGuard") != std::string::npos);

    // 3. New debug.x1e_memlat_floor sysctl is root-only (CTLFLAG_RW | CTLFLAG_LOCKED, no CTLFLAG_ANYBODY)
    const size_t pos = src.find("x1e_memlat_floor,");
    assert(pos != std::string::npos);
    const size_t lineEnd = src.find(';', pos);
    assert(lineEnd != std::string::npos);
    const std::string decl = src.substr(pos, lineEnd - pos);
    assert(decl.find("CTLFLAG_RW | CTLFLAG_LOCKED") != std::string::npos);
    assert(decl.find("CTLFLAG_ANYBODY") == std::string::npos);
}

} // namespace

int main()
{
    testYogaX1e78Calibration();
    testX1e84Unchanged();
    testX1p64Calibration();
    testBoundaryAndOverflowGuards();
    testWireLevelStartHamoaAndEscapeHatch();
    testLiveX1e78OneOppPerPage13Opps();
    testGopDisplayIntegrationGuards();
    std::printf("test_memlat_sku_scaling: ALL PASSED\n");
    return 0;
}
