// SPDX-License-Identifier: MIT
// Host ASan/UBSan test for R1a: SCMI Perf protocol decoder and read-only candidate
// table probe. Verifies three-domain heterogeneous tables, paging, non-contiguous
// keys, malformed/short/overflow/bad-token replies, zero progress, timeout, write
// rejection, reversible GET mapping and frequency cap round-down. The probe message
// whitelist asserts that LIMITS_SET (0x05) and LEVEL_SET (0x07) are never sent.
#include "X1EPerfProtocol.h"
#include "X1ECpuFreq.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

namespace {

using x1e_perf::WireResponse;

struct MockEntry {
    uint32_t perf;
    uint32_t power;
    uint32_t latency;
    uint32_t khzField; // v4 e[3], 0 = use sustained ratio
    uint32_t keyField; // v4 e[4]
};

struct MockDomain {
    bool indexing = false;
    uint32_t attributes = 0;
    uint32_t rateLimitUs = 0;
    uint32_t sustainedKhz = 0;
    uint32_t sustainedLevel = 0;
    uint32_t currentKey = 0;
    uint32_t pageSize = 0; // 0 = all entries in one page
    std::vector<MockEntry> entries;
    // fault injection
    bool duplicateKey = false;
    bool unknownGet = false;
    bool tooManyReturned = false;
    bool shortPage = false;
    bool zeroProgress = false;
    bool totalMismatch = false;
    bool shortGet = false;
    bool statusError = false;
    bool overflowLen = false;
    bool misalignLen = false;
    bool badToken = false;
    bool timeout = false;
    bool injectWriteReject = false;
};

struct MockPerf {
    uint32_t version = 0x40000u;
    uint32_t domainCount = 3;
    uint32_t reportDomains = 3;
    MockDomain domains[3];
    std::vector<uint8_t> log;
    bool sawWriteMessage = false;
    uint32_t calls = 0;
};

static MockPerf gMock;

static void setReply(WireResponse *out, uint8_t msgId, uint16_t token, uint32_t status,
                     uint32_t lenPayloadWords)
{
    out->header = x1e_perf::makeHeader(msgId, token);
    out->payload[0] = status;
    out->payloadWords = lenPayloadWords;
    out->lengthBytes = 4u + lenPayloadWords * 4u;
}

static void putData(WireResponse *out, uint32_t i, uint32_t v)
{
    out->payload[1u + i] = v;
}

static int32_t mockExchange(void *ctx, uint8_t msgId, const uint32_t *in, uint32_t inWords,
                            uint16_t token, WireResponse *out)
{
    auto *m = static_cast<MockPerf *>(ctx);
    m->calls++;
    m->log.push_back(msgId);
    if (msgId == x1e_perf::kMsgLimitsSet || msgId == x1e_perf::kMsgLevelSet)
        m->sawWriteMessage = true;
    if (!x1e_perf::isReadOnlyProbeMessage(msgId))
        return -77;

    memset(out, 0, sizeof(*out));
    const uint8_t replyMsg = msgId;
    if (msgId == x1e_perf::kMsgVersion) {
        if (m->domains[0].timeout) return -3;
        // VERSION has no domain; use domain 0 faults only for version-specific tests.
        uint32_t status = 0;
        setReply(out, replyMsg, (m->version == 0x99990000u) ? (uint16_t)(token + 1u) : token, status, 2u);
        putData(out, 0, m->version);
        return 0;
    }
    if (msgId == x1e_perf::kMsgProtocolAttrs) {
        setReply(out, replyMsg, token, 0u, 2u);
        putData(out, 0, m->reportDomains);
        return 0;
    }
    if (inWords < 1u || in[0] >= 3u) return -2;
    MockDomain &d = m->domains[in[0]];
    if (d.statusError) {
        setReply(out, replyMsg, token, static_cast<uint32_t>(-2), 1u);
        return 0;
    }
    if (d.timeout) return -3;
    if (d.badToken) {
        setReply(out, replyMsg, static_cast<uint16_t>(token + 1u), 0u, 2u);
        return 0;
    }
    if (msgId == x1e_perf::kMsgDomainAttrs) {
        setReply(out, replyMsg, token, 0u, 5u); // status + 4 data words
        putData(out, 0, d.attributes);
        putData(out, 1, d.rateLimitUs);
        putData(out, 2, d.sustainedKhz);
        putData(out, 3, d.sustainedLevel);
        return 0;
    }
    if (msgId == x1e_perf::kMsgDescribeLevels) {
        if (inWords < 2u) return -2;
        const uint32_t start = in[1];
        const uint32_t stride = x1e_perf::versionMajor(m->version) >= 4u ? 5u : 3u;
        const uint32_t total = static_cast<uint32_t>(d.entries.size());
        uint32_t page = d.pageSize ? d.pageSize : total;
        if (d.tooManyReturned) page = total + 2u;
        if (start >= total && !(d.zeroProgress && start == 0u)) {
            // Past the end: malformed empty page.
            setReply(out, replyMsg, token, 0u, 1u);
            putData(out, 0, 0u);
            return 0;
        }
        uint32_t returned = 0;
        uint32_t remaining = 0;
        if (d.zeroProgress && start == 0u) {
            returned = 0;
            remaining = total;
        } else {
            returned = (start + page <= total) ? page : (total - start);
            remaining = total - (start + returned);
            if (d.totalMismatch && start > 0u) remaining += 1u;
        }
        if (returned > 64u / stride) returned = 64u / stride;
        uint32_t words = 1u + returned * stride;
        if (d.shortPage && returned > 0u)
            words = 1u + (returned - 1u) * stride;
        setReply(out, replyMsg, token, 0u, 1u + words);
        uint32_t countReturned = returned + (d.tooManyReturned ? 1u : 0u);
        putData(out, 0, (remaining << 16) | (countReturned & 0xFFFu));
        if (d.shortPage && returned > 0u)
            returned -= 1u;
        for (uint32_t i = 0; i < returned && (start + i) < total; ++i) {
            const MockEntry &e = d.entries[start + i];
            uint32_t base = 1u + i * stride;
            putData(out, base + 0u, e.perf);
            putData(out, base + 1u, e.power);
            putData(out, base + 2u, e.latency & 0xFFFFu);
            if (stride == 5u) {
                putData(out, base + 3u, e.khzField);
                putData(out, base + 4u, e.keyField);
            }
        }
        if (d.overflowLen) {
            out->lengthBytes = 4u + (x1e_perf::kWirePayloadWords + 1u) * 4u;
        } else if (d.misalignLen) {
            out->lengthBytes += 1u;
        }
        return 0;
    }
    if (msgId == x1e_perf::kMsgLevelGet) {
        if (d.shortGet) {
            setReply(out, replyMsg, token, 0u, 1u); // status only, no key
            return 0;
        }
        setReply(out, replyMsg, token, 0u, 2u);
        putData(out, 0, d.unknownGet ? 0xBEEFu : d.currentKey);
        return 0;
    }
    return -77;
}

static void resetMock()
{
    gMock = MockPerf();
}

static MockEntry v4Entry(uint32_t perf, uint32_t khz, uint32_t key, uint32_t latency = 100u)
{
    return MockEntry{ perf, 1u, latency, khz, key };
}

static MockEntry v3Entry(uint32_t perf, uint32_t latency = 50u)
{
    return MockEntry{ perf, 2u, latency, 0u, 0u };
}

static void addV4Domain(MockDomain &d, uint32_t n, uint32_t baseKhz, bool indexing)
{
    d.indexing = indexing;
    d.attributes = x1e_perf::kDomAttrCanSetLevel | (indexing ? x1e_perf::kDomAttrLevelIndexing : 0u);
    d.rateLimitUs = 1000u;
    d.sustainedKhz = baseKhz * n;
    d.sustainedLevel = n;
    d.entries.clear();
    for (uint32_t i = 0; i < n; ++i) {
        // Wire order is deliberately scrambled relative to frequency.
        uint32_t rank = (i * 5u + 1u) % n;
        uint32_t khz = baseKhz * (rank + 1u);
        uint32_t key = indexing ? (10u + rank * 7u) : (1000u + rank * 100u);
        d.entries.push_back(v4Entry(100u + rank, khz, key, 50u + rank));
    }
    d.currentKey = indexing ? d.entries[0].keyField : d.entries[0].perf;
}

static void testThreeDomainProbeAndMapping()
{
    resetMock();
    gMock.version = 0x40000u;
    // Three domains with different sizes, tables, page sizes and indexing modes.
    addV4Domain(gMock.domains[0], 6, 200000u, true);
    gMock.domains[0].pageSize = 2u; // 3 pages
    addV4Domain(gMock.domains[1], 4, 300000u, false);
    gMock.domains[1].pageSize = 3u; // 2 pages
    addV4Domain(gMock.domains[2], 3, 400000u, true);
    gMock.domains[2].pageSize = 0u; // single page

    x1e_perf::CandidateTable t = {};
    const int32_t rc = x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t);
    assert(rc == 0);
    assert(t.valid && t.readOnly);
    assert(t.versionMajor == 4u && t.domainCount == 3u);
    assert(!gMock.sawWriteMessage);
    // No LIMITS_SET (0x05) or LEVEL_SET (0x07) ever sent.
    for (uint8_t m : gMock.log) {
        assert(m != x1e_perf::kMsgLimitsSet);
        assert(m != x1e_perf::kMsgLevelSet);
        assert(x1e_perf::isReadOnlyProbeMessage(m));
    }
    assert(gMock.log[0] == x1e_perf::kMsgVersion);
    assert(gMock.log[1] == x1e_perf::kMsgProtocolAttrs);

