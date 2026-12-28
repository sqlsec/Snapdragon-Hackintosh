// SPDX-License-Identifier: MIT
// YOGA 83ED (X1E-78-100) clean-room SCMI Performance protocol (0x13) response decoder
// and read-only candidate-table probe. No I/O, no allocation, no SET messages.
//
// Protocol specification: ARM SCMI Performance Protocol (0x13) message IDs and
// response layout, independently re-derived for the X1E CPUCP mailbox transport in
// X1ECpuFreq.h. This file validates every response field and never issues
// LIMITS_SET (0x05) or LEVEL_SET (0x07); it only builds a read-only candidate table
// so SET takeover can be reviewed separately after three-domain GET verification.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace x1e_perf {

static constexpr uint8_t  kProtoPerf            = 0x13u;

// SCMI Performance Protocol message IDs (specification only).
static constexpr uint8_t  kMsgVersion           = 0x00u;
static constexpr uint8_t  kMsgProtocolAttrs     = 0x01u;
static constexpr uint8_t  kMsgProtocolMsgAttrs  = 0x02u;
static constexpr uint8_t  kMsgDomainAttrs       = 0x03u;
static constexpr uint8_t  kMsgDescribeLevels    = 0x04u;
static constexpr uint8_t  kMsgLimitsSet         = 0x05u; // must never be sent by the probe
static constexpr uint8_t  kMsgLimitsGet         = 0x06u;
static constexpr uint8_t  kMsgLevelSet          = 0x07u; // must never be sent by the probe
static constexpr uint8_t  kMsgLevelGet          = 0x08u;

// DOMAIN_ATTRIBUTES bits (SCMI v3.2 / major 4).
static constexpr uint32_t kDomAttrCanSetLimits  = (1u << 31);
static constexpr uint32_t kDomAttrCanSetLevel   = (1u << 30);
static constexpr uint32_t kDomAttrFastChannel   = (1u << 27);
static constexpr uint32_t kDomAttrLevelIndexing = (1u << 25);

static constexpr uint32_t kMaxDomains           = 3u;  // X1E80100 has 3 CPU perf domains
static constexpr uint32_t kMaxLevels            = 32u;
static constexpr uint32_t kMaxDescribePages     = 16u;
static constexpr uint32_t kWirePayloadWords     = 64u; // shmem msg_payload[] words including status

static_assert(kMsgDescribeLevels == 0x04u, "DESCRIBE_LEVELS is 0x04, never LIMITS_SET 0x05");
static_assert(kMsgDescribeLevels != kMsgLimitsSet, "probe must not encode LIMITS_SET as enumeration");

enum class ProbeError : int32_t {
    kOk = 0,
    kTransport = -1,
    kWrongHeader = -2,
    kAlignment = -3,
    kLength = -4,
    kOverflow = -5,
    kStatus = -6,
    kUnsupportedVersion = -7,
    kShortAnswer = -8,
    kBadDomainCount = -9,
    kBadPageCount = -10,
    kNoProgress = -11,
    kTotalMismatch = -12,
    kCapacity = -13,
    kDuplicateKey = -14,
    kZeroDenominator = -15,
    kUnverifiableFreq = -16,
    kUnknownGet = -17,
    kProhibitedMessage = -18,
    kBadDomainAttrs = -19,
    kNoLevels = -20,
    kNonMonotonic = -21,
    kOutOfRange = -22,
};

