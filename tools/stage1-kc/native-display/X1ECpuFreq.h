// SPDX-License-Identifier: MIT
// Clean-room ARM SCMI Performance Protocol (0x13) over Qualcomm X1E80100 CPUCP Mailbox.
// Hardware addresses verified from live X1E80100 Linux device tree:
//   cpucp_mbox rx_base = 0x17430000 (0x10000), tx_base = 0x18830000 (0x10000)
//   scmi tx_shmem      = 0x18b4e000 (0x200)
//   TX channel 0 doorbell = tx_base + 0x100 + 0*8 + 0x4 = 0x18830104
//   3 CPU performance domains: 0 (CPUs 0-3), 1 (CPUs 4-7), 2 (CPUs 8-11)
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace x1e_cpufreq {

static constexpr uint64_t kCpucpRxPhys     = 0x17430000ULL;
static constexpr uint64_t kCpucpTxPhys     = 0x18830000ULL;
static constexpr uint64_t kCpucpMboxSize   = 0x00010000ULL;
static constexpr uint64_t kScmiShmemPhys   = 0x18b4e000ULL;
static constexpr uint64_t kScmiShmemSize   = 0x00001000ULL;

static constexpr uint32_t kTxMboxCmd0Off   = 0x104u; // 0x100 + chan(0)*8 + 0x4
static constexpr uint32_t kRxMboxStatOff   = 0x4400u;
static constexpr uint32_t kRxMboxClearOff  = 0x4800u;

// ARM SCMI Shared Memory layout (polling mode, flags=0)
struct ScmiShmem {
    volatile uint32_t reserved;
    volatile uint32_t channel_status; // bit 0: CHANNEL_FREE, bit 1: CHANNEL_ERROR
    volatile uint32_t reserved1[2];
    volatile uint32_t flags;          // bit 0: INTR_ENABLED (0 = polling)
    volatile uint32_t length;         // 4 (header) + payload bytes
    volatile uint32_t msg_header;
    volatile uint32_t msg_payload[64];
};

static constexpr uint32_t kChanFree        = (1u << 0);
static constexpr uint32_t kChanError       = (1u << 1);

static constexpr uint8_t  kProtoPerf       = 0x13u;
static constexpr uint8_t  kMsgVersion      = 0x00u;
static constexpr uint8_t  kMsgProtoAttrs   = 0x01u;
static constexpr uint8_t  kMsgDomAttrs     = 0x03u;
// ARM SCMI Performance protocol: 0x04 = DESCRIBE_LEVELS, 0x05 = LIMITS_SET (write!).
// The old probe encoded enumeration as 0x05; R1a forbids that and enumerates read-only via 0x04.
static constexpr uint8_t  kMsgDescLevels   = 0x04u;
static constexpr uint8_t  kMsgLimitsSet    = 0x05u;
static constexpr uint8_t  kMsgLimitsGet    = 0x06u;
static constexpr uint8_t  kMsgLevelSet     = 0x07u;
static constexpr uint8_t  kMsgLevelGet     = 0x08u;
static constexpr uint32_t kMaxRxDataWords  = 63u; // shmem msg_payload[64] minus status word

static constexpr uint32_t kNumDomains      = 3u;

struct XferResult {
    int rc;             // 0 = OK, negative = transport error, >0 = SCMI error (negated)
    int32_t scmiStatus; // 0 = SCMI_SUCCESS
    uint32_t rxWords;   // payload words excluding status
    uint32_t rx[64];
    uint32_t rxHeader;      // response message header echoed by firmware
    uint32_t declaredBytes; // declared shmem length (header + payload)
    bool overflow;          // declared length exceeded receiver capacity (never truncate silently)
};

static inline uint32_t makeHeader(uint8_t proto, uint8_t msgId, uint16_t token)
{
    return ((uint32_t)msgId & 0xFFu)
         | (((uint32_t)proto & 0xFFu) << 10)
         | (((uint32_t)token & 0x3FFu) << 18);
}

static inline XferResult scmiXfer(volatile uint8_t *txBase, volatile uint8_t *shmemBase,
                                  uint8_t proto, uint8_t msgId,
                                  const uint32_t *txWords, uint32_t txCount,
                                  uint16_t token, void (*delayUs)(uint32_t))
{
    XferResult r = {};
    r.rc = -1;
    if (!txBase || !shmemBase || txCount > 48u)
        return r;

    volatile ScmiShmem *shm = reinterpret_cast<volatile ScmiShmem *>(shmemBase);

    // 1. Wait for channel free (up to 5 ms)
    bool freeOk = false;
    for (int i = 0; i < 500; ++i) {
        if (shm->channel_status & kChanFree) {
            freeOk = true;
            break;
        }
        delayUs(10);
    }
    if (!freeOk) {
        r.rc = -2; // channel busy timeout
        return r;
    }

    // 2. Populate SCMI shared memory in polling mode (flags = 0)
    shm->channel_status = 0u;
    shm->flags = 0u;
    shm->length = 4u + txCount * 4u;
    shm->msg_header = makeHeader(proto, msgId, token);
    for (uint32_t i = 0; i < txCount; ++i) {
        shm->msg_payload[i] = txWords[i];
    }
    __asm__ volatile("dsb sy" ::: "memory");

    // 3. Ring CPUCP TX channel 0 doorbell
    *reinterpret_cast<volatile uint32_t *>(txBase + kTxMboxCmd0Off) = 0u;
    __asm__ volatile("dsb sy" ::: "memory");

    // 4. Poll for completion (CHANNEL_FREE set by CPUCP, up to 10 ms)
    bool doneOk = false;
    for (int i = 0; i < 1000; ++i) {
        uint32_t st = shm->channel_status;
        if (st & kChanFree) {
            doneOk = true;
            if (st & kChanError) {
                r.rc = -4;
                return r;
            }
            break;
        }
        delayUs(10);
    }
    if (!doneOk) {
        r.rc = -3; // response timeout
        return r;
    }

    __asm__ volatile("dmb sy" ::: "memory");
    r.rxHeader = shm->msg_header;
    const uint32_t expectedHeader = makeHeader(proto, msgId, token);
    if (r.rxHeader != expectedHeader) {
        r.rc = -8; // response header/protocol/message/token mismatch
        return r;
    }
    const uint32_t len = shm->length;
    r.declaredBytes = len;
    if ((len & 3u) != 0u || len < 8u) {
        r.rc = -5; // malformed / misaligned declared length
        return r;
    }
    // shmem max: 4-byte header + 64 payload words = 260 bytes.
    if (len > 4u + 64u * 4u) {
        r.overflow = true;
        r.rc = -7; // declared payload exceeds verified channel capacity: explicit error
        return r;
    }
    r.scmiStatus = static_cast<int32_t>(shm->msg_payload[0]);
    const uint32_t dataBytes = len - 8u;
    const uint32_t words = dataBytes / 4u;
    if (words > kMaxRxDataWords) {
        r.overflow = true;
        r.rc = -7;
        return r;
    }
    r.rxWords = words;
    for (uint32_t i = 0; i < words; ++i) {
        r.rx[i] = shm->msg_payload[1u + i];
    }
    r.rc = (r.scmiStatus == 0) ? 0 : -6;
    return r;
}

static inline int perfGetLevel(volatile uint8_t *txBase, volatile uint8_t *shmemBase,
                               uint32_t domain, uint32_t *outLevel, uint16_t token,
                               void (*delayUs)(uint32_t))
{
    uint32_t req[1] = { domain };
    auto r = scmiXfer(txBase, shmemBase, kProtoPerf, kMsgLevelGet, req, 1, token, delayUs);
    if (r.rc != 0)
        return r.rc;
    // A LEVEL_GET reply with zero data words is not a successful level read:
    // never report a zero-word response as success or leave *outLevel stale.
    if (r.rxWords < 1u)
        return -9;
    if (outLevel)
        *outLevel = r.rx[0];
    return 0;
}

static inline int perfSetLevel(volatile uint8_t *txBase, volatile uint8_t *shmemBase,
                               uint32_t domain, uint32_t level, uint16_t token,
                               void (*delayUs)(uint32_t))
{
    uint32_t req[2] = { domain, level };
    auto r = scmiXfer(txBase, shmemBase, kProtoPerf, kMsgLevelSet, req, 2, token, delayUs);
    return r.rc;
}

} // namespace x1e_cpufreq