    for (uint32_t d = 0; d < 3u; ++d) {
        const x1e_perf::Domain &dom = t.domains[d];
        assert(dom.valid && dom.canSet);
        assert(dom.count == gMock.domains[d].entries.size());
        assert(dom.sustainedIndex < dom.count);
        // Sorted slowest-first and policyRank reassigned.
        for (uint32_t i = 0; i < dom.count; ++i) {
            assert(dom.levels[i].policyRank == i);
            if (i > 0) assert(dom.levels[i].khz >= dom.levels[i - 1].khz);
            // Reversible wire-key mapping for every level.
            const int idx = x1e_perf::findLevelByKey(dom, dom.levels[i].wireKey);
            assert(idx == static_cast<int>(i));
        }
        // LEVEL_GET returned the key of entry 0; it must map into the table.
        const uint32_t wantKey = gMock.domains[d].indexing
            ? gMock.domains[d].entries[0].keyField : gMock.domains[d].entries[0].perf;
        const int curIdx = x1e_perf::findLevelByKey(dom, wantKey);
        assert(curIdx >= 0);
        assert(dom.currentKey == static_cast<int32_t>(wantKey));
        assert(dom.currentIndex == curIdx);
        assert(dom.currentKhz == dom.levels[curIdx].khz);
    }