static inline const char *errorName(ProbeError e)
{
    switch (e) {
        case ProbeError::kOk: return "ok";
        case ProbeError::kTransport: return "transport";
        case ProbeError::kWrongHeader: return "wrong-header";
        case ProbeError::kAlignment: return "misaligned-length";
        case ProbeError::kLength: return "bad-length";
        case ProbeError::kOverflow: return "rx-overflow";
        case ProbeError::kStatus: return "scmi-status";
        case ProbeError::kUnsupportedVersion: return "unsupported-version";
        case ProbeError::kShortAnswer: return "short-answer";
        case ProbeError::kBadDomainCount: return "bad-domain-count";
        case ProbeError::kBadPageCount: return "bad-page-count";
        case ProbeError::kNoProgress: return "no-progress";
        case ProbeError::kTotalMismatch: return "total-mismatch";
        case ProbeError::kCapacity: return "capacity";
        case ProbeError::kDuplicateKey: return "duplicate-key";
        case ProbeError::kZeroDenominator: return "zero-denominator";
        case ProbeError::kUnverifiableFreq: return "unverifiable-freq";
        case ProbeError::kUnknownGet: return "unknown-get";
        case ProbeError::kProhibitedMessage: return "prohibited-message";
        case ProbeError::kBadDomainAttrs: return "bad-domain-attrs";
        case ProbeError::kNoLevels: return "no-levels";
        case ProbeError::kNonMonotonic: return "non-monotonic";
        case ProbeError::kOutOfRange: return "out-of-range";
    }
    return "unknown";
}

// Raw firmware response handed to the decoder without any interpretation.
struct WireResponse {
    uint32_t header;
    uint32_t lengthBytes; // declared shmem length: 4-byte header + payload words
    uint32_t payload[kWirePayloadWords]; // [0] = SCMI status, [1..] = response words
    uint32_t payloadWords;
};

// One decoded response: status succeeded (0), declared length is aligned and
// within capacity, header matched, and `dataWords` words are owned in `data`.
// The data is copied out of the caller's wire buffer so a returned response
// never points at stack memory (ASan use-after-return safe).
struct DecodedResponse {
    ProbeError error;
    int32_t scmiStatus;
    uint32_t declaredBytes;
    uint32_t dataWords;
    uint32_t data[kWirePayloadWords];
};

static inline uint32_t makeHeader(uint8_t msgId, uint16_t token)
{
    return (static_cast<uint32_t>(msgId) & 0xFFu) |
           ((static_cast<uint32_t>(kProtoPerf) & 0xFFu) << 10) |
           ((static_cast<uint32_t>(token) & 0x3FFu) << 18);
}

// Decode and validate one wire response against the request we sent. Overflow
// (declared payload larger than the receiver capacity) is an explicit error,
// never a silent truncation.
static inline DecodedResponse decodeResponse(const WireResponse &r, uint8_t expectMsg,
                                             uint16_t expectToken)
{
    DecodedResponse d = {};
    d.error = ProbeError::kOk;

    const uint32_t h = r.header;
    const uint8_t msg = static_cast<uint8_t>(h & 0xFFu);
    const uint8_t type = static_cast<uint8_t>((h >> 8) & 0x3u);
    const uint8_t proto = static_cast<uint8_t>((h >> 10) & 0xFFu);
    const uint16_t token = static_cast<uint16_t>((h >> 18) & 0x3FFu);
    if (proto != kProtoPerf || msg != expectMsg || type != 0u || token != expectToken) {
        d.error = ProbeError::kWrongHeader;
        return d;
    }

    if ((r.lengthBytes & 3u) != 0u) {
        d.error = ProbeError::kAlignment;
        return d;
    }
    if (r.lengthBytes < 8u) {
        d.error = ProbeError::kLength;
        return d;
    }
    const uint64_t maxBytes = 4ULL + static_cast<uint64_t>(kWirePayloadWords) * 4ULL;
    if (static_cast<uint64_t>(r.lengthBytes) > maxBytes) {
        d.error = ProbeError::kOverflow;
        return d;
    }
    const uint32_t dataWords = (r.lengthBytes - 8u) / 4u;
    if (dataWords > kWirePayloadWords - 1u) {
        d.error = ProbeError::kOverflow;
        return d;
    }
    if (r.payloadWords < dataWords + 1u) {
        d.error = ProbeError::kShortAnswer;
        return d;
    }
    d.declaredBytes = r.lengthBytes;
    d.dataWords = dataWords;
    d.scmiStatus = static_cast<int32_t>(r.payload[0]);
    if (d.scmiStatus != 0) {
        d.error = ProbeError::kStatus;
        return d;
    }
    for (uint32_t i = 0; i < dataWords; ++i)
        d.data[i] = r.payload[1u + i];
    return d;
}

