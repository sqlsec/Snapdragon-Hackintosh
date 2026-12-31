// SPDX-License-Identifier: MIT
// Clean-room Qualcomm X1E80100 (Hamoa) CPUCP SCMI Vendor Protocol (0x80) MEMLAT driver.
//
// Communicates with the CPUCP firmware over the existing SCMI mailbox/shmem channel
// (shared with X1ECpuFreq.h under gX1ECpuFreqLock) to configure and start the remote
// memory-latency governor for DDR, LLCC, and DDR_QOS domains.
//
// Protocol specification (verified against X1E80100 hardware & upstream Linux DT/ABI specs):
//   - SCMI Protocol ID: 0x80 (Qualcomm Generic Vendor Extension)
//   - Message IDs: 0x00=VERSION, 0x10=SET_PARAM, 0x11=GET_PARAM,
//                  0x12=START_ACTIVITY, 0x13=STOP_ACTIVITY
//   - Vendor header (16 B): { ext_id=0, algo_lo=0x4d4c4154, algo_hi=0x00004d45 ("MEMLAT"), param_id }
//   - Parameter IDs:
//       16=SET_MEM_GROUP, 17=SET_MONITOR, 18=SET_COMMON_EV_MAP, 19=SET_GRP_EV_MAP,
//       23=SET_IPM_CEIL, 25=SET_BE_STALL_FLOOR, 31=SET_SAMPLE_MS, 32=SET_FREQ_MAP,
//       33=SET_MIN_FREQ, 34=SET_MAX_FREQ, 35=GET_CUR_FREQ, 36=START_TIMER,
//       37=STOP_TIMER, 39=SET_LEGACY_FREQ_METHOD
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "X1ECpuFreq.h"
#if defined(KERNEL) && __has_include(<pexpert/pexpert.h>)
#include <pexpert/pexpert.h>
#endif