    // Indexing domains expose non-contiguous returned indices, not raw perf values.
    assert(t.domains[0].indexing && t.domains[2].indexing && !t.domains[1].indexing);
    for (uint32_t i = 0; i < t.domains[0].count; ++i)
        assert(t.domains[0].levels[i].wireKey != t.domains[0].levels[i].rawPerf);

    // Cap selection rounds down to the largest level at or below cap.
    const x1e_perf::Domain &d0 = t.domains[0];
    const uint32_t khz1 = d0.levels[1].khz;
    const uint32_t khz2 = d0.levels[2].khz;
    bool clampedLow = false;
    assert(x1e_perf::selectLevelAtOrBelow(d0, khz1, &clampedLow) == 1);
    assert(!clampedLow);
    assert(x1e_perf::selectLevelAtOrBelow(d0, khz2 - 1u, &clampedLow) == 1);
    assert(x1e_perf::selectLevelAtOrBelow(d0, khz1 + 1u, &clampedLow) == 1);
    assert(x1e_perf::selectLevelAtOrBelow(d0, d0.levels[0].khz - 1u, &clampedLow) == 0);
    assert(clampedLow);
    assert(x1e_perf::selectLevelAtOrBelow(d0, 0xFFFFFFFFu, &clampedLow) == static_cast<int>(d0.count - 1u));
}

