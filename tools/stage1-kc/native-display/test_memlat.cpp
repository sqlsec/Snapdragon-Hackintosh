// SPDX-License-Identifier: MIT
// Host ASan/UBSan/TSan unit test for clean-room X1EMemlat SCMI 0x80 wire protocol,
// X1ECpuFreq SCMI v4 transport + TickReentryGuard, MemlatFloorController, and
// X1ETsens per-cluster CPU + independent GPU thermal ceiling policy.
#include <assert.h>
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <thread>
#include <vector>

#include "X1EMemlat.h"
#include "X1ECpuFreq.h"
#include "X1ETsens.h"

namespace {

struct CapturedMsg {
    uint8_t proto;
    uint8_t msgId;
    uint32_t length;
    std::vector<uint32_t> payload;
};

struct MockCpucp {
    alignas(64) uint8_t txRegs[0x200];
    alignas(64) uint8_t shmem[0x400];
    std::vector<CapturedMsg> log;
    bool injectFail = false;
    uint32_t failOnParam = 0;

    void reset() {
        memset(txRegs, 0, sizeof(txRegs));
        memset(shmem, 0, sizeof(shmem));
        log.clear();
        injectFail = false;
        failOnParam = 0;
        auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(shmem);
        shm->channel_status = x1e_cpufreq::kChanFree;
    }

    void processPending() {
        auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(shmem);
        if (shm->channel_status & x1e_cpufreq::kChanFree)
            return;

        uint32_t hdr = shm->msg_header;
        uint8_t msgId = hdr & 0xffu;
        uint8_t proto = (hdr >> 10) & 0xffu;
        uint32_t len = shm->length;
        assert(len >= 4u && len <= 0x200u);
        uint32_t nWords = (len - 4u) / 4u;

        CapturedMsg cm;
        cm.proto = proto;
        cm.msgId = msgId;
        cm.length = len;
        cm.payload.resize(nWords);
        for (uint32_t i = 0; i < nWords; ++i)
            cm.payload[i] = shm->msg_payload[i];
        log.push_back(cm);

        if (proto == x1e_memlat::kProtoQcomGeneric && msgId == x1e_memlat::kMsgVersion) {
            shm->msg_payload[0] = 0u; // SCMI_SUCCESS
            shm->msg_payload[1] = 0x00010000u;
            shm->length = 12u;
        } else if (proto == x1e_memlat::kProtoQcomGeneric && msgId == x1e_memlat::kMsgGetParam) {
            assert(nWords == 7u);
            assert(cm.payload[0] == 0u);
            assert(cm.payload[1] == x1e_memlat::kAlgoMemlatLow);
            assert(cm.payload[2] == x1e_memlat::kAlgoMemlatHigh);
            assert(cm.payload[3] == x1e_memlat::kParamGetCurFreq);
            uint32_t hw = cm.payload[4];
            uint32_t mon = cm.payload[5];
            shm->msg_payload[0] = 0u;
            if (hw == x1e_memlat::kHwDdr) shm->msg_payload[1] = 4224000u - mon * 1000u;
            else if (hw == x1e_memlat::kHwLlcc) shm->msg_payload[1] = 1066000u;
            else shm->msg_payload[1] = 1u;
            shm->length = 12u;
        } else {
            assert(proto == x1e_memlat::kProtoQcomGeneric);
            assert(nWords >= 4u);
            assert(cm.payload[0] == 0u);
            assert(cm.payload[1] == x1e_memlat::kAlgoMemlatLow);
            assert(cm.payload[2] == x1e_memlat::kAlgoMemlatHigh);
            uint32_t pid = cm.payload[3];
            if (injectFail && pid == failOnParam) {
                shm->msg_payload[0] = static_cast<uint32_t>(-2); // SCMI_INVALID_PARAMETERS
            } else {
                shm->msg_payload[0] = 0u;
            }
            shm->length = 8u;
        }
        shm->channel_status = x1e_cpufreq::kChanFree;
    }
};

static MockCpucp gMock;

static void mockDelayUs(uint32_t)
{
    gMock.processPending();
}

// Mock CPUCP endpoint for SCMI PERF (0x13) DESCRIBE_LEVELS v4 large response.
struct MockPerf {
    alignas(64) uint8_t txRegs[0x200];
    alignas(64) uint8_t shmem[0x400];