struct LevelEntry {
    uint32_t rawPerf;       // e[0]: performance value (raw)
    uint32_t wireKey;       // what LEVEL_SET/GET uses (returned index in indexing mode, else perf)
    uint32_t returnedIndex; // e[4] for major 4, else rawPerf
    uint32_t khz;           // validated frequency in kHz (direct e[3] or sustained ratio)
    uint32_t latencyUs;     // e[2] low 16 bits
    uint32_t powerCost;     // e[1]
    uint32_t policyRank;    // sort order slowest first (separate from wire key and page index)
};

struct Domain {
    uint32_t domain;
    bool valid;
    bool canSet;
    bool indexing;
    uint32_t attributes;
    uint32_t rateLimitUs;
    uint32_t sustainedKhz;
    uint32_t sustainedLevel;
    uint32_t sustainedIndex;
    int32_t currentKey;
    int32_t currentIndex;
    uint32_t currentKhz;
    int32_t currentRc;
    char name[17];
    uint32_t count;
    uint32_t expectedTotal;
    LevelEntry levels[kMaxLevels];
};

struct CandidateTable {
    bool valid;
    bool readOnly;
    uint32_t versionRaw;
    uint32_t versionMajor;
    uint32_t versionMinor;
    uint32_t domainCount;         // verified domains kept (first kMaxDomains)
    uint32_t reportedDomainCount; // firmware PROTOCOL_ATTRS domain count (may exceed kMaxDomains)
    ProbeError error;
    uint32_t errorDomain;
    uint8_t errorMessage;
    int32_t scmiStatus;
    Domain domains[kMaxDomains];
};

static inline uint32_t versionMajor(uint32_t v) { return (v >> 16) & 0xFFFFu; }
static inline uint32_t versionMinor(uint32_t v) { return v & 0xFFFFu; }

// Protocol major 4 (SCMI v3.2) entries are 5 words; older supported major 3 entries
// are 3 words. Any other major is rejected rather than guessed.
static inline bool supportedVersion(uint32_t versionRaw, uint32_t *outStride)
{
    const uint32_t major = versionMajor(versionRaw);
    if (major == 4u) {
        if (outStride) *outStride = 5u;
        return true;
    }
    if (major == 3u) {
        if (outStride) *outStride = 3u;
        return true;
    }
    return false;
}

static inline bool isReadOnlyProbeMessage(uint8_t msgId)
{
    switch (msgId) {
        case kMsgVersion:
        case kMsgProtocolAttrs:
        case kMsgDomainAttrs:
        case kMsgDescribeLevels:
        case kMsgLevelGet:
            return true;
        default:
            // LIMITS_SET (0x05), LEVEL_SET (0x07), notifications and fast-channel
            // queries are deliberately excluded from the diagnostic probe.
            return false;
    }
}

struct ExchangeResponse {
    int32_t rc; // transport result: 0 = response captured, nonzero = transport failure
    WireResponse wire;
};

// The test/kext supplies the bounded SCMI exchange; it must be serialized by the
// caller's CPUCP lock and must never be called concurrently for the same token.
typedef int32_t (*ExchangeFn)(void *ctx, uint8_t msgId, const uint32_t *in,
                              uint32_t inWords, uint16_t token, WireResponse *out);

