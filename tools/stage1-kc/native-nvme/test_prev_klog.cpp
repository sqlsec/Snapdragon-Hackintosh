// SPDX-License-Identifier: MIT
// Host ASan/UBSan unit tests for X1EPrevKlog.h (NVMe X1ELOG01 previous-boot klog ring parser).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#include "X1EPrevKlog.h"

namespace {

static std::vector<uint8_t> makeRing(uint32_t bodyCap,
                                     uint32_t seq,
                                     uint32_t pos,
                                     uint32_t wrapped,
                                     const char *magic = "X1ELOG01")
{
    std::vector<uint8_t> ring(x1e_prev_klog::kHdrBytes + bodyCap, 0u);
    memcpy(ring.data(), magic, 8u);
    x1e_prev_klog::writeLe32(ring.data(), 8u, seq);
    x1e_prev_klog::writeLe32(ring.data(), 12u, pos);
    x1e_prev_klog::writeLe32(ring.data(), 16u, bodyCap);
    x1e_prev_klog::writeLe32(ring.data(), 20u, wrapped);
    return ring;
}

void testInvalidAndEmptyRings()
{
    char out[512];
    x1e_prev_klog::Info info{};

    // Bad magic
    auto badMagic = makeRing(128u, 1u, 10u, 0u, "BADMAGIC");
    assert(x1e_prev_klog::extractTail(badMagic.data(), badMagic.size(), out, sizeof(out), &info) == 0u);
    assert(!info.valid && out[0] == '\0');

    // Truncated buffer (<= 64B header)
    assert(x1e_prev_klog::extractTail(badMagic.data(), 64u, out, sizeof(out), &info) == 0u);
    assert(!info.valid);

    // Corrupt cap == 0 or cap > bodyAvail
    auto zeroCap = makeRing(128u, 2u, 10u, 0u);
    x1e_prev_klog::writeLe32(zeroCap.data(), 16u, 0u);
    assert(x1e_prev_klog::extractTail(zeroCap.data(), zeroCap.size(), out, sizeof(out), &info) == 0u);
    assert(!info.valid);

    x1e_prev_klog::writeLe32(zeroCap.data(), 16u, 256u); // > 128 bodyAvail
    assert(x1e_prev_klog::extractTail(zeroCap.data(), zeroCap.size(), out, sizeof(out), &info) == 0u);
    assert(!info.valid);

    // Valid empty ring (pos == 0, wrapped == 0)
    auto emptyRing = makeRing(128u, 7u, 0u, 0u);
    size_t n = x1e_prev_klog::extractTail(emptyRing.data(), emptyRing.size(), out, sizeof(out), &info);
    assert(info.valid && info.seq == 7u && info.pos == 0u && info.wrapped == 0u && info.tailLen == 0u);
    assert(n == strlen(out));
    assert(strstr(out, "[x1e-prev-klog] seq=7 pos=0 cap=128 wrapped=0 tail=0\n") == out);
}

void testUnwrappedAndTailClamping()
{
    auto ring = makeRing(256u, 54u, 26u, 0u);
    const char *msg = "abcdefghijklmnopqrstuvwxyz";
    memcpy(ring.data() + x1e_prev_klog::kHdrBytes, msg, 26u);

    char out[512];
    x1e_prev_klog::Info info{};
    size_t n = x1e_prev_klog::extractTail(ring.data(), ring.size(), out, sizeof(out), &info, 10u);
    assert(info.valid && info.seq == 54u && info.wrapped == 0u && info.tailLen == 10u);
    assert(n == strlen(out));
    const char *nl = strchr(out, '\n');
    assert(nl != nullptr);
    assert(strcmp(nl + 1, "qrstuvwxyz") == 0);

    // Exact full unwrapped fit when maxTailBytes >= pos
    n = x1e_prev_klog::extractTail(ring.data(), ring.size(), out, sizeof(out), &info, 64u);
    assert(info.valid && info.tailLen == 26u && n == strlen(out));
    nl = strchr(out, '\n');
    assert(nl != nullptr && strcmp(nl + 1, msg) == 0);
}

void testWrappedAcrossSeamAndExactHead()
{
    // Simulate a 32-byte ring written sequentially with 42 characters:
    // bytes 0..9 hold chars 32..41 ("0123456789"), bytes 10..31 hold chars 10..31.
    const uint32_t cap = 32u;
    std::string stream;
    for (int i = 0; i < 42; ++i)
        stream.push_back(static_cast<char>('A' + (i % 26)));

    auto ring = makeRing(cap, 99u, 42u, 1u);
    uint8_t *body = ring.data() + x1e_prev_klog::kHdrBytes;
    for (size_t i = 0; i < stream.size(); ++i)
        body[i % cap] = static_cast<uint8_t>(stream[i]);

    // Tail = 16 bytes -> spans seam (head = 42 % 32 = 10 < 16 -> 6 bytes from end + 10 bytes from start)
    char out[512];
    x1e_prev_klog::Info info{};
    size_t n = x1e_prev_klog::extractTail(ring.data(), ring.size(), out, sizeof(out), &info, 16u);
    assert(info.valid && info.wrapped == 1u && info.tailLen == 16u && n == strlen(out));
    const char *nl = strchr(out, '\n');
    assert(nl != nullptr);
    assert(std::string(nl + 1) == stream.substr(stream.size() - 16u));

    // Tail = 8 bytes -> does NOT cross seam (head = 10 >= 8 -> body[2..10))
    n = x1e_prev_klog::extractTail(ring.data(), ring.size(), out, sizeof(out), &info, 8u);
    assert(info.valid && info.tailLen == 8u && n == strlen(out));
    nl = strchr(out, '\n');
    assert(nl != nullptr);
    assert(std::string(nl + 1) == stream.substr(stream.size() - 8u));

    // Exact wrap boundary: pos == 64 (head == 0) -> tail = 16 bytes from body[16..32)
    std::string stream2;
    for (int i = 0; i < 64; ++i)
        stream2.push_back(static_cast<char>('a' + (i % 26)));
    auto ring2 = makeRing(cap, 100u, 64u, 1u);
    uint8_t *body2 = ring2.data() + x1e_prev_klog::kHdrBytes;
    for (size_t i = 0; i < stream2.size(); ++i)
        body2[i % cap] = static_cast<uint8_t>(stream2[i]);

    n = x1e_prev_klog::extractTail(ring2.data(), ring2.size(), out, sizeof(out), &info, 16u);
    assert(info.valid && info.tailLen == 16u && n == strlen(out));
    nl = strchr(out, '\n');
    assert(nl != nullptr);
    assert(std::string(nl + 1) == stream2.substr(stream2.size() - 16u));
}

void testNulSanitizationAndSmallOutBuf()
{
    auto ring = makeRing(64u, 12u, 11u, 0u);
    uint8_t payload[11] = { 'p', 'a', 'n', 'i', 'c', 0, 'l', 'o', 'g', 0, '!' };
    memcpy(ring.data() + x1e_prev_klog::kHdrBytes, payload, sizeof(payload));

    char out[256];
    x1e_prev_klog::Info info{};
    size_t n = x1e_prev_klog::extractTail(ring.data(), ring.size(), out, sizeof(out), &info, 64u);
    assert(info.valid && info.tailLen == 11u && n == strlen(out));
    const char *nl = strchr(out, '\n');
    assert(nl != nullptr);
    assert(strcmp(nl + 1, "panic log !") == 0);

    // Output buffer smaller than header + full tail -> safely truncates tail without overflow
    char tiny[64];
    n = x1e_prev_klog::extractTail(ring.data(), ring.size(), tiny, sizeof(tiny), &info, 64u);
    assert(info.valid && n < sizeof(tiny) && tiny[n] == '\0');
}

void testFull448KiBRing64KiBTail()
{
    const uint32_t cap = x1e_prev_klog::kMaxBodyCap;
    assert(x1e_prev_klog::kDefaultRingBytes == 448u * 1024u);
    const uint32_t totalWritten = cap + 12345u; // wrapped into the 448 KiB ring
    auto ring = makeRing(cap, 321u, totalWritten, 1u);
    uint8_t *body = ring.data() + x1e_prev_klog::kHdrBytes;
    for (uint32_t i = 0; i < cap; ++i)
        body[i] = static_cast<uint8_t>('A' + (i % 26u));
    // Stamp recognizable sentinel at the exact end of the wrapped stream (pos % cap - 16 .. pos % cap)
    const uint32_t head = totalWritten % cap;
    const char *sentinel = "X1E_S2IDLE_TAIL!";
    memcpy(body + head - 16u, sentinel, 16u);

    std::vector<char> out(x1e_prev_klog::kOutBufBytes, '\0');
    x1e_prev_klog::Info info{};
    size_t n = x1e_prev_klog::extractTail(ring.data(), ring.size(), out.data(), out.size(), &info);
    assert(info.valid && info.seq == 321u && info.wrapped == 1u);
    assert(info.tailLen == x1e_prev_klog::kTailCapBytes);
    assert(n == strlen(out.data()));
    assert(memcmp(out.data() + n - 16u, sentinel, 16u) == 0);

    // Upgrade migration check: an old 512 KiB ring header (cap > 448 KiB - 64) read into a 448 KiB
    // buffer must be rejected cleanly without over-read.
    auto legacyHdrRing = makeRing(cap, 322u, 100u, 0u);
    x1e_prev_klog::writeLe32(legacyHdrRing.data(), 16u, 512u * 1024u - x1e_prev_klog::kHdrBytes);
    assert(x1e_prev_klog::extractTail(legacyHdrRing.data(), legacyHdrRing.size(),
                                      out.data(), out.size(), &info) == 0u);
    assert(!info.valid && out[0] == '\0');
}

} // namespace

int main()
{
    testInvalidAndEmptyRings();
    testUnwrappedAndTailClamping();
    testWrappedAcrossSeamAndExactHead();
    testNulSanitizationAndSmallOutBuf();
    testFull448KiBRing64KiBTail();
    printf("test_prev_klog: ALL 5 SUITES PASS\n");
    return 0;
}