namespace x1e_memlat {

static constexpr uint8_t  kProtoQcomGeneric         = 0x80u;
static constexpr uint8_t  kMsgVersion               = 0x00u;
static constexpr uint8_t  kMsgSetParam              = 0x10u;
static constexpr uint8_t  kMsgGetParam              = 0x11u;
static constexpr uint8_t  kMsgStartActivity         = 0x12u;
static constexpr uint8_t  kMsgStopActivity          = 0x13u;

// "MEMLAT" encoded as 64-bit ASCII value 0x00004d454d4c4154ULL
static constexpr uint32_t kAlgoMemlatLow            = 0x4d4c4154u;
static constexpr uint32_t kAlgoMemlatHigh           = 0x00004d45u;

static constexpr uint32_t kParamSetMemGroup         = 16u;
static constexpr uint32_t kParamSetMonitor          = 17u;
static constexpr uint32_t kParamSetCommonEvMap      = 18u;
static constexpr uint32_t kParamSetGrpEvMap         = 19u;
static constexpr uint32_t kParamSetIpmCeil          = 23u;
static constexpr uint32_t kParamSetBeStallFloor     = 25u;
static constexpr uint32_t kParamSetSampleMs         = 31u;
static constexpr uint32_t kParamSetFreqMap          = 32u;
static constexpr uint32_t kParamSetMinFreq          = 33u;
static constexpr uint32_t kParamSetMaxFreq          = 34u;
static constexpr uint32_t kParamGetCurFreq          = 35u;
static constexpr uint32_t kParamStartTimer          = 36u;
static constexpr uint32_t kParamStopTimer           = 37u;
static constexpr uint32_t kParamSetLegacyFreqMethod = 39u;

static constexpr uint32_t kHwDdr                    = 0u;
static constexpr uint32_t kHwLlcc                   = 1u;
static constexpr uint32_t kHwDdrQosCompute          = 2u;
static constexpr uint32_t kHwInvalid                = 0xffu;

static constexpr uint32_t kAllCpuMask               = 0xfffu; // 12-core default (3 clusters x 4); X1P-64-100 passes 0x77fu
static constexpr uint32_t kMaxMapRows               = 10u;
static constexpr uint32_t kSampleMsDefault          = 4u;
static constexpr uint32_t kLegacyFreqMethodHamoa    = 1u;
static constexpr uint32_t kDdrMinKhz                = 200000u;
static constexpr uint32_t kDdrMaxKhz                = 4224000u;
static constexpr uint32_t kLlccMinKhz               = 300000u;
static constexpr uint32_t kLlccMaxKhz               = 1066000u;

// SKU frequency-map calibration constants:
// Upstream Hamoa tables top out at 3860 MHz (X1E-84-100). Lower-binned SKUs such as
// X1E-78-100 (3417 MHz) and X1P-64-100 (2976 MHz) never reach 3860 MHz, keeping
// DDR/LLCC below peak and DDR_QOS mathematically stuck at 0 unless calibrated.
static constexpr uint32_t kRefMaxCpuMhz             = 3860u;
static constexpr uint32_t kNoScaleMinCpuMhz         = 3800u;
static constexpr uint32_t kDefaultX1e78MaxCpuMhz    = 3417u;
static constexpr uint32_t kDefaultX1p64MaxCpuMhz    = 2976u;
static constexpr uint32_t kMinPlausibleMaxCpuMhz    = 1800u;
static constexpr uint16_t kLowAnchorCutoffMhz       = 1440u;

struct FreqMapRow {
    uint16_t cpuMhz;
    uint16_t memMhz;
};

struct MonitorSpec {
    const char *name;
    uint32_t ipmCeil;
    uint32_t beStallFloor;
    uint32_t mapLen;
    FreqMapRow map[kMaxMapRows];
};

struct GroupSpec {
    const char *name;
    uint32_t hwType;
    uint32_t minKhz;
    uint32_t maxKhz;
    uint32_t grpEv[3];
    uint32_t monCount;
    const MonitorSpec *monitors;
};

static constexpr uint32_t kHamoaCommonEv[5] = { 0x2u, 0x0u, 0x1u, 0xffu, 0x3u };

static constexpr MonitorSpec kHamoaDdrMonitors[4] = {
    { "mon_0", 20000000u, 1u, 6u, { {999, 547}, {1440, 768}, {1671, 1555}, {2189, 2092}, {2516, 3187}, {3860, 4224} } },
    { "mon_1", 20000000u, 1u, 6u, { {999, 547}, {1440, 768}, {1671, 1555}, {2189, 2092}, {2516, 3187}, {3860, 4224} } },
    { "mon_2", 20000000u, 1u, 6u, { {999, 547}, {1440, 768}, {1671, 1555}, {2189, 2092}, {2516, 3187}, {3860, 4224} } },
    { "mon_3", 0u,        0u, 4u, { {1440, 547}, {2189, 768}, {2516, 1555}, {3860, 2092} } },
};

static constexpr MonitorSpec kHamoaLlccMonitors[3] = {
    { "mon_0", 20000000u, 1u, 6u, { {999, 300}, {1440, 466}, {1671, 600}, {2189, 806}, {2516, 933}, {3860, 1066} } },
    { "mon_1", 20000000u, 1u, 6u, { {999, 300}, {1440, 466}, {1671, 600}, {2189, 806}, {2516, 933}, {3860, 1066} } },
    { "mon_2", 20000000u, 1u, 6u, { {999, 300}, {1440, 466}, {1671, 600}, {2189, 806}, {2516, 933}, {3860, 1066} } },
};

static constexpr MonitorSpec kHamoaDdrQosMonitors[3] = {
    // Reference 3860 MHz threshold (scaled downward by calibrateFreqMap on lower-binned SKUs).
    { "mon_0", 20000000u, 1u, 2u, { {2189, 0}, {3860, 1} } },
    { "mon_1", 20000000u, 1u, 2u, { {2189, 0}, {3860, 1} } },
    { "mon_2", 20000000u, 1u, 2u, { {2189, 0}, {3860, 1} } },
};

static constexpr GroupSpec kHamoaGroups[3] = {
    { "ddr",     kHwDdr,           kDdrMinKhz,  kDdrMaxKhz,  { 0x5u, 0xffu, 0xffu }, 4u, kHamoaDdrMonitors    },
    { "llcc",    kHwLlcc,          kLlccMinKhz, kLlccMaxKhz, { 0x5u, 0xffu, 0xffu }, 3u, kHamoaLlccMonitors   },
    // Hardware GET_CUR_FREQ reports DDR_QOS in kHz (1000 = 1 MHz * 1000); match maxKhz=1000u so min<=cur<=max.
    { "ddr-qos", kHwDdrQosCompute, 0u,          1000u,       { 0x5u, 0xffu, 0xffu }, 3u, kHamoaDdrQosMonitors },
};

struct State {
    uint32_t protoVer;
    int      verRc;
    int32_t  verScmiStatus;
    bool     configured;
    bool     running;
    uint32_t failedStep;
    uint32_t failedParam;
    int      lastRc;
    int32_t  lastScmiStatus;
    uint32_t txCount;
    uint32_t floorTxCount;
    uint32_t floorErrCount;
    uint32_t ddrKhz[4];
    uint32_t llccKhz[3];
    uint32_t qosVal[3];
    int      queryRc;
    uint32_t calibratedMaxCpuMhz;
    bool     skuScaleApplied;
};

static inline bool shouldUseSkuScaling(int32_t skuScaleOverride, uint32_t maxCpuMhz)
{
    if (skuScaleOverride >= 0)
        return skuScaleOverride != 0;
#if defined(KERNEL) && __has_include(<pexpert/pexpert.h>)
    (void)maxCpuMhz;
    uint32_t scaleArg = 1u;
    if (PE_parse_boot_argn("x1e-memlat-sku-scale", &scaleArg, sizeof(scaleArg)))
        return scaleArg != 0u;
    return true;
#else
    return maxCpuMhz > 0u;
#endif
}

// Calibrate a CPUCP MEMLAT cpuMhz -> memMhz table for SKUs whose physical top CPU
// frequency is below kNoScaleMinCpuMhz (3800 MHz). Preserves low-power rows (<= 1440 MHz)
// verbatim, maps mid/high anchors monotonically up to 90% of physical max CPU MHz (~3075 MHz
// on 3417 MHz SKU), and places DDR_QOS=1 at 80% of physical max CPU MHz (~2733 MHz) so mild
// thermal/LMh throttling does not lock DDR at 2092 MHz / qos=0.
// SKUs >= 3800 MHz or x1e-memlat-sku-scale=0 keep the 3860 MHz reference table unchanged.
static inline bool calibrateFreqMap(uint32_t hwType,
                                    const FreqMapRow *srcRows,
                                    uint32_t nrRows,
                                    uint32_t maxCpuMhz,
                                    bool skuScaleEnabled,
                                    FreqMapRow *outRows)
{
    if (!srcRows || !outRows)
        return false;
    if (nrRows > kMaxMapRows)
        nrRows = kMaxMapRows;

    if (!skuScaleEnabled || maxCpuMhz == 0u || maxCpuMhz >= kNoScaleMinCpuMhz) {
        for (uint32_t i = 0; i < nrRows; ++i)
            outRows[i] = srcRows[i];
        return false;
    }

    const uint32_t effMaxMhz = (maxCpuMhz < kMinPlausibleMaxCpuMhz)
                             ? kMinPlausibleMaxCpuMhz
                             : maxCpuMhz;
    const uint32_t topTargetMhz = (effMaxMhz * 90u) / 100u;
    const uint32_t qosTargetMhz = (effMaxMhz * 80u) / 100u;

    const uint32_t spanSrc = kRefMaxCpuMhz - kLowAnchorCutoffMhz;
    const uint32_t spanDst = (topTargetMhz > kLowAnchorCutoffMhz)
                           ? (topTargetMhz - kLowAnchorCutoffMhz)
                           : 1u;

    for (uint32_t i = 0; i < nrRows; ++i) {
        uint32_t cpuMhz = srcRows[i].cpuMhz;
        const uint16_t memMhz = srcRows[i].memMhz;

        if (hwType == kHwDdrQosCompute && memMhz >= 1u && cpuMhz >= kRefMaxCpuMhz) {
            cpuMhz = qosTargetMhz;
        } else if (cpuMhz > kLowAnchorCutoffMhz) {
            const uint32_t delta = (cpuMhz >= kRefMaxCpuMhz)
                                 ? spanSrc
                                 : (cpuMhz - kLowAnchorCutoffMhz);
            cpuMhz = kLowAnchorCutoffMhz +
                     static_cast<uint32_t>(
                         (static_cast<uint64_t>(delta) * spanDst + (spanSrc / 2u)) / spanSrc);
        }

        if (cpuMhz > 65535u)
            cpuMhz = 65535u;
        if (i > 0u && cpuMhz <= outRows[i - 1u].cpuMhz) {
            const uint32_t bumped = static_cast<uint32_t>(outRows[i - 1u].cpuMhz) + 1u;
            cpuMhz = (bumped <= 65535u) ? bumped : 65535u;
        }
        outRows[i].cpuMhz = static_cast<uint16_t>(cpuMhz);
        outRows[i].memMhz = memMhz;
    }
    return true;
}

// Query CPUCP SCMI Performance Protocol (0x13) domain 0 for this SKU's real max CPU MHz,
// falling back safely to 3417 MHz (12-core X1E-78-100) or 2976 MHz (10-core X1P-64-100).
// Marked noinline with scoped XferResult buffers to keep kernel stack frames well below 1024 B.
static inline __attribute__((noinline)) uint32_t probeMaxCpuMhz(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    uint32_t cpuMask)
{
    uint32_t perfVer = 0u;
    {
        auto rv = x1e_cpufreq::scmiXfer(txBase, shmemBase,
                                        x1e_cpufreq::kProtoPerf, x1e_cpufreq::kMsgVersion,
                                        nullptr, 0u, token++, delayUs);
        if (rv.rc == 0 && rv.rxWords >= 1u)
            perfVer = rv.rx[0];
    }

    uint32_t sustKhz = 0u;
    uint32_t sustLvl = 0u;
    {
        uint32_t dom0 = 0u;
        auto ra = x1e_cpufreq::scmiXfer(txBase, shmemBase,
                                        x1e_cpufreq::kProtoPerf, x1e_cpufreq::kMsgDomAttrs,
                                        &dom0, 1u, token++, delayUs);
        if (ra.rc == 0 && ra.rxWords >= 4u) {
            sustKhz = ra.rx[2];
            sustLvl = ra.rx[3];
        }
    }

    uint32_t maxIndKhz = 0u;
    uint32_t maxPerfVal = 0u;
    uint32_t idx = 0u;
    for (uint32_t page = 0; page < 32u; ++page) {
        uint32_t req[2] = { 0u, idx };
        auto rl = x1e_cpufreq::scmiXfer(txBase, shmemBase,
                                        x1e_cpufreq::kProtoPerf, x1e_cpufreq::kMsgDescLevels,
                                        req, 2u, token++, delayUs);
        if (rl.rc != 0 || rl.rxWords < 1u)
            break;
        const uint32_t numRet = rl.rx[0] & 0xFFFu;
        const uint32_t numRem = (rl.rx[0] >> 16) & 0xFFFFu;
        if (numRet == 0u)
            break;
        const uint32_t wordsPer = (rl.rxWords - 1u) / numRet;
        // SCMI PERF v4.0+ uses 5-word level entries even when a single page with >= 20 OPPs
        // is truncated to XferResult::rx[96] (wordsPer == 4). Prefer protocol version when
        // reported; otherwise detect v4 truncation at the 96-word ceiling.
        uint32_t stride = 3u;
        if (perfVer >= 0x00040000u) {
            stride = 5u;
        } else if (perfVer == 0u && (wordsPer >= 5u || (rl.rxWords == 96u && numRet >= 19u))) {
            stride = 5u;
        }
        const uint32_t fitEntries = (rl.rxWords - 1u) / stride;
        const uint32_t parsed = (numRet < fitEntries) ? numRet : fitEntries;
        if (parsed == 0u)
            break;
        for (uint32_t j = 0; j < parsed; ++j) {
            const uint32_t base = 1u + j * stride;
            if (rl.rx[base] > maxPerfVal)
                maxPerfVal = rl.rx[base];
            if (stride >= 5u) {
                const uint32_t ind = rl.rx[base + 3u];
                if (ind >= 1000000u && ind <= 6000000u && ind > maxIndKhz)
                    maxIndKhz = ind;
            }
        }
        idx += parsed;
        if (numRem == 0u && parsed == numRet)
            break;
    }

    uint32_t bestKhz = 0u;
    if (maxIndKhz >= 1000000u && maxIndKhz <= 6000000u && maxIndKhz > bestKhz)
        bestKhz = maxIndKhz;
    if (maxPerfVal >= 1000000u && maxPerfVal <= 6000000u && maxPerfVal > bestKhz)
        bestKhz = maxPerfVal;
    if (sustKhz >= 1000000u && sustKhz <= 6000000u) {
        if (sustKhz > bestKhz)
            bestKhz = sustKhz;
        if (sustLvl > 0u && maxPerfVal >= sustLvl &&
            static_cast<uint64_t>(maxPerfVal) <= static_cast<uint64_t>(sustLvl) * 2ULL) {
            const uint64_t scaledKhz =
                (static_cast<uint64_t>(maxPerfVal) * sustKhz) / sustLvl;
            if (scaledKhz >= 1800000ULL && scaledKhz <= 5000000ULL &&
                static_cast<uint32_t>(scaledKhz) > bestKhz)
                bestKhz = static_cast<uint32_t>(scaledKhz);
        }
    }
    if (bestKhz >= 1000000u && bestKhz <= 6000000u)
        return bestKhz / 1000u;
    return (cpuMask == 0x77fu) ? kDefaultX1p64MaxCpuMhz : kDefaultX1e78MaxCpuMhz;
}

static inline __attribute__((noinline)) x1e_cpufreq::XferResult vendorXfer(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint8_t msgId,
    uint32_t paramId,
    const uint32_t *payloadWords,
    uint32_t payloadCount,
    uint16_t &token,
    void (*delayUs)(uint32_t))
{
    uint32_t words[24];
    if (payloadCount > 20u) {
        x1e_cpufreq::XferResult bad = {};
        bad.rc = -1;
        return bad;
    }
    words[0] = 0u; // ext_id
    words[1] = kAlgoMemlatLow;
    words[2] = kAlgoMemlatHigh;
    words[3] = paramId;
    for (uint32_t i = 0; i < payloadCount; ++i)
        words[4u + i] = payloadWords[i];
    return x1e_cpufreq::scmiXfer(txBase, shmemBase, kProtoQcomGeneric, msgId,
                                 words, 4u + payloadCount, token++, delayUs);
}

static inline void packNodeMsg(uint32_t outWords[9], uint32_t cpuMask, uint32_t hwType,
                               uint32_t monType, uint32_t monIdx, const char *name)
{
    for (uint32_t i = 0; i < 9u; ++i) outWords[i] = 0u;
    outWords[0] = cpuMask;
    outWords[1] = hwType;
    outWords[2] = monType;
    outWords[3] = monIdx;
    if (name && name[0]) {
        uint8_t dst[20];
        for (uint32_t i = 0; i < 20u; ++i) dst[i] = 0u;
        for (uint32_t i = 0; i < 19u && name[i] != '\0'; ++i)
            dst[i] = static_cast<uint8_t>(name[i]);
        for (uint32_t w = 0; w < 5u; ++w) {
            outWords[4u + w] =
                static_cast<uint32_t>(dst[w * 4u + 0u]) |
                (static_cast<uint32_t>(dst[w * 4u + 1u]) << 8) |
                (static_cast<uint32_t>(dst[w * 4u + 2u]) << 16) |
                (static_cast<uint32_t>(dst[w * 4u + 3u]) << 24);
        }
    }
}

static inline void packFreqMapMsg(uint32_t outWords[13], uint32_t hwType, uint32_t monIdx,
                                  const FreqMapRow *rows, uint32_t nrRows)
{
    for (uint32_t i = 0; i < 13u; ++i) outWords[i] = 0u;
    if (nrRows > kMaxMapRows) nrRows = kMaxMapRows;
    outWords[0] = hwType;
    outWords[1] = monIdx;
    outWords[2] = nrRows;
    for (uint32_t i = 0; i < nrRows; ++i) {
        outWords[3u + i] = static_cast<uint32_t>(rows[i].cpuMhz) |
                           (static_cast<uint32_t>(rows[i].memMhz) << 16);
    }
}

static inline int probeVersion(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st)
{
    auto rv = x1e_cpufreq::scmiXfer(txBase, shmemBase, kProtoQcomGeneric, kMsgVersion,
                                    nullptr, 0u, token++, delayUs);
    st.verRc = rv.rc;
    st.verScmiStatus = rv.scmiStatus;
    st.protoVer = (rv.rc == 0 && rv.rxWords >= 1u) ? rv.rx[0] : 0u;
    return rv.rc;
}

static inline int queryCurFreq(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint32_t hwType,
    uint32_t monIdx,
    uint32_t &outVal,
    uint16_t &token,
    void (*delayUs)(uint32_t))
{
    uint32_t req[3] = { hwType, monIdx, 0u };
    auto r = vendorXfer(txBase, shmemBase, kMsgGetParam, kParamGetCurFreq,
                        req, 3u, token, delayUs);
    if (r.rc == 0 && r.rxWords >= 1u) {
        outVal = r.rx[0];
        return 0;
    }
    outVal = 0u;
    return (r.rc != 0) ? r.rc : -5;
}

static inline int queryAllCurFreqs(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st)
{
    int firstErr = 0;
    for (uint32_t m = 0; m < 4u; ++m) {
        int rc = queryCurFreq(txBase, shmemBase, kHwDdr, m, st.ddrKhz[m], token, delayUs);
        if (rc != 0 && firstErr == 0) firstErr = rc;
    }
    for (uint32_t m = 0; m < 3u; ++m) {
        int rc = queryCurFreq(txBase, shmemBase, kHwLlcc, m, st.llccKhz[m], token, delayUs);
        if (rc != 0 && firstErr == 0) firstErr = rc;
    }
    for (uint32_t m = 0; m < 3u; ++m) {
        int rc = queryCurFreq(txBase, shmemBase, kHwDdrQosCompute, m, st.qosVal[m], token, delayUs);
        if (rc != 0 && firstErr == 0) firstErr = rc;
    }
    st.queryRc = firstErr;
    return firstErr;
}

// CPUCP MEMLAT masks follow the 12-core physical layout: cluster d is bits [4d .. 4d+3],
// and fused-off cores simply stay 0 in the topology mask (X1P-64-100 4+3+3 -> 0x77fu).
// DDR mon_0..2, LLCC mon_0..2 and DDR_QOS mon_0..2 are per-cluster; DDR mon_3 is the passive all-core monitor.
static inline uint32_t monitorCpuMask(uint32_t hwType, uint32_t monIdx, uint32_t cpuMask)
{
    if (hwType == kHwDdr && monIdx == 3u)
        return cpuMask;
    return cpuMask & (0xfu << (4u * monIdx));
}

static inline int startHamoa(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st,
    uint32_t sampleMs = kSampleMsDefault,
    uint32_t cpuMask = kAllCpuMask,
    uint32_t maxCpuMhz = 0u,
    int32_t skuScaleOverride = -1)
{
    st.failedStep = 0u;
    st.failedParam = 0u;
    st.lastRc = 0;
    st.lastScmiStatus = 0;

    auto check = [&](uint32_t step, uint32_t param, const x1e_cpufreq::XferResult &r) -> bool {
        st.txCount++;
        st.lastRc = r.rc;
        st.lastScmiStatus = r.scmiStatus;
        if (r.rc != 0) {
            st.failedStep = step;
            st.failedParam = param;
            return false;
        }
        return true;
    };

    // Fast path: if CPUCP groups & monitors were already registered in this boot,
    // simply restart the remote timer (re-sending SET_MEM_GROUP returns SCMI -6 / IN_USE).
    if (st.configured) {
        if (!check(82u, kParamStartTimer,
                   vendorXfer(txBase, shmemBase, kMsgStartActivity, kParamStartTimer, nullptr, 0u, token, delayUs)))
            return st.lastRc;
        st.running = true;
        return 0;
    }

    st.txCount = 0u;
    st.floorTxCount = 0u;
    st.floorErrCount = 0u;
    st.calibratedMaxCpuMhz = 0u;
    st.skuScaleApplied = false;

    const bool skuScaleEn = shouldUseSkuScaling(skuScaleOverride, maxCpuMhz);
    uint32_t effMaxCpuMhz = maxCpuMhz;
    if (skuScaleEn && effMaxCpuMhz == 0u) {
        effMaxCpuMhz = probeMaxCpuMhz(txBase, shmemBase, token, delayUs, cpuMask);
    }
    if (skuScaleEn) {
        st.calibratedMaxCpuMhz = effMaxCpuMhz;
    }

    // 0. Probe protocol 0x80 version
    if (probeVersion(txBase, shmemBase, token, delayUs, st) != 0) {
        st.failedStep = 1u;
        st.lastRc = st.verRc;
        st.lastScmiStatus = st.verScmiStatus;
        return st.verRc;
    }

    // 1. Common PMU events (param 18, 28 bytes = 7 words)
    {
        uint32_t ev[7] = {
            5u, kHwInvalid,
            kHamoaCommonEv[0], kHamoaCommonEv[1], kHamoaCommonEv[2],
            kHamoaCommonEv[3], kHamoaCommonEv[4]
        };
        if (!check(2u, kParamSetCommonEvMap,
                   vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetCommonEvMap, ev, 7u, token, delayUs)))
            return st.lastRc;
    }