    void processPending()
    {
        auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(shmem);
        if (shm->channel_status & x1e_cpufreq::kChanFree)
            return;
        // Response: status(0), num_levels word, 13 v4 entries * 5 words = 66 data words.
        shm->msg_payload[0] = 0u;
        shm->msg_payload[1] = (0u << 16) | 13u; // num_returned=13, remaining=0
        for (uint32_t j = 0; j < 13u; ++j) {
            const uint32_t base = 2u + j * 5u;
            shm->msg_payload[base + 0u] = j;                  // perf_val
            shm->msg_payload[base + 1u] = 1000u + j;          // power
            shm->msg_payload[base + 2u] = 100u + j;           // latency
            shm->msg_payload[base + 3u] = (j + 1u) * 100000u; // indicative_freq
            shm->msg_payload[base + 4u] = j;                  // level_index
        }
        const uint32_t dataWords = 1u + 13u * 5u; // 66 words after status
        shm->length = 8u + dataWords * 4u;
        shm->channel_status = x1e_cpufreq::kChanFree;
    }
};

static MockPerf gPerf;

static void mockPerfDelayUs(uint32_t)
{
    gPerf.processPending();
}

static uint32_t encodeTsensMc(int32_t tempMc)
{
    const int32_t tenths = tempMc / 100;
    return x1e_tsens::kSnValidBit | (static_cast<uint32_t>(tenths) & x1e_tsens::kSnTempMask);
}

static void writeTsensChannel(uint8_t *tmBase, uint32_t ch, int32_t tempMc)
{
    *reinterpret_cast<uint32_t *>(tmBase + x1e_tsens::kTmSnStatusBase + ch * 4u) = encodeTsensMc(tempMc);
}

static void testTickReentryGuardConcurrent()
{
    x1e_cpufreq::TickReentryGuard guard{};
    uint64_t nonAtomicShared = 0ULL;
    std::atomic<uint64_t> enteredCount{0ULL};
    std::atomic<uint64_t> rependCount{0ULL};
    std::atomic<bool> go{false};

    constexpr int kThreads = 8;
    constexpr int kIters = 2000;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&]() {
            while (!go.load(std::memory_order_acquire)) {}
            for (int i = 0; i < kIters; ++i) {
                if (!guard.tryEnter())
                    continue;
                for (;;) {
                    // Any concurrent overlap inside this critical region triggers TSan.
                    nonAtomicShared += 1ULL;
                    enteredCount.fetch_add(1ULL, std::memory_order_relaxed);
                    if (!guard.leaveAndShouldRepend())
                        break;
                    rependCount.fetch_add(1ULL, std::memory_order_relaxed);
                    if (!guard.tryEnter())
                        break;
                }
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto &th : threads)
        th.join();

    assert(guard.running == 0u);
    assert(nonAtomicShared == enteredCount.load(std::memory_order_acquire));
    assert(nonAtomicShared >= static_cast<uint64_t>(kIters));
}

static void testMemlatFloorController()
{
    using namespace x1e_memlat;

    MemlatFloorController ctrl{};

    // Disabled controller is a strict no-op
    auto d0 = ctrl.step(1000000ULL, false, 0u, true, true, true, 100u, 1200u);
    assert(!d0.needUpdate && d0.tier == 0u);

    // Initial idle tick initializes tier 0
    auto d1 = ctrl.step(1000000ULL, true, 0u, false, false, false, 5u, 10u);
    assert(d1.needUpdate && d1.tier == 0u);
    assert(d1.ddrMinKhz == MemlatFloorController::kDdrIdleKhz);
    assert(d1.llccMinKhz == MemlatFloorController::kLlccIdleKhz);
    assert(d1.qosMinLevel == MemlatFloorController::kQosIdleLevel);

    // Steady idle emits zero SCMI updates
    auto d2 = ctrl.step(20000000ULL, true, 0u, false, false, false, 5u, 10u);
    assert(!d2.needUpdate && d2.tier == 0u);

    // Single non-UI moderate blip (peak 40%) does NOT jump to tier 1 (requires activeStreak >= 2)
    auto dBlip = ctrl.step(40000000ULL, true, 0u, false, false, false, 40u, 40u);
    assert(!dBlip.needUpdate && dBlip.tier == 0u);

    // Second consecutive moderate tick promotes to tier 1 (2092 / 806 / QoS=1)
    auto dAct = ctrl.step(60000000ULL, true, 0u, false, false, false, 40u, 40u);
    assert(dAct.needUpdate && dAct.tier == 1u);
    assert(dAct.ddrMinKhz == MemlatFloorController::kDdrActiveKhz);
    assert(dAct.llccMinKhz == MemlatFloorController::kLlccActiveKhz);
    assert(dAct.qosMinLevel == MemlatFloorController::kQosActiveLevel);

    // Single-core heavy burst requires 3 consecutive ticks (peakMaxU >= 85%)
    auto dB1 = ctrl.step(80000000ULL, true, 0u, false, false, false, 90u, 90u);
    assert(!dB1.needUpdate && dB1.tier == 1u);
    auto dB2 = ctrl.step(100000000ULL, true, 0u, false, false, false, 90u, 90u);
    assert(!dB2.needUpdate && dB2.tier == 1u);
    auto dB3 = ctrl.step(120000000ULL, true, 0u, false, false, false, 90u, 90u);
    assert(dB3.needUpdate && dB3.tier == 2u);
    assert(dB3.ddrMinKhz == MemlatFloorController::kDdrBurstKhz);
    assert(dB3.llccMinKhz == MemlatFloorController::kLlccBurstKhz);
    assert(dB3.qosMinLevel == MemlatFloorController::kQosBurstLevel);

    // Down-hold: idle for 300 ms stays at tier 2
    auto dHold0 = ctrl.step(200000000ULL, true, 0u, false, false, false, 2u, 4u);
    assert(!dHold0.needUpdate && dHold0.tier == 2u);
    auto dHold1 = ctrl.step(500000000ULL, true, 0u, false, false, false, 2u, 4u);
    assert(!dHold1.needUpdate && dHold1.tier == 2u);

    // At >= 400 ms idle, steps down 2 -> 1 (not straight to 0)
    auto dStep1 = ctrl.step(600000000ULL, true, 0u, false, false, false, 2u, 4u);
    assert(dStep1.needUpdate && dStep1.tier == 1u);
    assert(dStep1.ddrMinKhz == MemlatFloorController::kDdrActiveKhz);

    // Another 400 ms idle steps down 1 -> 0
    auto dStep0 = ctrl.step(1000000000ULL, true, 0u, false, false, false, 2u, 4u);
    assert(dStep0.needUpdate && dStep0.tier == 0u);
    assert(dStep0.ddrMinKhz == MemlatFloorController::kDdrIdleKhz);

    // Immediate promotion to tier 2 on multi-core saturation (>= 300% total)
    auto dSat = ctrl.step(1020000000ULL, true, 0u, false, false, false, 60u, 320u);
    assert(dSat.needUpdate && dSat.tier == 2u);

    // Explicit user DDR floor overrides tier floor and clamps at kDdrMaxKhz
    ctrl.seed(0u, 0u);
    auto dUser = ctrl.step(2000000000ULL, true, 2700000u, false, false, false, 1u, 2u);
    assert(dUser.needUpdate && dUser.tier == 0u && dUser.ddrMinKhz == 2700000u);
    auto dClamp = ctrl.step(2020000000ULL, true, 9999000u, false, false, false, 1u, 2u);
    assert(dClamp.needUpdate && dClamp.ddrMinKhz == MemlatFloorController::kDdrMaxKhz);
}

static void testTsensPerClusterAndGpuPolicy()
{
    using namespace x1e_tsens;

    alignas(64) uint8_t tmBuf[kNumControllers][0x1000];
    memset(tmBuf, 0, sizeof(tmBuf));
    volatile uint8_t *bases[kNumControllers] = { tmBuf[0], tmBuf[1], tmBuf[2], tmBuf[3] };

    // Populate cluster 0 hot core (99.5 C), cluster 1 cool core (62 C) with warm cpuss1 (97.0 C),
    // cluster 2 cool core (58 C) with hot cpuss2 (98.5 C), GPUSS cool (55 C), NSP cool (50 C).
    writeTsensChannel(tmBuf[0], 1u, 99500);
    writeTsensChannel(tmBuf[0], 9u, 85000);
    writeTsensChannel(tmBuf[1], 2u, 62000);
    writeTsensChannel(tmBuf[1], 9u, 97000); // within 3 C headroom -> eff 94 C (< 95 C)
    writeTsensChannel(tmBuf[2], 3u, 58000);
    writeTsensChannel(tmBuf[2], 10u, 98500); // exceeds 3 C headroom -> eff 95.5 C (>= 95 C)
    writeTsensChannel(tmBuf[3], 1u, 50000);  // NSP
    writeTsensChannel(tmBuf[3], 7u, 55000);  // GPUSS

    Snapshot snap = sampleAll(bases);
    assert(snap.valid);
    assert(snap.clusterMaxMc[0] == 99500 && snap.cpussMaxMc[0] == 85000);
    assert(snap.clusterMaxMc[1] == 62000 && snap.cpussMaxMc[1] == 97000);
    assert(snap.clusterMaxMc[2] == 58000 && snap.cpussMaxMc[2] == 98500);
    assert(snap.nspMaxMc == 50000 && snap.gpuMaxMc == 55000);
    assert(snap.overallMaxMc == 99500);
    assert(maxCpuClusterMc(snap) == 99500);

    ThermalPolicyState pol{};
    ThermalPolicyDecision dec = pol.evaluate(snap, 95);
    assert(dec.clusterMaxLvl[0] == 8u);   // 99.5 C -> d=4500 -> OPP 8
    assert(dec.clusterMaxLvl[1] == 12u);  // cool cores + cpuss 97 C (eff 94 C) stays uncapped
    assert(dec.clusterMaxLvl[2] == 11u);  // cpuss 98.5 C (eff 95.5 C) trims gently to OPP 11
    assert(dec.globalMaxLvl == 8u);
    assert(dec.overallState == 1);
    assert(dec.gpuMaxOpp == 13);          // cool GPU is not throttled by hot CPU cluster

    // Hysteresis: cluster 0 drops to 98.0 C -> still above recovery threshold for OPP 9 (97.0 C)
    writeTsensChannel(tmBuf[0], 1u, 98000);
    snap = sampleAll(bases);
    dec = pol.evaluate(snap, 95);
    assert(dec.clusterMaxLvl[0] == 8u);

    // Cluster 0 drops to 96.5 C -> <= 97.0 C recovery for OPP 9 -> steps up one notch (8 -> 9)
    writeTsensChannel(tmBuf[0], 1u, 96500);
    snap = sampleAll(bases);
    dec = pol.evaluate(snap, 95);
    assert(dec.clusterMaxLvl[0] == 9u);

    // Independent GPUSS thermal ladder (86 C -> OPP 10; 101 C -> OPP 2)
    writeTsensChannel(tmBuf[3], 7u, 86000);
    snap = sampleAll(bases);
    dec = pol.evaluate(snap, 95);
    assert(dec.gpuMaxOpp == 10);

    writeTsensChannel(tmBuf[3], 7u, 101000);
    snap = sampleAll(bases);
    dec = pol.evaluate(snap, 95);
    assert(dec.gpuMaxOpp == 2);

    // Die-wide hardware-imminent emergency cap (overall >= 115 C -> OPP 2, >= 118 C -> OPP 1)
    writeTsensChannel(tmBuf[3], 1u, 115000);
    snap = sampleAll(bases);
    dec = pol.evaluate(snap, 95);
    assert(dec.clusterMaxLvl[0] <= 2u && dec.clusterMaxLvl[1] <= 2u && dec.clusterMaxLvl[2] <= 2u);
    assert(dec.overallState == 2);

    writeTsensChannel(tmBuf[3], 1u, 118000);
    snap = sampleAll(bases);
    dec = pol.evaluate(snap, 95);
    assert(dec.clusterMaxLvl[0] == 1u && dec.clusterMaxLvl[1] == 1u && dec.clusterMaxLvl[2] == 1u);

    // IOPM percentage helpers stay strictly monotonic
    for (uint32_t lvl = 1u; lvl <= 12u; ++lvl)
        assert(cpuSpeedLimitPercent(lvl) > cpuSpeedLimitPercent(lvl - 1u));
    assert(gpuPerformanceLimitPercent(13) == 100u && gpuPerformanceLimitPercent(2) == 31u);
}

} // namespace