static void testOldMajor3Conversion()
{
    resetMock();
    gMock.version = 0x30000u;
    gMock.domainCount = 3;
    for (uint32_t d = 0; d < 3u; ++d) {
        MockDomain &md = gMock.domains[d];
        md = MockDomain();
        md.attributes = 0;
        md.sustainedKhz = 3200000u;
        md.sustainedLevel = 8u; // 400 MHz per raw level
        md.pageSize = 1u;
        md.entries = { v3Entry(8u), v3Entry(2u), v3Entry(4u) };
        md.currentKey = 4u;
    }
    x1e_perf::CandidateTable t = {};
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) == 0);
    assert(t.valid && t.versionMajor == 3u);
    for (uint32_t d = 0; d < 3u; ++d) {
        const x1e_perf::Domain &dom = t.domains[d];
        assert(!dom.indexing);
        assert(dom.canSet == false);
        assert(dom.count == 3u);
        assert(dom.levels[0].khz == 800000u && dom.levels[0].wireKey == 2u);
        assert(dom.levels[1].khz == 1600000u && dom.levels[1].wireKey == 4u);
        assert(dom.levels[2].khz == 3200000u && dom.levels[2].wireKey == 8u);
        assert(dom.currentKey == 4 && dom.currentIndex == 1 && dom.currentKhz == 1600000u);
        assert(dom.sustainedIndex == 2u); // fastest level <= sustained 3.2 GHz
    }
}