    // 2. Configure each memory group and its monitors
    for (uint32_t g = 0; g < 3u; ++g) {
        const GroupSpec &grp = kHamoaGroups[g];
        uint32_t stepBase = 10u + g * 20u;

        // 2a. Register memory group (param 16, 36 bytes = 9 words)
        uint32_t grpNode[9];
        packNodeMsg(grpNode, cpuMask, grp.hwType, 0u, 0u, nullptr);
        if (!check(stepBase + 1u, kParamSetMemGroup,
                   vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMemGroup, grpNode, 9u, token, delayUs)))
            return st.lastRc;

        // 2b. Group event map (param 19, 28 bytes = 7 words)
        uint32_t gev[7] = { 3u, grp.hwType, grp.grpEv[0], grp.grpEv[1], grp.grpEv[2], 0u, 0u };
        if (!check(stepBase + 2u, kParamSetGrpEvMap,
                   vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetGrpEvMap, gev, 7u, token, delayUs)))
            return st.lastRc;

        // 2c. Configure monitors for this group
        for (uint32_t m = 0; m < grp.monCount; ++m) {
            const MonitorSpec &mon = grp.monitors[m];
            uint32_t monType = (mon.ipmCeil == 0u) ? 1u : 0u;

            uint32_t monNode[9];
            packNodeMsg(monNode, monitorCpuMask(grp.hwType, m, cpuMask), grp.hwType, monType, m, mon.name);
            if (!check(stepBase + 3u + m, kParamSetMonitor,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMonitor, monNode, 9u, token, delayUs)))
                return st.lastRc;

            uint32_t ipmMsg[3] = { grp.hwType, m, mon.ipmCeil };
            if (!check(stepBase + 8u + m, kParamSetIpmCeil,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetIpmCeil, ipmMsg, 3u, token, delayUs)))
                return st.lastRc;

            uint32_t stallMsg[3] = { grp.hwType, m, mon.beStallFloor };
            if (!check(stepBase + 12u + m, kParamSetBeStallFloor,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetBeStallFloor, stallMsg, 3u, token, delayUs)))
                return st.lastRc;

            FreqMapRow mapRows[kMaxMapRows];
            if (calibrateFreqMap(grp.hwType, mon.map, mon.mapLen, effMaxCpuMhz, skuScaleEn, mapRows))
                st.skuScaleApplied = true;
            uint32_t fmap[13];
            packFreqMapMsg(fmap, grp.hwType, m, mapRows, mon.mapLen);
            if (!check(stepBase + 16u, kParamSetFreqMap,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetFreqMap, fmap, 13u, token, delayUs)))
                return st.lastRc;

            uint32_t minMsg[3] = { grp.hwType, m, grp.minKhz };
            if (!check(stepBase + 17u, kParamSetMinFreq,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMinFreq, minMsg, 3u, token, delayUs)))
                return st.lastRc;

            uint32_t maxMsg[3] = { grp.hwType, m, grp.maxKhz };
            if (!check(stepBase + 18u, kParamSetMaxFreq,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMaxFreq, maxMsg, 3u, token, delayUs)))
                return st.lastRc;
        }
    }

    // 3. Global sample period (param 31, 4 bytes = 1 word)
    uint32_t sms = (sampleMs >= 1u && sampleMs <= 100u) ? sampleMs : kSampleMsDefault;
    if (!check(80u, kParamSetSampleMs,
               vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetSampleMs, &sms, 1u, token, delayUs)))
        return st.lastRc;

    // 4. Legacy effective frequency calculation method (param 39, 4 bytes = 1 word)
    uint32_t legacy = kLegacyFreqMethodHamoa;
    if (!check(81u, kParamSetLegacyFreqMethod,
               vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetLegacyFreqMethod, &legacy, 1u, token, delayUs)))
        return st.lastRc;

    st.configured = true;

    // 5. Start remote CPUCP memlat timer (START_ACTIVITY, param 36, 0 bytes payload)
    if (!check(82u, kParamStartTimer,
               vendorXfer(txBase, shmemBase, kMsgStartActivity, kParamStartTimer, nullptr, 0u, token, delayUs)))
        return st.lastRc;

    st.running = true;
    return 0;
}