static inline int32_t probeExchange(ExchangeFn fn, void *ctx, uint16_t &token,
                                    uint8_t msgId, const uint32_t *in, uint32_t inWords,
                                    DecodedResponse *out, int32_t *outTransportRc)
{
    WireResponse wire = {};
    const uint16_t tok = token;
    token = static_cast<uint16_t>((token + 1u) & 0x3FFu);
    if (!isReadOnlyProbeMessage(msgId)) {
        if (out) {
            *out = {};
            out->error = ProbeError::kProhibitedMessage;
        }
        return static_cast<int32_t>(ProbeError::kProhibitedMessage);
    }
    const int32_t trc = fn ? fn(ctx, msgId, in, inWords, tok, &wire) : -1;
    if (outTransportRc) *outTransportRc = trc;
    if (trc != 0) {
        if (out) {
            *out = {};
            out->error = ProbeError::kTransport;
        }
        return static_cast<int32_t>(ProbeError::kTransport);
    }
    DecodedResponse d = decodeResponse(wire, msgId, tok);
    if (out) *out = d;
    if (d.error != ProbeError::kOk)
        return static_cast<int32_t>(d.error);
    return 0;
}

struct DomainAttrsDecoded {
    uint32_t attributes;
    uint32_t rateLimitUs;
    uint32_t sustainedKhz;
    uint32_t sustainedLevel;
    bool canSet;
    bool indexing;
    char name[17];
};

static inline int32_t decodeDomainAttrs(uint32_t versionRaw, const DecodedResponse &d,
                                        DomainAttrsDecoded *out)
{
    if (!out || d.error != ProbeError::kOk || d.dataWords < 4u)
        return static_cast<int32_t>(ProbeError::kBadDomainAttrs);
    out->attributes = d.data[0];
    out->rateLimitUs = d.data[1] & 0xFFFFFu;
    out->sustainedKhz = d.data[2];
    out->sustainedLevel = d.data[3];
    out->canSet = (out->attributes & kDomAttrCanSetLevel) != 0u;
    out->indexing = versionMajor(versionRaw) >= 4u &&
                    (out->attributes & kDomAttrLevelIndexing) != 0u;
    for (uint32_t i = 0; i < 16u; ++i) out->name[i] = '\0';
    if (d.dataWords >= 8u) {
        for (uint32_t i = 0; i < 16u; ++i)
            out->name[i] = static_cast<char>((d.data[4u + i / 4u] >> (8u * (i % 4u))) & 0xFFu);
    }
    out->name[16] = '\0';
    return 0;
}

// Validate the sustained-ratio conversion used by older (3-word) level entries.
static inline bool convertViaSustained(uint32_t rawPerf, uint32_t sustainedKhz,
                                       uint32_t sustainedLevel, uint32_t *outKhz,
                                       ProbeError *outErr)
{
    if (sustainedLevel == 0u) {
        if (outErr) *outErr = ProbeError::kZeroDenominator;
        return false;
    }
    if (sustainedKhz == 0u) {
        if (outErr) *outErr = ProbeError::kUnverifiableFreq;
        return false;
    }
    const uint64_t num = static_cast<uint64_t>(rawPerf) * sustainedKhz;
    const uint32_t khz = static_cast<uint32_t>(num / sustainedLevel);
    if (khz == 0u || khz > 10000000u) {
        if (outErr) *outErr = ProbeError::kUnverifiableFreq;
        return false;
    }
    // Round-trip floor check: conversion must be lossless at this level granularity.
    const uint64_t back = static_cast<uint64_t>(khz) * sustainedLevel;
    if (back > num || (num - back) >= sustainedLevel) {
        if (outErr) *outErr = ProbeError::kUnverifiableFreq;
        return false;
    }
    if (outKhz) *outKhz = khz;
    return true;
}

struct DescribePageState {
    bool started;
    uint32_t nextIndex;
    uint32_t totalSeen;
    uint32_t expectedTotal;
    uint32_t remaining;
    uint32_t pages;
};