static void testProtocolFailures()
{
    // 1. Unknown major version rejected.
    resetMock();
    gMock.version = 0x50000u;
    x1e_perf::CandidateTable t = {};
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kUnsupportedVersion));
    assert(!t.valid);

    // 2. Zero domain count rejected (counts > 3 verify only the first 3 domains).
    resetMock();
    gMock.reportDomains = 0u;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kBadDomainCount));

    // 3. Wrong token / header mismatch.
    resetMock();
    addV4Domain(gMock.domains[0], 2, 500000u, true);
    gMock.domains[0].badToken = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kWrongHeader));

    // 4. Short domain-attrs / short LEVEL_GET response.
    resetMock();
    addV4Domain(gMock.domains[0], 2, 500000u, true);
    gMock.domains[0].shortGet = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kShortAnswer));

    // 5. Overflow declared length, never silently truncated.
    resetMock();
    addV4Domain(gMock.domains[0], 2, 500000u, true);
    gMock.domains[0].overflowLen = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kOverflow));

    // 6. Misaligned declared length.
    resetMock();
    addV4Domain(gMock.domains[0], 2, 500000u, true);
    gMock.domains[0].misalignLen = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kAlignment));

    // 7. SCMI error status.
    resetMock();
    addV4Domain(gMock.domains[0], 2, 500000u, true);
    gMock.domains[0].statusError = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kStatus));

    // 8. Zero progress / returned count larger than capacity / total mismatch.
    resetMock();
    addV4Domain(gMock.domains[0], 3, 500000u, true);
    gMock.domains[0].zeroProgress = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kNoProgress));

    resetMock();
    addV4Domain(gMock.domains[0], 3, 500000u, true);
    gMock.domains[0].tooManyReturned = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kBadPageCount));

    resetMock();
    addV4Domain(gMock.domains[0], 4, 500000u, true);
    gMock.domains[0].pageSize = 2u;
    gMock.domains[0].totalMismatch = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kTotalMismatch));

    // 9. Short page (truncated entry) rejected.
    resetMock();
    addV4Domain(gMock.domains[0], 3, 500000u, true);
    gMock.domains[0].shortPage = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kBadPageCount));

    // 10. Timeout.
    resetMock();
    addV4Domain(gMock.domains[0], 2, 500000u, true);
    gMock.domains[0].timeout = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kTransport));

    // 11. Duplicate key.
    resetMock();
    addV4Domain(gMock.domains[0], 3, 500000u, true);
    gMock.domains[0].entries[1].perf = gMock.domains[0].entries[0].perf;
    gMock.domains[0].entries[1].khzField = gMock.domains[0].entries[0].khzField;
    gMock.domains[0].entries[1].keyField = gMock.domains[0].entries[0].keyField;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kDuplicateKey));

    // 12. Unknown LEVEL_GET key.
    resetMock();
    addV4Domain(gMock.domains[0], 2, 500000u, true);
    gMock.domains[0].unknownGet = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kUnknownGet));

    // 13. Old version zero denominator / zero sustained kHz -> candidate disabled.
    auto fillV3 = [&](MockDomain &md) {
        md = MockDomain();
        md.sustainedKhz = 3200000u;
        md.sustainedLevel = 8u;
        md.entries = { v3Entry(8u), v3Entry(2u), v3Entry(4u) };
        md.currentKey = 4u;
    };
    resetMock();
    gMock.version = 0x30000u;
    for (uint32_t d = 0; d < 3u; ++d) fillV3(gMock.domains[d]);
    gMock.domains[1].sustainedLevel = 0u;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kZeroDenominator));
    assert(!t.valid);

    resetMock();
    gMock.version = 0x30000u;
    for (uint32_t d = 0; d < 3u; ++d) fillV3(gMock.domains[d]);
    gMock.domains[0].sustainedKhz = 0u;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kUnverifiableFreq));

    // 14. Write messages are rejected before transport and never sent.
    {
        WireResponse wire = {};
        uint16_t tok = 7u;
        x1e_perf::DecodedResponse d;
        const uint32_t in[2] = { 0u, 1u };
        assert(x1e_perf::probeExchange(mockExchange, &gMock, tok, x1e_perf::kMsgLimitsSet,
                                       in, 2u, &d, nullptr) ==
               static_cast<int32_t>(x1e_perf::ProbeError::kProhibitedMessage));
        assert(x1e_perf::probeExchange(mockExchange, &gMock, tok, x1e_perf::kMsgLevelSet,
                                       in, 2u, &d, nullptr) ==
               static_cast<int32_t>(x1e_perf::ProbeError::kProhibitedMessage));
        assert(!gMock.sawWriteMessage);
        (void)wire;
    }
}

// Transport-level validation in X1ECpuFreq.h: wrong header, overflow, misalignment,
// SCMI error status and successful copy.
struct MockXport {
    alignas(64) uint8_t txRegs[0x200];
    alignas(64) uint8_t shmem[0x400];
    bool wantBadHeader = false;
    bool wantOverflow = false;
    bool wantMisalign = false;
    bool wantScmiErr = false;
    bool wantEmptyPayload = false;
};

static MockXport gXport;

static void xportDelay(uint32_t)
{
    auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gXport.shmem);
    if (shm->channel_status & x1e_cpufreq::kChanFree)
        return;
    if (gXport.wantBadHeader)
        shm->msg_header ^= (1u << 18); // wrong token
    if (gXport.wantEmptyPayload) {
        shm->msg_payload[0] = 0u; // status only, zero data words (length 8)
        shm->length = 8u;
    } else if (gXport.wantOverflow) {
        shm->msg_payload[0] = 0;
        shm->length = 4u + 65u * 4u; // > 260-byte shmem capacity
    } else if (gXport.wantMisalign) {
        shm->msg_payload[0] = 0;
        shm->length = 13u;
    } else {
        shm->msg_payload[0] = gXport.wantScmiErr ? static_cast<uint32_t>(-5) : 0u;
        shm->msg_payload[1] = 0x12345678u;
        shm->msg_payload[2] = 0x9ABCDEF0u;
        shm->length = 16u; // status + 2 data words
    }
    shm->channel_status = x1e_cpufreq::kChanFree;
}