static inline int stopHamoa(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st)
{
    auto r = vendorXfer(txBase, shmemBase, kMsgStopActivity, kParamStopTimer,
                        nullptr, 0u, token, delayUs);
    st.lastRc = r.rc;
    st.lastScmiStatus = r.scmiStatus;
    if (r.rc == 0) {
        st.running = false;
    }
    return r.rc;
}

static inline int setGroupMinFreqKhz(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint32_t hwType,
    uint32_t monCount,
    uint32_t minKhz,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st)
{
    int firstErr = 0;
    for (uint32_t m = 0; m < monCount; ++m) {
        uint32_t req[3] = { hwType, m, minKhz };
        auto r = vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMinFreq,
                            req, 3u, token, delayUs);
        st.txCount++;
        st.floorTxCount++;
        st.lastRc = r.rc;
        st.lastScmiStatus = r.scmiStatus;
        if (r.rc != 0) {
            st.floorErrCount++;
            if (firstErr == 0)
                firstErr = r.rc;
            // Short-circuit immediately on transport busy/timeout/header-mismatch so a
            // stalled CPUCP channel never turns into a multi-monitor IODelay spin storm.
            if (r.rc == -2 || r.rc == -3 || r.rc == -7)
                break;
        }
    }
    return firstErr;
}