// Decode one DESCRIBE_LEVELS page into the domain. Returned count and remaining
// count are validated separately, with page progress, capacity and total checks.
static inline int32_t parseDescribeLevels(Domain &dom, uint32_t versionRaw,
                                          const DecodedResponse &d,
                                          DescribePageState &ps, uint32_t requestIndex)
{
    if (d.error != ProbeError::kOk)
        return static_cast<int32_t>(d.error);
    if (d.dataWords < 1u)
        return static_cast<int32_t>(ProbeError::kShortAnswer);

    uint32_t stride = 0u;
    if (!supportedVersion(versionRaw, &stride))
        return static_cast<int32_t>(ProbeError::kUnsupportedVersion);

    const uint32_t returned = d.data[0] & 0xFFFu;
    const uint32_t remaining = (d.data[0] >> 16) & 0xFFFFu;

    if (returned == 0u)
        return static_cast<int32_t>(ProbeError::kNoProgress);
    const uint32_t availableEntries = (d.dataWords - 1u) / stride;
    if (returned > availableEntries)
        return static_cast<int32_t>(ProbeError::kBadPageCount);
    if (1u + returned * stride > d.dataWords)
        return static_cast<int32_t>(ProbeError::kBadPageCount);

    if (!ps.started) {
        if (requestIndex != 0u || ps.totalSeen != 0u)
            return static_cast<int32_t>(ProbeError::kTotalMismatch);
        ps.expectedTotal = returned + remaining;
        if (ps.expectedTotal == 0u || ps.expectedTotal > kMaxLevels)
            return static_cast<int32_t>(ProbeError::kCapacity);
        ps.started = true;
    } else {
        if (requestIndex != ps.totalSeen)
            return static_cast<int32_t>(ProbeError::kTotalMismatch);
        if (ps.totalSeen + returned + remaining != ps.expectedTotal)
            return static_cast<int32_t>(ProbeError::kTotalMismatch);
    }
    if (ps.totalSeen + returned > kMaxLevels)
        return static_cast<int32_t>(ProbeError::kCapacity);
    if (++ps.pages > kMaxDescribePages)
        return static_cast<int32_t>(ProbeError::kNoProgress);

    const bool v4 = versionMajor(versionRaw) >= 4u;
    for (uint32_t i = 0; i < returned; ++i) {
        const uint32_t *e = d.data + 1u + i * stride;
        LevelEntry l = {};
        l.rawPerf = e[0];
        l.powerCost = e[1];
        l.latencyUs = e[2] & 0xFFFFu;
        l.returnedIndex = v4 ? e[4] : e[0];
        l.wireKey = dom.indexing ? l.returnedIndex : l.rawPerf;

        bool haveKhz = false;
        if (v4 && stride == 5u && e[3] != 0u && e[3] <= 10000000u) {
            l.khz = e[3];
            haveKhz = true;
        }
        if (!haveKhz) {
            ProbeError ce = ProbeError::kOk;
            if (!convertViaSustained(l.rawPerf, dom.sustainedKhz, dom.sustainedLevel,
                                     &l.khz, &ce))
                return static_cast<int32_t>(ce);
        }
        for (uint32_t k = 0; k < dom.count; ++k) {
            if (dom.levels[k].wireKey == l.wireKey)
                return static_cast<int32_t>(ProbeError::kDuplicateKey);
        }
        l.policyRank = dom.count;
        dom.levels[dom.count++] = l;
    }
    ps.totalSeen += returned;
    ps.nextIndex = ps.totalSeen;
    ps.remaining = remaining;
    return 0;
}

// Sort slowest-first by kHz (policy order), separate from wire key and page order.
static inline void finalizeDomainLevels(Domain &dom)
{
    for (uint32_t i = 1u; i < dom.count; ++i) {
        LevelEntry key = dom.levels[i];
        uint32_t j = i;
        while (j > 0u && dom.levels[j - 1u].khz > key.khz) {
            dom.levels[j] = dom.levels[j - 1u];
            --j;
        }
        dom.levels[j] = key;
    }
    for (uint32_t i = 0; i < dom.count; ++i)
        dom.levels[i].policyRank = i;

    dom.sustainedIndex = dom.count ? (dom.count - 1u) : 0u;
    if (dom.sustainedKhz > 0u && dom.count > 0u) {
        dom.sustainedIndex = 0u;
        for (uint32_t i = 0; i < dom.count; ++i) {
            if (dom.levels[i].khz <= dom.sustainedKhz)
                dom.sustainedIndex = i;
        }
    }
}