static void testTransportDecoder()
{
    gXport = MockXport();
    auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gXport.shmem);
    shm->channel_status = x1e_cpufreq::kChanFree;

    uint32_t tx[1] = { 0x42u };
    auto r = x1e_cpufreq::scmiXfer(gXport.txRegs, gXport.shmem, x1e_cpufreq::kProtoPerf,
                                   x1e_cpufreq::kMsgDomAttrs, tx, 1u, 0x123u, xportDelay);
    assert(r.rc == 0 && r.scmiStatus == 0);
    assert(r.rxWords == 2u && r.rx[0] == 0x12345678u && r.rx[1] == 0x9ABCDEF0u);
    assert(r.declaredBytes == 16u && !r.overflow);

    // Wrong header/token is rejected.
    gXport = MockXport();
    shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gXport.shmem);
    shm->channel_status = x1e_cpufreq::kChanFree;
    gXport.wantBadHeader = true;
    r = x1e_cpufreq::scmiXfer(gXport.txRegs, gXport.shmem, x1e_cpufreq::kProtoPerf,
                              x1e_cpufreq::kMsgDomAttrs, tx, 1u, 0x124u, xportDelay);
    assert(r.rc == -8);

    // Declared length larger than verified channel capacity is an explicit error.
    gXport = MockXport();
    shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gXport.shmem);
    shm->channel_status = x1e_cpufreq::kChanFree;
    gXport.wantOverflow = true;
    r = x1e_cpufreq::scmiXfer(gXport.txRegs, gXport.shmem, x1e_cpufreq::kProtoPerf,
                              x1e_cpufreq::kMsgDescLevels, tx, 1u, 0x125u, xportDelay);
    assert(r.rc == -7 && r.overflow);

    // Misaligned length is rejected.
    gXport = MockXport();
    shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gXport.shmem);
    shm->channel_status = x1e_cpufreq::kChanFree;
    gXport.wantMisalign = true;
    r = x1e_cpufreq::scmiXfer(gXport.txRegs, gXport.shmem, x1e_cpufreq::kProtoPerf,
                              x1e_cpufreq::kMsgDescLevels, tx, 1u, 0x126u, xportDelay);
    assert(r.rc == -5);

    // SCMI status error remains distinguishable.
    gXport = MockXport();
    shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gXport.shmem);
    shm->channel_status = x1e_cpufreq::kChanFree;
    gXport.wantScmiErr = true;
    r = x1e_cpufreq::scmiXfer(gXport.txRegs, gXport.shmem, x1e_cpufreq::kProtoPerf,
                              x1e_cpufreq::kMsgDomAttrs, tx, 1u, 0x127u, xportDelay);
    assert(r.rc == -6 && r.scmiStatus == -5);

    // A zero-data-word LEVEL_GET reply must not be treated as success and must
    // leave the caller's output untouched.
    gXport = MockXport();
    shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(gXport.shmem);
    shm->channel_status = x1e_cpufreq::kChanFree;
    gXport.wantEmptyPayload = true;
    uint32_t gotLvl = 0xDEADBEEFu;
    r = x1e_cpufreq::scmiXfer(gXport.txRegs, gXport.shmem, x1e_cpufreq::kProtoPerf,
                              x1e_cpufreq::kMsgLevelGet, tx, 1u, 0x128u, xportDelay);
    assert(r.rc == 0 && r.rxWords == 0u && r.declaredBytes == 8u);
    const int grc = x1e_cpufreq::perfGetLevel(gXport.txRegs, gXport.shmem, 0u, &gotLvl,
                                              0x129u, xportDelay);
    assert(grc == -9 && gotLvl == 0xDEADBEEFu);
}

static x1e_perf::DecodedResponse probeLevelGetOwned(uint32_t domain, uint16_t startTok)
{
    const uint32_t in[1] = { domain };
    x1e_perf::DecodedResponse d = {};
    uint16_t tok = startTok;
    const int32_t rc = x1e_perf::probeExchange(mockExchange, &gMock, tok,
                                               x1e_perf::kMsgLevelGet, in, 1u, &d, nullptr);
    assert(rc == 0);
    return d;
}