// ============================================================================
// Opt-in dynamic active-workload DDR/LLCC/QoS floor controller for CPUCP MEMLAT.
// Sets explicit SET_MIN_FREQ floors per tier (0=idle, 1=active, 2=burst) and
// emits SCMI updates ONLY on tier transitions (zero steady-state polling traffic).
// ============================================================================
struct MemlatFloorDecision {
    bool     needUpdate  = false;
    uint32_t ddrMinKhz   = 547000u;
    uint32_t llccMinKhz  = 300000u;
    uint32_t qosMinLevel = 0u;
    uint8_t  tier        = 0u; // 0=idle, 1=active, 2=burst
};

struct MemlatFloorController {
    static constexpr uint32_t kDdrIdleKhz      = 547000u;
    static constexpr uint32_t kDdrActiveKhz    = 2092000u;
    static constexpr uint32_t kDdrBurstKhz     = 3187000u;
    static constexpr uint32_t kLlccIdleKhz     = 300000u;
    static constexpr uint32_t kLlccActiveKhz   = 806000u;
    static constexpr uint32_t kLlccBurstKhz    = 1066000u;
    static constexpr uint32_t kDdrMaxKhz       = 4224000u;
    static constexpr uint32_t kLlccMaxKhz      = 1066000u;
    static constexpr uint32_t kQosIdleLevel    = 0u;
    static constexpr uint32_t kQosActiveLevel  = 1u;
    static constexpr uint32_t kQosBurstLevel   = 1u;
    static constexpr uint64_t kDownHoldNs      = 400000000ULL; // 400 ms hold per tier before stepping down
    static constexpr uint8_t  kBurstStreakMin  = 3u;           // 3 consecutive heavy ticks (~48 ms) filters blips
    static constexpr uint8_t  kActiveStreakMin = 2u;           // 2 consecutive non-UI moderate ticks before tier 1