static inline int findLevelByKey(const Domain &dom, uint32_t key)
{
    for (uint32_t i = 0; i < dom.count; ++i) {
        if (dom.levels[i].wireKey == key)
            return static_cast<int>(i);
    }
    return -1;
}

// Frequency ceiling selection: largest policy level whose kHz is <= capKhz.
// Cap is rounded down to the available frequency; when cap is below the slowest
// level, the slowest level is returned and *clampedLow is set.
static inline int selectLevelAtOrBelow(const Domain &dom, uint32_t capKhz, bool *clampedLow)
{
    if (clampedLow) *clampedLow = false;
    if (dom.count == 0u) return -1;
    int best = -1;
    for (uint32_t i = 0; i < dom.count; ++i) {
        if (dom.levels[i].khz <= capKhz)
            best = static_cast<int>(i);
        else
            break;
    }
    if (best < 0) {
        if (clampedLow) *clampedLow = true;
        return 0;
    }
    return best;
}

// Complete read-only probe: VERSION, PROTOCOL_ATTRS, per-domain DOMAIN_ATTRS,
// paged DESCRIBE_LEVELS and LEVEL_GET. Message whitelist is enforced in
// probeExchange; SET/LIMITS_SET are never sent.
static inline int32_t readOnlyProbe(ExchangeFn fn, void *ctx, uint16_t startToken,
                                    CandidateTable &table)
{
    table = {};
    table.readOnly = true;
    table.error = ProbeError::kOk;
    uint16_t token = startToken & 0x3FFu;
    int32_t trc = 0;

    auto fail = [&](ProbeError e, uint32_t domain, uint8_t msg, int32_t status) -> int32_t {
        table.valid = false;
        table.error = e;
        table.errorDomain = domain;
        table.errorMessage = msg;
        table.scmiStatus = status;
        // Never leave a partially parsed table visible to a caller.
        for (uint32_t i = 0; i < kMaxDomains; ++i)
            table.domains[i] = Domain{};
        return static_cast<int32_t>(e);
    };

    // 1. VERSION
    {
        DecodedResponse d;
        int32_t rc = probeExchange(fn, ctx, token, kMsgVersion, nullptr, 0u, &d, &trc);
        if (rc != 0) return fail(d.error == ProbeError::kOk ? ProbeError::kTransport : d.error, 0u, kMsgVersion, trc);
        if (d.dataWords < 1u)
            return fail(ProbeError::kShortAnswer, 0u, kMsgVersion, d.scmiStatus);
        table.versionRaw = d.data[0];
        table.versionMajor = versionMajor(table.versionRaw);
        table.versionMinor = versionMinor(table.versionRaw);
        if (!supportedVersion(table.versionRaw, nullptr))
            return fail(ProbeError::kUnsupportedVersion, 0u, kMsgVersion, d.scmiStatus);
    }

    // 2. PROTOCOL_ATTRS (domain count)
    {
        DecodedResponse d;
        int32_t rc = probeExchange(fn, ctx, token, kMsgProtocolAttrs, nullptr, 0u, &d, &trc);
        if (rc != 0) return fail(d.error == ProbeError::kOk ? ProbeError::kTransport : d.error, 0u, kMsgProtocolAttrs, trc);
        if (d.dataWords < 1u)
            return fail(ProbeError::kShortAnswer, 0u, kMsgProtocolAttrs, d.scmiStatus);
        const uint32_t reported = d.data[0] & 0xFFFFu;
        table.reportedDomainCount = reported;
        if (reported == 0u)
            return fail(ProbeError::kBadDomainCount, 0u, kMsgProtocolAttrs, d.scmiStatus);
        // Real firmware may advertise more than the three X1E CPU domains this
        // probe understands; verify only the first three domains individually.
        table.domainCount = (reported > kMaxDomains) ? kMaxDomains : reported;
    }

    for (uint32_t dom = 0; dom < table.domainCount; ++dom) {
        Domain &cd = table.domains[dom];
        cd = {};
        cd.domain = dom;
        cd.currentKey = -1;
        cd.currentIndex = -1;
        cd.currentKhz = 0u;
        cd.currentRc = -1;

        // DOMAIN_ATTRS
        {
            const uint32_t in[1] = { dom };
            DecodedResponse d;
            int32_t rc = probeExchange(fn, ctx, token, kMsgDomainAttrs, in, 1u, &d, &trc);
            if (rc != 0) return fail(d.error == ProbeError::kOk ? ProbeError::kTransport : d.error, dom, kMsgDomainAttrs, trc);
            DomainAttrsDecoded a = {};
            if (decodeDomainAttrs(table.versionRaw, d, &a) != 0)
                return fail(ProbeError::kBadDomainAttrs, dom, kMsgDomainAttrs, d.scmiStatus);
            cd.attributes = a.attributes;
            cd.rateLimitUs = a.rateLimitUs;
            cd.sustainedKhz = a.sustainedKhz;
            cd.sustainedLevel = a.sustainedLevel;
            cd.canSet = a.canSet;
            cd.indexing = a.indexing;
            for (uint32_t i = 0; i < sizeof(cd.name); ++i) cd.name[i] = a.name[i];
        }

        // DESCRIBE_LEVELS paging
        DescribePageState ps = {};
        for (;;) {
            const uint32_t in[2] = { dom, ps.nextIndex };
            DecodedResponse d;
            int32_t rc = probeExchange(fn, ctx, token, kMsgDescribeLevels, in, 2u, &d, &trc);
            if (rc != 0) return fail(d.error == ProbeError::kOk ? ProbeError::kTransport : d.error, dom, kMsgDescribeLevels, trc);
            const int32_t prc = parseDescribeLevels(cd, table.versionRaw, d, ps, in[1]);
            if (prc != 0)
                return fail(static_cast<ProbeError>(prc), dom, kMsgDescribeLevels, d.scmiStatus);
            if (ps.remaining == 0u && ps.totalSeen >= ps.expectedTotal)
                break;
            if (ps.remaining == 0u && ps.totalSeen != ps.expectedTotal)
                return fail(ProbeError::kTotalMismatch, dom, kMsgDescribeLevels, d.scmiStatus);
        }
        cd.expectedTotal = ps.expectedTotal;
        if (cd.count == 0u || cd.count != cd.expectedTotal)
            return fail(cd.count == 0u ? ProbeError::kNoLevels : ProbeError::kTotalMismatch,
                        dom, kMsgDescribeLevels, 0);
        finalizeDomainLevels(cd);
        for (uint32_t i = 1u; i < cd.count; ++i) {
            if (cd.levels[i].khz < cd.levels[i - 1u].khz)
                return fail(ProbeError::kNonMonotonic, dom, kMsgDescribeLevels, 0);
        }

        // LEVEL_GET: map current firmware key back into the candidate table.
        {
            const uint32_t in[1] = { dom };
            DecodedResponse d;
            int32_t rc = probeExchange(fn, ctx, token, kMsgLevelGet, in, 1u, &d, &trc);
            cd.currentRc = rc;
            if (rc != 0) return fail(d.error == ProbeError::kOk ? ProbeError::kTransport : d.error, dom, kMsgLevelGet, trc);
            if (d.dataWords < 1u)
                return fail(ProbeError::kShortAnswer, dom, kMsgLevelGet, d.scmiStatus);
            cd.currentKey = static_cast<int32_t>(d.data[0]);
            const int idx = findLevelByKey(cd, d.data[0]);
            if (idx < 0)
                return fail(ProbeError::kUnknownGet, dom, kMsgLevelGet, d.scmiStatus);
            cd.currentIndex = idx;
            cd.currentKhz = cd.levels[idx].khz;
            cd.valid = true;
        }
    }

    table.valid = true;
    table.error = ProbeError::kOk;
    return 0;
}

} // namespace x1e_perf