static void testExtraDomainsAndOwnedResponse()
{
    // Firmware may report more than the three CPU domains we understand:
    // verify the first three individually and keep only those in the table.
    resetMock();
    gMock.version = 0x40000u;
    gMock.reportDomains = 5u;
    for (uint32_t d = 0; d < 3u; ++d)
        addV4Domain(gMock.domains[d], 2u + d, 300000u, (d == 1u));
    x1e_perf::CandidateTable t = {};
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) == 0);
    assert(t.valid && t.domainCount == 3u && t.reportedDomainCount == 5u);
    for (uint32_t d = 0; d < 3u; ++d) {
        assert(t.domains[d].valid);
        assert(t.domains[d].count == 2u + d);
    }
    uint32_t domainAttrCalls = 0u;
    for (uint8_t m : gMock.log) {
        if (m == x1e_perf::kMsgDomainAttrs) domainAttrCalls++;
        assert(m != x1e_perf::kMsgLimitsSet && m != x1e_perf::kMsgLevelSet);
    }
    assert(domainAttrCalls == 3u);

    // Reported count 2: only two domains are probed; the third stays invalid.
    resetMock();
    gMock.version = 0x40000u;
    gMock.reportDomains = 2u;
    for (uint32_t d = 0; d < 3u; ++d)
        addV4Domain(gMock.domains[d], 2u, 250000u, false);
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) == 0);
    assert(t.valid && t.domainCount == 2u && t.reportedDomainCount == 2u);
    assert(t.domains[0].valid && t.domains[1].valid && !t.domains[2].valid);
    domainAttrCalls = 0u;
    for (uint8_t m : gMock.log)
        if (m == x1e_perf::kMsgDomainAttrs) domainAttrCalls++;
    assert(domainAttrCalls == 2u);

    // A failure in the third domain is reported with its domain index and
    // never publishes a partial table.
    resetMock();
    gMock.version = 0x40000u;
    gMock.reportDomains = 4u;
    for (uint32_t d = 0; d < 3u; ++d)
        addV4Domain(gMock.domains[d], 2u, 250000u, false);
    gMock.domains[2].timeout = true;
    assert(x1e_perf::readOnlyProbe(mockExchange, &gMock, 1u, t) ==
           static_cast<int32_t>(x1e_perf::ProbeError::kTransport));
    assert(!t.valid && t.errorDomain == 2u && t.error == x1e_perf::ProbeError::kTransport);
    for (uint32_t d = 0; d < 3u; ++d) assert(!t.domains[d].valid);

    // DecodedResponse owns its data: reading after probeExchange returns must
    // stay valid under -fsanitize-address-use-after-return=always.
    resetMock();
    gMock.version = 0x40000u;
    addV4Domain(gMock.domains[0], 3u, 400000u, true);
    const uint32_t expectKey = gMock.domains[0].currentKey;
    x1e_perf::DecodedResponse owned = probeLevelGetOwned(0u, 77u);
    assert(owned.error == x1e_perf::ProbeError::kOk && owned.dataWords == 1u);
    assert(owned.data[0] == expectKey);
}

} // namespace

int main()
{
    static_assert(x1e_cpufreq::kMsgDescLevels == 0x04u, "DESCRIBE_LEVELS id");
    static_assert(x1e_cpufreq::kMsgLimitsSet == 0x05u, "LIMITS_SET id");
    assert(x1e_cpufreq::makeHeader(x1e_cpufreq::kProtoPerf, x1e_cpufreq::kMsgDescLevels, 0x155u) ==
           x1e_perf::makeHeader(x1e_perf::kMsgDescribeLevels, 0x155u));

    testThreeDomainProbeAndMapping();
    testOldMajor3Conversion();
    testProtocolFailures();
    testTransportDecoder();
    testExtraDomainsAndOwnedResponse();

    printf("test_perf_protocol: PASS (3-domain paging, extra-domain cap, mapping, owned replies, failures, no SET)\n");
    return 0;
}