    uint8_t  curTier         = 0u;
    uint8_t  burstStreak     = 0u;
    uint8_t  activeStreak    = 0u;
    uint32_t appliedDdrKhz   = 200000u;
    uint32_t appliedLlccKhz  = 300000u;
    uint32_t appliedQosLevel = 0u;
    uint64_t belowSinceNs    = 0ULL;
    bool     initialized     = false;

    void reset() { *this = MemlatFloorController{}; }

    void seed(uint8_t tier, uint32_t userDdrFloorKhz)
    {
        *this = MemlatFloorController{};
        initialized = true;
        curTier = (tier > 2u) ? 2u : tier;
        uint32_t ddr = ddrForTier(curTier);
        if (userDdrFloorKhz > ddr) ddr = userDdrFloorKhz;
        if (ddr > kDdrMaxKhz) ddr = kDdrMaxKhz;
        appliedDdrKhz = ddr;
        appliedLlccKhz = llccForTier(curTier);
        appliedQosLevel = qosForTier(curTier);
    }

    static uint8_t desiredTierForLoad(bool uiActive,
                                      bool inputBoost,
                                      bool animBoost,
                                      uint32_t peakMaxU,
                                      uint32_t totalBusyPct,
                                      uint8_t burstStreakVal = kBurstStreakMin,
                                      uint8_t activeStreakVal = kActiveStreakMin)
    {
        // Tier 2 (3187 MHz DDR / 1066 MHz LLCC) is reserved for genuine multi-core
        // saturation (>=300% total) or sustained heavy compute (>=85% single-core x3 ticks
        // or >=200% multi-core x2 ticks).
        if (totalBusyPct >= 300u ||
            (peakMaxU >= 85u && burstStreakVal >= kBurstStreakMin) ||
            (totalBusyPct >= 200u && burstStreakVal >= 2u))
            return 2u;
        // Tier 1 (2092 MHz DDR / 806 MHz LLCC) covers interactive 90 Hz UI/browsing
        // and sustained moderate load, while light idle daemons stay at Tier 0.
        if (((inputBoost || animBoost) && (peakMaxU >= 15u || totalBusyPct >= 35u)) ||
            (uiActive && (peakMaxU >= 25u || totalBusyPct >= 60u)) ||
            totalBusyPct >= 100u ||
            (peakMaxU >= 35u && activeStreakVal >= kActiveStreakMin))
            return 1u;
        return 0u;
    }

