// SPDX-License-Identifier: MIT
// Clean-room parser & tail linearizer for the X1E80100 NVMe 448 KiB kernel log ring ("X1ELOG01").
// Used by X1ENVMeBlock::setup_klog_ring() to preserve the previous boot's final 64 KiB of kernel
// logs before the current boot overwrites kLogRingFirstLba, exposing them via debug.x1e_prev_klog.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace x1e_prev_klog {

static constexpr uint32_t kHdrBytes         = 64u;
static constexpr uint32_t kDefaultRingBytes = 448u * 1024u;
static constexpr uint32_t kMaxBodyCap       = kDefaultRingBytes - kHdrBytes;
static constexpr uint32_t kTailCapBytes     = 64u * 1024u;
static constexpr uint32_t kSummaryCapBytes  = 128u;
static constexpr uint32_t kOutBufBytes      = kTailCapBytes + kSummaryCapBytes;

struct Info {
    bool     valid   = false;
    uint32_t seq     = 0u;
    uint32_t pos     = 0u;
    uint32_t cap     = 0u;
    uint32_t wrapped = 0u;
    uint32_t tailLen = 0u; // payload bytes copied (excluding summary line and NUL)
};

static inline uint32_t readLe32(const uint8_t *p, size_t off)
{
    return static_cast<uint32_t>(p[off]) |
           (static_cast<uint32_t>(p[off + 1u]) << 8) |
           (static_cast<uint32_t>(p[off + 2u]) << 16) |
           (static_cast<uint32_t>(p[off + 3u]) << 24);
}

static inline void writeLe32(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0u] = static_cast<uint8_t>(v & 0xFFu);
    p[off + 1u] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[off + 2u] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[off + 3u] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static inline void copySanitized(char *dst, const uint8_t *src, size_t len)
{
    for (size_t i = 0u; i < len; ++i) {
        const uint8_t c = src[i];
        dst[i] = (c == 0u) ? ' ' : static_cast<char>(c);
    }
}

// Parse an on-disk X1ELOG01 ring image and extract a NUL-terminated summary header +
// linearized tail (up to maxTailBytes, clamped to outCap - summary - 1).
// Returns total output string length (excluding trailing NUL), or 0 if invalid/empty.
static inline size_t extractTail(const uint8_t *ring,
                                 size_t ringBytes,
                                 char *out,
                                 size_t outCap,
                                 Info *outInfo = nullptr,
                                 size_t maxTailBytes = kTailCapBytes)
{
    Info info{};
    if (outInfo)
        *outInfo = info;
    if (!out || outCap == 0u)
        return 0u;
    out[0] = '\0';

    if (!ring || ringBytes <= kHdrBytes)
        return 0u;
    if (memcmp(ring, "X1ELOG01", 8u) != 0)
        return 0u;

    const size_t bodyAvail = ringBytes - kHdrBytes;
    const uint32_t seq     = readLe32(ring, 8u);
    const uint32_t pos     = readLe32(ring, 12u);
    const uint32_t cap     = readLe32(ring, 16u);
    const uint32_t wrapped = readLe32(ring, 20u);

    if (cap == 0u || cap > bodyAvail)
        return 0u;

    const bool isWrapped = (wrapped != 0u) || (pos > cap);
    const size_t validBytes = isWrapped ? static_cast<size_t>(cap) : static_cast<size_t>(pos);

    info.valid   = true;
    info.seq     = seq;
    info.pos     = pos;
    info.cap     = cap;
    info.wrapped = isWrapped ? 1u : 0u;

    // Reserve space for the summary line + trailing NUL so tail never overflows outCap.
    char hdr[kSummaryCapBytes];
    int probeHdr = snprintf(hdr, sizeof(hdr),
                            "[x1e-prev-klog] seq=%u pos=%u cap=%u wrapped=%u tail=%zu\n",
                            seq, pos, cap, info.wrapped, validBytes);
    if (probeHdr < 0)
        return 0u;
    const size_t maxHdrLen = static_cast<size_t>(probeHdr) < sizeof(hdr) ? static_cast<size_t>(probeHdr) : (sizeof(hdr) - 1u);
    if (outCap <= maxHdrLen + 1u) {
        int n = snprintf(out, outCap, "[x1e-prev-klog] seq=%u pos=%u cap=%u wrapped=%u tail=0\n",
                         seq, pos, cap, info.wrapped);
        if (outInfo)
            *outInfo = info;
        if (n < 0) {
            out[0] = '\0';
            return 0u;
        }
        return static_cast<size_t>(n) < outCap ? static_cast<size_t>(n) : (outCap - 1u);
    }

    size_t want = validBytes;
    if (want > maxTailBytes)
        want = maxTailBytes;
    const size_t roomForTail = outCap - maxHdrLen - 1u;
    if (want > roomForTail)
        want = roomForTail;

    const int hdrN = snprintf(out, outCap,
                              "[x1e-prev-klog] seq=%u pos=%u cap=%u wrapped=%u tail=%zu\n",
                              seq, pos, cap, info.wrapped, want);
    if (hdrN < 0) {
        out[0] = '\0';
        return 0u;
    }
    const size_t hdrLen = static_cast<size_t>(hdrN);
    if (hdrLen >= outCap) {
        out[outCap - 1u] = '\0';
        if (outInfo)
            *outInfo = info;
        return outCap - 1u;
    }
    if (want > outCap - 1u - hdrLen)
        want = outCap - 1u - hdrLen;

    const uint8_t *body = ring + kHdrBytes;
    char *dst = out + hdrLen;
    if (want > 0u) {
        if (!isWrapped) {
            const size_t start = validBytes - want;
            copySanitized(dst, body + start, want);
        } else {
            const size_t head = static_cast<size_t>(pos % cap);
            if (head >= want) {
                copySanitized(dst, body + (head - want), want);
            } else {
                const size_t firstLen = want - head;
                const size_t firstStart = static_cast<size_t>(cap) - firstLen;
                copySanitized(dst, body + firstStart, firstLen);
                if (head > 0u)
                    copySanitized(dst + firstLen, body, head);
            }
        }
    }
    dst[want] = '\0';
    info.tailLen = static_cast<uint32_t>(want);
    if (outInfo)
        *outInfo = info;
    return hdrLen + want;
}

} // namespace x1e_prev_klog