int main()
{
    // 1. Verify full Hamoa start sequence wire encoding
    gMock.reset();
    x1e_memlat::State st = {};
    uint16_t tok = 1u;
    int rc = x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st);
    assert(rc == 0);
    assert(st.protoVer == 0x10000u);
    assert(st.configured);
    assert(st.running);
    assert(st.failedStep == 0u);

    // Expected total SCMI transactions:
    // 1 (version) + 1 (common_ev)
    // + group 0 (DDR): 1 (mem_grp) + 1 (grp_ev) + 4 monitors * 6 msgs = 26
    // + group 1 (LLCC): 1 + 1 + 3 * 6 = 20
    // + group 2 (DDR_QOS): 1 + 1 + 3 * 6 = 20
    // + 1 (sample_ms) + 1 (legacy_method) + 1 (start_timer) = 3
    // Total = 2 + 26 + 20 + 20 + 3 = 71 (txCount excludes version -> 70)
    assert(gMock.log.size() == 71u);
    assert(st.txCount == 70u);

    // Verify msg[0]: VERSION
    assert(gMock.log[0].proto == 0x80u && gMock.log[0].msgId == 0x00u && gMock.log[0].length == 4u);

    // Verify msg[1]: COMMON_EV_MAP (param 18, 16B hdr + 28B payload = 44B -> length 48)
    assert(gMock.log[1].msgId == 0x10u);
    assert(gMock.log[1].length == 4u + 16u + 28u);
    assert(gMock.log[1].payload[3] == 18u);
    assert(gMock.log[1].payload[4] == 5u);
    assert(gMock.log[1].payload[5] == 0xffu);
    assert(gMock.log[1].payload[6] == 0x2u && gMock.log[1].payload[10] == 0x3u);

    // Verify msg[2]: DDR SET_MEM_GROUP (param 16, 16B hdr + 36B payload = 52B -> length 56)
    assert(gMock.log[2].length == 4u + 16u + 36u);
    assert(gMock.log[2].payload[3] == 16u);
    assert(gMock.log[2].payload[4] == 0xfffu); // cpumask
    assert(gMock.log[2].payload[5] == 0u);     // DDR hwType

    // Verify msg[4]: DDR mon_0 SET_MONITOR (param 17, 36B payload)
    assert(gMock.log[4].length == 4u + 16u + 36u);
    assert(gMock.log[4].payload[3] == 17u);
    assert(gMock.log[4].payload[4] == 0x00fu); // cluster 0 cpumask
    assert(gMock.log[4].payload[5] == 0u);     // hwType DDR
    assert(gMock.log[4].payload[6] == 0u);     // monType 0 (ipmCeil != 0)
    assert(gMock.log[4].payload[7] == 0u);     // monIdx 0
    char monName[21] = {};
    memcpy(monName, &gMock.log[4].payload[8], 20);
    assert(strcmp(monName, "mon_0") == 0);

    // Verify msg[7]: DDR mon_0 SET_FREQ_MAP (param 32, 16B hdr + 52B payload = 68B -> length 72)
    assert(gMock.log[7].length == 4u + 16u + 52u);
    assert(gMock.log[7].payload[3] == 32u);
    assert(gMock.log[7].payload[4] == 0u); // hwType DDR
    assert(gMock.log[7].payload[5] == 0u); // monIdx 0
    assert(gMock.log[7].payload[6] == 6u); // 6 rows
    assert(gMock.log[7].payload[7] == ((547u << 16) | 999u));
    assert(gMock.log[7].payload[12] == ((4224u << 16) | 3860u));
    assert(gMock.log[7].payload[13] == 0u);

    // Verify DDR mon_1 (cluster 1) and mon_2 (cluster 2) default 12-core cpumasks
    assert(gMock.log[10].payload[3] == 17u && gMock.log[10].payload[4] == 0x0f0u);
    assert(gMock.log[16].payload[3] == 17u && gMock.log[16].payload[4] == 0xf00u);

    // Verify DDR mon_3 (passive, ipmCeil=0 -> monType=1) at msg[4 + 3*6 = 22]
    assert(gMock.log[22].payload[3] == 17u);
    assert(gMock.log[22].payload[4] == 0xfffu);
    assert(gMock.log[22].payload[6] == 1u); // monType == 1!
    assert(gMock.log[22].payload[7] == 3u); // monIdx == 3

    // Verify last 3 messages: sample_ms (31), legacy (39), start_timer (0x12 / param 36)
    assert(gMock.log[68].msgId == 0x10u && gMock.log[68].payload[3] == 31u && gMock.log[68].payload[4] == 4u);
    assert(gMock.log[69].msgId == 0x10u && gMock.log[69].payload[3] == 39u && gMock.log[69].payload[4] == 1u);
    assert(gMock.log[70].msgId == 0x12u && gMock.log[70].payload[3] == 36u && gMock.log[70].length == 20u);

    // 2. Verify GET_PARAM cur freq queries
    int qrc = x1e_memlat::queryAllCurFreqs(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st);
    assert(qrc == 0);
    assert(st.ddrKhz[0] == 4224000u && st.ddrKhz[3] == 4221000u);
    assert(st.llccKhz[0] == 1066000u && st.qosVal[0] == 1u);

    // 3. Verify STOP_ACTIVITY and idempotent re-START (only START_TIMER, no duplicate SET_MEM_GROUP)
    int src = x1e_memlat::stopHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st);
    assert(src == 0);
    assert(!st.running);
    assert(st.configured);
    assert(gMock.log.back().msgId == 0x13u && gMock.log.back().payload[3] == 37u && gMock.log.back().length == 20u);

    size_t beforeRestart = gMock.log.size();
    int rrc = x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st);
    assert(rrc == 0);
    assert(st.running);
    assert(gMock.log.size() == beforeRestart + 1u);
    assert(gMock.log.back().msgId == 0x12u && gMock.log.back().payload[3] == 36u && gMock.log.back().length == 20u);

    // 4. Verify error handling stops cleanly and records failedParam
    gMock.reset();
    gMock.injectFail = true;
    gMock.failOnParam = x1e_memlat::kParamSetFreqMap;
    x1e_memlat::State stErr = {};
    int erc = x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, stErr);
    assert(erc == -6);
    assert(stErr.lastScmiStatus == -2);
    assert(stErr.failedParam == x1e_memlat::kParamSetFreqMap);
    assert(!stErr.running);

    // 5. Verify DDR_QOS conservative baseline (3860 MHz) & kHz unit ceiling (1000u)
    assert(x1e_memlat::kHamoaGroups[2].hwType == x1e_memlat::kHwDdrQosCompute);
    assert(x1e_memlat::kHamoaGroups[2].minKhz == 0u);
    assert(x1e_memlat::kHamoaGroups[2].maxKhz == 1000u);
    for (uint32_t m = 0; m < 3u; ++m) {
        assert(x1e_memlat::kHamoaDdrQosMonitors[m].map[1].cpuMhz == 3860u);
        assert(x1e_memlat::kHamoaDdrQosMonitors[m].map[1].memMhz == 1u);
    }

    // 6. Verify 10-core X1P-64-100 (4+3+3) topology mask: cpu7/cpu11 bits (0x080/0x800) stay clear
    gMock.reset();
    x1e_memlat::State st10 = {};
    int rc10 = x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st10,
                                      x1e_memlat::kSampleMsDefault, 0x77fu);
    assert(rc10 == 0);
    assert(gMock.log[2].payload[4] == 0x77fu);  // DDR group mask
    assert(gMock.log[4].payload[4] == 0x00fu);  // cluster 0: cpu0-3
    assert(gMock.log[10].payload[4] == 0x070u); // cluster 1: cpu4-6
    assert(gMock.log[16].payload[4] == 0x700u); // cluster 2: cpu8-10
    assert(gMock.log[22].payload[4] == 0x77fu); // DDR passive all-core monitor
    uint32_t groups = 0u, mons = 0u;
    for (const auto &cm : gMock.log) {
        if (cm.msgId != x1e_memlat::kMsgSetParam || cm.payload.size() < 5u)
            continue;
        const uint32_t pid = cm.payload[3];
        if (pid == x1e_memlat::kParamSetMemGroup) {
            assert(cm.payload[4] == 0x77fu);
            groups++;
        } else if (pid == x1e_memlat::kParamSetMonitor) {
            assert((cm.payload[4] & 0x880u) == 0u);
            assert(cm.payload[4] == 0x00fu || cm.payload[4] == 0x070u ||
                   cm.payload[4] == 0x700u || cm.payload[4] == 0x77fu);
            mons++;
        }
    }
    assert(groups == 3u && mons == 10u);

    // 7. SCMI PERF DESCRIBE_LEVELS message id + 66-word v4 response fits XferResult
    assert(x1e_cpufreq::kMsgDescLevels == 0x04u);
    memset(gPerf.txRegs, 0, sizeof(gPerf.txRegs));
    memset(gPerf.shmem, 0, sizeof(gPerf.shmem));
    auto *pshm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gPerf.shmem);
    pshm->channel_status = x1e_cpufreq::kChanFree;
    uint32_t req[2] = { 0u, 0u };
    uint16_t ptok = 7u;
    auto pr = x1e_cpufreq::scmiXfer(gPerf.txRegs, gPerf.shmem, x1e_cpufreq::kProtoPerf,
                                    x1e_cpufreq::kMsgDescLevels, req, 2u, ptok, mockPerfDelayUs);
    assert(pr.rc == 0);
    assert(pr.rxWords == 66u);
    assert((pr.rx[0] & 0xFFFu) == 13u && (pr.rx[0] >> 16) == 0u);
    for (uint32_t j = 0; j < 13u; ++j) {
        const uint32_t base = 1u + j * 5u;
        assert(pr.rx[base + 0u] == j);
        assert(pr.rx[base + 3u] == (j + 1u) * 100000u);
        assert(pr.rx[base + 4u] == j);
    }

    // 8. setGroupMinFreqKhz txCount/floorTxCount accounting + immediate short-circuit on -2/-3/-7
    {
        gMock.reset();
        x1e_memlat::State stFloor = {};
        uint16_t ftok = 10u;
        assert(x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, ftok, mockDelayUs, stFloor) == 0);
        assert(stFloor.txCount == 70u && stFloor.floorTxCount == 0u && stFloor.floorErrCount == 0u);

        int rcOk = x1e_memlat::setGroupMinFreqKhz(gMock.txRegs, gMock.shmem,
                                                  x1e_memlat::kHwDdr, 4u, 2092000u,
                                                  ftok, mockDelayUs, stFloor);
        assert(rcOk == 0);
        assert(stFloor.txCount == 74u && stFloor.floorTxCount == 4u && stFloor.floorErrCount == 0u);

        // Channel-busy (-2): short-circuits after 1st monitor
        auto noopDelay = [](uint32_t) {};
        auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gMock.shmem);
        shm->channel_status = 0u;
        size_t logBefore = gMock.log.size();
        int rcBusy = x1e_memlat::setGroupMinFreqKhz(gMock.txRegs, gMock.shmem,
                                                    x1e_memlat::kHwDdr, 4u, 3187000u,
                                                    ftok, noopDelay, stFloor);
        assert(rcBusy == -2);
        assert(gMock.log.size() == logBefore);
        assert(stFloor.txCount == 75u && stFloor.floorTxCount == 5u && stFloor.floorErrCount == 1u);

        // Response timeout (-3): short-circuits after 1st monitor
        shm->channel_status = x1e_cpufreq::kChanFree;
        int rcTmo = x1e_memlat::setGroupMinFreqKhz(gMock.txRegs, gMock.shmem,
                                                   x1e_memlat::kHwDdr, 4u, 3187000u,
                                                   ftok, noopDelay, stFloor);
        assert(rcTmo == -3);
        assert(stFloor.txCount == 76u && stFloor.floorTxCount == 6u && stFloor.floorErrCount == 2u);

        // Header/token mismatch (-7): short-circuits after 1st monitor
        shm->channel_status = x1e_cpufreq::kChanFree;
        auto mismatchDelay = [](uint32_t) {
            auto *s = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gMock.shmem);
            if (!(s->channel_status & x1e_cpufreq::kChanFree)) {
                s->msg_header ^= (1u << 18);
                s->msg_payload[0] = 0u;
                s->length = 8u;
                s->channel_status = x1e_cpufreq::kChanFree;
            }
        };
        int rcBadHdr = x1e_memlat::setGroupMinFreqKhz(gMock.txRegs, gMock.shmem,
                                                      x1e_memlat::kHwDdr, 4u, 3187000u,
                                                      ftok, mismatchDelay, stFloor);
        assert(rcBadHdr == -7);
        assert(stFloor.txCount == 77u && stFloor.floorTxCount == 7u && stFloor.floorErrCount == 3u);
    }

    // 9. scmiXfer response msg_header/token mismatch & oversized length > 0x200 return -7
    {
        auto *pshm2 = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gPerf.shmem);
        uint32_t req2[2] = { 0u, 0u };

        memset(gPerf.shmem, 0, sizeof(gPerf.shmem));
        pshm2->channel_status = x1e_cpufreq::kChanFree;
        auto corruptHdrDelay = [](uint32_t) {
            auto *s = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gPerf.shmem);
            if (!(s->channel_status & x1e_cpufreq::kChanFree)) {
                s->msg_header ^= (1u << 18);
                s->msg_payload[0] = 0u;
                s->length = 8u;
                s->channel_status = x1e_cpufreq::kChanFree;
            }
        };
        auto badHdr = x1e_cpufreq::scmiXfer(gPerf.txRegs, gPerf.shmem, x1e_cpufreq::kProtoPerf,
                                            x1e_cpufreq::kMsgLevelSet, req2, 2u, 42u, corruptHdrDelay);
        assert(badHdr.rc == -7);

        memset(gPerf.shmem, 0, sizeof(gPerf.shmem));
        pshm2->channel_status = x1e_cpufreq::kChanFree;
        auto badLenDelay = [](uint32_t) {
            auto *s = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gPerf.shmem);
            if (!(s->channel_status & x1e_cpufreq::kChanFree)) {
                s->msg_payload[0] = 0u;
                s->length = 0x204u;
                s->channel_status = x1e_cpufreq::kChanFree;
            }
        };
        auto badLen = x1e_cpufreq::scmiXfer(gPerf.txRegs, gPerf.shmem, x1e_cpufreq::kProtoPerf,
                                            x1e_cpufreq::kMsgLevelSet, req2, 2u, 43u, badLenDelay);
        assert(badLen.rc == -7);
    }

    // 10. TickReentryGuard: single-threaded + multi-threaded TSan stress
    {
        x1e_cpufreq::TickReentryGuard g{};
        assert(g.tryEnter());
        assert(!g.tryEnter());
        assert(g.repend == 1u);
        assert(g.leaveAndShouldRepend());
        assert(g.running == 0u && g.repend == 0u);
        assert(g.tryEnter());
        assert(!g.leaveAndShouldRepend());
        assert(g.running == 0u && g.repend == 0u);
    }
    testTickReentryGuardConcurrent();

    // 11. Opt-in dynamic MemlatFloorController state machine
    testMemlatFloorController();

    // 12. Per-cluster TSENS core/cpuss separation + independent GPU thermal ladder
    testTsensPerClusterAndGpuPolicy();

    printf("test_memlat: PASS (71 wire msgs, 12-core + 0x77f 10-core, DDR_QOS 1000kHz/3860MHz, setGroupMinFreqKhz short-circuit, SCMI -7, TickReentryGuard TSan, MemlatFloorController, ThermalPolicyState)\n");
    return 0;
}