    static uint32_t ddrForTier(uint8_t tier)
    {
        if (tier >= 2u) return kDdrBurstKhz;
        if (tier == 1u) return kDdrActiveKhz;
        return kDdrIdleKhz;
    }

    static uint32_t llccForTier(uint8_t tier)
    {
        if (tier >= 2u) return kLlccBurstKhz;
        if (tier == 1u) return kLlccActiveKhz;
        return kLlccIdleKhz;
    }

    static uint32_t qosForTier(uint8_t tier)
    {
        if (tier >= 2u) return kQosBurstLevel;
        if (tier == 1u) return kQosActiveLevel;
        return kQosIdleLevel;
    }

    MemlatFloorDecision step(uint64_t nowNs,
                             bool autoEnabled,
                             uint32_t userDdrFloorKhz,
                             bool uiActive,
                             bool inputBoost,
                             bool animBoost,
                             uint32_t peakMaxU,
                             uint32_t totalBusyPct)
    {
        MemlatFloorDecision dec{};
        dec.tier = curTier;
        dec.ddrMinKhz = appliedDdrKhz;
        dec.llccMinKhz = appliedLlccKhz;
        dec.qosMinLevel = appliedQosLevel;
        if (!autoEnabled)
            return dec;

        if (peakMaxU >= 85u || totalBusyPct >= 200u) {
            if (burstStreak < 8u)
                burstStreak++;
        } else {
            burstStreak = 0u;
        }
        if (peakMaxU >= 35u || totalBusyPct >= 80u) {
            if (activeStreak < 8u)
                activeStreak++;
        } else {
            activeStreak = 0u;
        }

        const uint8_t wantTier = desiredTierForLoad(uiActive, inputBoost, animBoost,
                                                    peakMaxU, totalBusyPct,
                                                    burstStreak, activeStreak);
        uint8_t nextTier = curTier;
        if (!initialized) {
            nextTier = wantTier;
            belowSinceNs = 0ULL;
        } else if (wantTier > curTier) {
            nextTier = wantTier;
            belowSinceNs = 0ULL;
        } else if (wantTier < curTier) {
            if (belowSinceNs == 0ULL || nowNs < belowSinceNs) {
                belowSinceNs = nowNs;
            } else if ((nowNs - belowSinceNs) >= kDownHoldNs) {
                nextTier = curTier - 1u;
                belowSinceNs = (nextTier > wantTier) ? nowNs : 0ULL;
            }
        } else {
            belowSinceNs = 0ULL;
        }

        uint32_t wantDdr = ddrForTier(nextTier);
        if (userDdrFloorKhz > wantDdr)
            wantDdr = userDdrFloorKhz;
        if (wantDdr > kDdrMaxKhz)
            wantDdr = kDdrMaxKhz;
        const uint32_t wantLlcc = llccForTier(nextTier);
        const uint32_t wantQos = qosForTier(nextTier);

        if (!initialized || nextTier != curTier || wantDdr != appliedDdrKhz ||
            wantLlcc != appliedLlccKhz || wantQos != appliedQosLevel) {
            dec.needUpdate = true;
            curTier = nextTier;
            appliedDdrKhz = wantDdr;
            appliedLlccKhz = wantLlcc;
            appliedQosLevel = wantQos;
            initialized = true;
        }
        dec.tier = curTier;
        dec.ddrMinKhz = appliedDdrKhz;
        dec.llccMinKhz = appliedLlccKhz;
        dec.qosMinLevel = appliedQosLevel;
        return dec;
    }
};

} // namespace x1e_memlat
