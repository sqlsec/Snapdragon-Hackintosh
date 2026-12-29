// SPDX-License-Identifier: APSL-2.0
// Host ASan/UBSan test suite for X1EEanStore.h (pure C++17 persistent A/B encrypted EAN store).
// Build & run:
//   clang++ -std=c++17 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
//     tools/stage1-kc/native-aes/test_ean_store_host.cpp -o /tmp/test_ean_store_host && /tmp/test_ean_store_host

#include "X1EEanStore.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>

namespace {

// ============================================================================
// Reference FIPS-197 AES-256 single-block encryption (for real host AES-256-CTR)
// ============================================================================
static const uint8_t kSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

uint8_t xtime(uint8_t x)
{
    return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

void aes256KeyExpand(const uint8_t key[32], uint8_t rk[240])
{
    static const uint8_t kRcon[8] = { 0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40 };
    memcpy(rk, key, 32u);
    uint8_t temp[4];
    for (unsigned i = 8; i < 60; ++i) {
        memcpy(temp, rk + (i - 1) * 4, 4);
        if ((i % 8) == 0) {
            uint8_t t = temp[0];
            temp[0] = static_cast<uint8_t>(kSbox[temp[1]] ^ kRcon[i / 8]);
            temp[1] = kSbox[temp[2]];
            temp[2] = kSbox[temp[3]];
            temp[3] = kSbox[t];
        } else if ((i % 8) == 4) {
            for (int j = 0; j < 4; ++j) temp[j] = kSbox[temp[j]];
        }
        for (int j = 0; j < 4; ++j) {
            rk[i * 4 + j] = static_cast<uint8_t>(rk[(i - 8) * 4 + j] ^ temp[j]);
        }
    }
}

void aes256EncryptBlockWithRk(const uint8_t rk[240], const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    for (int i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(in[i] ^ rk[i]);

    for (int round = 1; round <= 14; ++round) {
        for (int i = 0; i < 16; ++i) s[i] = kSbox[s[i]];
        // ShiftRows
        uint8_t t;
        t = s[1]; s[1] = s[5]; s[5] = s[9]; s[9] = s[13]; s[13] = t;
        t = s[2]; s[2] = s[10]; s[10] = t;
        t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;

        if (round < 14) {
            for (int c = 0; c < 4; ++c) {
                const int idx = c * 4;
                const uint8_t a0 = s[idx], a1 = s[idx + 1], a2 = s[idx + 2], a3 = s[idx + 3];
                const uint8_t xr = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
                s[idx + 0] = static_cast<uint8_t>(a0 ^ xr ^ xtime(a0 ^ a1));
                s[idx + 1] = static_cast<uint8_t>(a1 ^ xr ^ xtime(a1 ^ a2));
                s[idx + 2] = static_cast<uint8_t>(a2 ^ xr ^ xtime(a2 ^ a3));
                s[idx + 3] = static_cast<uint8_t>(a3 ^ xr ^ xtime(a3 ^ a0));
            }
        }
        const uint8_t *r = rk + round * 16;
        for (int i = 0; i < 16; ++i) s[i] ^= r[i];
    }
    memcpy(out, s, 16u);
}

int hostAes256Ctr(const uint8_t key[32], const uint8_t iv[16],
                  const uint8_t *in, uint8_t *out, size_t len, void *)
{
    uint8_t rk[240];
    aes256KeyExpand(key, rk);
    uint8_t ctr[16];
    uint8_t ks[16];
    memcpy(ctr, iv, 16u);
    for (size_t off = 0; off < len; off += 16u) {
        aes256EncryptBlockWithRk(rk, ctr, ks);
        const size_t chunk = (len - off < 16u) ? (len - off) : 16u;
        for (size_t i = 0; i < chunk; ++i) {
            out[off + i] = static_cast<uint8_t>(in[off + i] ^ ks[i]);
        }
        for (int i = 15; i >= 0; --i) {
            if (++ctr[i] != 0) break;
        }
    }
    x1e_ean::secureZero(rk, sizeof(rk));
    x1e_ean::secureZero(ctr, sizeof(ctr));
    x1e_ean::secureZero(ks, sizeof(ks));
    return 0;
}

struct HostRng {
    uint64_t state = 0x9e3779b97f4a7c15ULL;
    uint64_t next64()
    {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
};

int hostRandomBytes(uint8_t *out, size_t len, void *ctx)
{
    auto *rng = static_cast<HostRng *>(ctx);
    size_t i = 0;
    while (i < len) {
        const uint64_t v = rng->next64();
        for (int b = 0; b < 8 && i < len; ++b, ++i) {
            out[i] = static_cast<uint8_t>((v >> (b * 8)) & 0xffu);
        }
    }
    return 0;
}

void *hostAlloc(size_t n) { return std::malloc(n ? n : 1u); }
void hostFree(void *p, size_t) { std::free(p); }
x1e_ean::Allocator kHostAlloc{ &hostAlloc, &hostFree };

struct MockDisk {
    std::vector<uint8_t> slots[2] = {
        std::vector<uint8_t>(x1e_ean::kSlotBytes, 0xff),
        std::vector<uint8_t>(x1e_ean::kSlotBytes, 0xff),
    };
    bool suspended = false;
    uint32_t readCalls = 0;
    uint32_t writeCalls = 0;
    uint32_t flushCalls = 0;
};

int mockReadSlot(uint32_t slotIndex, void *buf, uint32_t bytes, void *ctx)
{
    auto *d = static_cast<MockDisk *>(ctx);
    if (slotIndex >= 2 || bytes != x1e_ean::kSlotBytes) return 22;
    if (d->suspended) return static_cast<int>(x1e_ean::kEanErrBusy);
    ++d->readCalls;
    memcpy(buf, d->slots[slotIndex].data(), bytes);
    return 0;
}

int mockWriteSlot(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush, void *ctx)
{
    auto *d = static_cast<MockDisk *>(ctx);
    if (slotIndex >= 2 || bytes != x1e_ean::kSlotBytes) return 22;
    if (d->suspended) return static_cast<int>(x1e_ean::kEanErrBusy);
    ++d->writeCalls;
    if (flush) ++d->flushCalls;
    memcpy(d->slots[slotIndex].data(), buf, bytes);
    return 0;
}

x1e_ean::DerivedKeys makeKeys(uint64_t ecidVal, const char *serial, const char *mlb,
                              const char *bootUuid, const char *apfsUuid)
{
    uint8_t ecidBytes[8];
    x1e_ean::writeLe64(ecidBytes, ecidVal);
    x1e_ean::DeviceKeyInput in;
    in.ecid = ecidBytes;
    in.ecidLen = sizeof(ecidBytes);
    in.serial = reinterpret_cast<const uint8_t *>(serial);
    in.serialLen = strlen(serial);
    in.mlb = reinterpret_cast<const uint8_t *>(mlb);
    in.mlbLen = strlen(mlb);
    in.bootUuid = reinterpret_cast<const uint8_t *>(bootUuid);
    in.bootUuidLen = strlen(bootUuid);
    in.apfsUuid = reinterpret_cast<const uint8_t *>(apfsUuid);
    in.apfsUuidLen = strlen(apfsUuid);
    x1e_ean::DerivedKeys keys;
    x1e_ean::deriveDeviceKeys(in, keys);
    return keys;
}

void testCryptoKats()
{
    // 1. CRC32 ("123456789" -> 0xCBF43926)
    const uint8_t crcIn[] = "123456789";
    assert(x1e_ean::crc32(crcIn, 9u) == 0xCBF43926u);

    // 2. SHA-256 KAT ("abc")
    static const uint8_t kSha256Abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    uint8_t digest[32] = {};
    x1e_ean::Sha256 s;
    s.update(reinterpret_cast<const uint8_t *>("abc"), 3u);
    s.final(digest);
    assert(memcmp(digest, kSha256Abc, 32u) == 0);

    // SHA-256 empty string
    static const uint8_t kSha256Empty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    s.init();
    s.final(digest);
    assert(memcmp(digest, kSha256Empty, 32u) == 0);

    // 3. RFC 4231 HMAC-SHA256 Test Case 2 (key = "Jefe", data = "what do ya want for nothing?")
    static const uint8_t kHmacTc2[32] = {
        0x5b,0xdc,0xc1,0x46,0xbf,0x60,0x75,0x4e,0x6a,0x04,0x24,0x26,0x08,0x95,0x75,0xc7,
        0x5a,0x00,0x3f,0x08,0x9d,0x27,0x39,0x83,0x9d,0xec,0x58,0xb9,0x64,0xec,0x38,0x43
    };
    x1e_ean::hmacSha256(reinterpret_cast<const uint8_t *>("Jefe"), 4u,
                        reinterpret_cast<const uint8_t *>("what do ya want for nothing?"), 28u,
                        digest);
    assert(memcmp(digest, kHmacTc2, 32u) == 0);

    // 4. RFC 5869 HKDF-SHA256 Test Case 1
    uint8_t ikm[22];
    memset(ikm, 0x0b, sizeof(ikm));
    const uint8_t salt[13] = { 0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c };
    const uint8_t info[10] = { 0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9 };
    uint8_t prk[32] = {};
    uint8_t okm[42] = {};
    x1e_ean::hkdfExtract(salt, sizeof(salt), ikm, sizeof(ikm), prk);
    static const uint8_t kExpectedPrk[32] = {
        0x07,0x77,0x09,0x36,0x2c,0x2e,0x32,0xdf,0x0d,0xdc,0x3f,0x0d,0xc4,0x7b,0xba,0x63,
        0x90,0xb6,0xc7,0x3b,0xb5,0x0f,0x9c,0x31,0x22,0xec,0x84,0x4a,0xd7,0xc2,0xb3,0xe5
    };
    assert(memcmp(prk, kExpectedPrk, 32u) == 0);
    assert(x1e_ean::hkdfExpand(prk, info, sizeof(info), okm, sizeof(okm)));
    static const uint8_t kExpectedOkm[42] = {
        0x3c,0xb2,0x5f,0x25,0xfa,0xac,0xd5,0x7a,0x90,0x43,0x4f,0x64,0xd0,0x36,0x2f,0x2a,
        0x2d,0x2d,0x0a,0x90,0xcf,0x1a,0x5a,0x4c,0x5d,0xb0,0x2d,0x56,0xec,0xc4,0xc5,0xbf,
        0x34,0x00,0x72,0x08,0xd5,0xb8,0x87,0x18,0x58,0x65
    };
    assert(memcmp(okm, kExpectedOkm, sizeof(okm)) == 0);

    // 5. NIST FIPS-197 Appendix C.3 AES-256 block KAT + NIST SP 800-38A F.5.5 AES-256-CTR KAT
    const uint8_t fipsKey[32] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,
        0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f
    };
    const uint8_t fipsPt[16] = {
        0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff
    };
    const uint8_t fipsCt[16] = {
        0x8e,0xa2,0xb7,0xca,0x51,0x67,0x45,0xbf,0xea,0xfc,0x49,0x90,0x4b,0x49,0x60,0x89
    };
    uint8_t rk[240], blkOut[16];
    aes256KeyExpand(fipsKey, rk);
    aes256EncryptBlockWithRk(rk, fipsPt, blkOut);
    assert(memcmp(blkOut, fipsCt, 16u) == 0);

    const uint8_t ctrKey[32] = {
        0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
        0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4
    };
    const uint8_t ctrIv[16] = {
        0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff
    };
    const uint8_t ctrPt[32] = {
        0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
        0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51
    };
    const uint8_t ctrExp[32] = {
        0x60,0x1e,0xc3,0x13,0x77,0x57,0x89,0xa5,0xb7,0xa7,0xf5,0x04,0xbb,0xf3,0xd2,0x28,
        0xf4,0x43,0xe3,0xca,0x4d,0x62,0xb5,0x9a,0xca,0x84,0xe9,0x90,0xca,0xca,0xf5,0xc5
    };
    uint8_t ctrOut[32] = {}, ctrDec[32] = {};
    assert(hostAes256Ctr(ctrKey, ctrIv, ctrPt, ctrOut, 32u, nullptr) == 0);
    assert(memcmp(ctrOut, ctrExp, 32u) == 0);
    assert(hostAes256Ctr(ctrKey, ctrIv, ctrOut, ctrDec, 32u, nullptr) == 0);
    assert(memcmp(ctrDec, ctrPt, 32u) == 0);

    // 6. Constant-time ctEqual
    const uint8_t a[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    uint8_t b[16];
    memcpy(b, a, 16u);
    assert(x1e_ean::ctEqual(a, b, 16u));
    assert(x1e_ean::ctEqual(a, b, 0u));
    b[0] ^= 0x01u;
    assert(!x1e_ean::ctEqual(a, b, 16u));
    b[0] ^= 0x01u;
    b[7] ^= 0x80u;
    assert(!x1e_ean::ctEqual(a, b, 16u));
    b[7] ^= 0x80u;
    b[15] ^= 0x01u;
    assert(!x1e_ean::ctEqual(a, b, 16u));
}

void testZeroOneMaxEntriesAndOverflow()
{
    HostRng rng;
    MockDisk disk;
    auto keys = makeKeys(0x1122334455667788ULL, "C02TEST00001", "C02MLB00000000001",
                         "11111111-2222-3333-4444-555555555555",
                         "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE");
    x1e_ean::CryptoOps crypto{ &hostAes256Ctr, &hostRandomBytes, &rng };
    x1e_ean::SlotIoOps io{ &mockReadSlot, &mockWriteSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_ean::kSlotBytes);
    std::vector<uint8_t> plainBuf(x1e_ean::kMaxPayloadBytes);

    x1e_ean::StoreState store;
    store.init(kHostAlloc);
    x1e_ean::PersistController ctrl;
    ctrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);

    // 0 entries persist & reload
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0);
    assert(ctrl.activeSlot() == 0);
    assert(ctrl.generation() == 1);

    {
        x1e_ean::StoreState rebootStore;
        rebootStore.init(kHostAlloc);
        x1e_ean::PersistController rebootCtrl;
        rebootCtrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
        assert(rebootCtrl.loadBestSlot(rebootStore));
        assert(rebootStore.entryCount() == 0);
        assert(rebootCtrl.generation() == 1);
        rebootStore.clear();
    }

    // 1 entry (160 KiB max blob ceiling) + verify ciphertext does NOT contain plaintext
    std::vector<uint8_t> bigBlob(x1e_ean::kMaxEntryBlob);
    for (size_t i = 0; i < bigBlob.size(); ++i) {
        bigBlob[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xffu);
    }
    const char marker[] = "SUPER_SECRET_ICLOUD_CONTINUATION_KEY_MARKER_1234";
    memcpy(bigBlob.data() + 1024, marker, sizeof(marker));
    assert(store.write(0x4b534b31u, bigBlob.data(), static_cast<uint32_t>(bigBlob.size())) == 0);
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0);
    assert(ctrl.activeSlot() == 1);
    assert(ctrl.generation() == 2);

    // Ensure plaintext marker does not appear anywhere in raw disk slot
    const auto &rawSlot = disk.slots[1];
    for (size_t i = 0; i + sizeof(marker) <= rawSlot.size(); ++i) {
        assert(memcmp(rawSlot.data() + i, marker, sizeof(marker) - 1u) != 0);
    }

    // Single-entry > 160 KiB must be rejected without modifying store
    std::vector<uint8_t> tooBig(x1e_ean::kMaxEntryBlob + 1u, 0xAB);
    assert(store.write(0x9999u, tooBig.data(), static_cast<uint32_t>(tooBig.size())) == -2);

    // Total payload > kMaxPayloadBytes must be rejected without modifying store
    assert(store.write(0x4b534b32u, bigBlob.data(), static_cast<uint32_t>(bigBlob.size())) == -3);
    assert(store.entryCount() == 1);
    assert(store.getSize(0x4b534b31u) == x1e_ean::kMaxEntryBlob);

    // Reload 160 KiB entry across simulated reboot
    {
        x1e_ean::StoreState rebootStore;
        rebootStore.init(kHostAlloc);
        x1e_ean::PersistController rebootCtrl;
        rebootCtrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
        assert(rebootCtrl.loadBestSlot(rebootStore));
        assert(rebootStore.entryCount() == 1);
        assert(rebootStore.getSize(0x4b534b31u) == x1e_ean::kMaxEntryBlob);
        std::vector<uint8_t> readBack(x1e_ean::kMaxEntryBlob);
        assert(rebootStore.read(0x4b534b31u, readBack.data(), static_cast<uint32_t>(readBack.size())) == 0);
        assert(readBack == bigBlob);
        rebootStore.clear();
    }

    // 32 entries + 33rd entry rejection + zero-length entry
    store.clear();
    for (uint32_t i = 0; i < x1e_ean::kMaxEntries; ++i) {
        std::vector<uint8_t> payload(i == 0 ? 0u : (17u + i * 3u));
        for (size_t j = 0; j < payload.size(); ++j) {
            payload[j] = static_cast<uint8_t>((i * 19u + j) & 0xffu);
        }
        assert(store.write(0x1000u + i, payload.empty() ? nullptr : payload.data(),
                           static_cast<uint32_t>(payload.size())) == 0);
    }
    assert(store.entryCount() == x1e_ean::kMaxEntries);
    const uint8_t extra = 0x55;
    assert(store.write(0x2000u, &extra, 1u) == -3); // 33rd key rejected

    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0);
    {
        x1e_ean::StoreState rebootStore;
        rebootStore.init(kHostAlloc);
        x1e_ean::PersistController rebootCtrl;
        rebootCtrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
        assert(rebootCtrl.loadBestSlot(rebootStore));
        assert(rebootStore.entryCount() == x1e_ean::kMaxEntries);
        assert(rebootStore.getSize(0x1000u) == 0u);
        assert(rebootStore.read(0x1000u, nullptr, 0u) == 0);
        for (uint32_t i = 1; i < x1e_ean::kMaxEntries; ++i) {
            const uint32_t expLen = 17u + i * 3u;
            assert(rebootStore.getSize(0x1000u + i) == expLen);
            std::vector<uint8_t> got(expLen);
            assert(rebootStore.read(0x1000u + i, got.data(), expLen) == 0);
            for (size_t j = 0; j < expLen; ++j) {
                assert(got[j] == static_cast<uint8_t>((i * 19u + j) & 0xffu));
            }
        }
        rebootStore.clear();
    }
    store.clear();
}

void testPingPong100AndIvUniqueness()
{
    HostRng rng;
    MockDisk disk;
    auto keys = makeKeys(0xDEADBEEFCAFEBABEULL, "C02PINGPONG1", "C02MLBPINGPONG01",
                         "12345678-1234-1234-1234-1234567890AB",
                         "FEDCBA98-7654-3210-FEDC-BA9876543210");
    x1e_ean::CryptoOps crypto{ &hostAes256Ctr, &hostRandomBytes, &rng };
    x1e_ean::SlotIoOps io{ &mockReadSlot, &mockWriteSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_ean::kSlotBytes);
    std::vector<uint8_t> plainBuf(x1e_ean::kMaxPayloadBytes);

    x1e_ean::StoreState store;
    store.init(kHostAlloc);
    x1e_ean::PersistController ctrl;
    ctrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);

    std::set<std::array<uint8_t, 16>> seenIvs;
    for (uint32_t iter = 1; iter <= 100u; ++iter) {
        uint8_t val[32];
        for (size_t j = 0; j < sizeof(val); ++j) {
            val[j] = static_cast<uint8_t>((iter + j * 7u) & 0xffu);
        }
        assert(store.write(0x414B5331u, val, sizeof(val)) == 0);
        ctrl.markDirty();
        assert(ctrl.flushIfDirty(store) == 0);
        const int32_t expectedSlot = static_cast<int32_t>((iter - 1u) & 1u);
        assert(ctrl.activeSlot() == expectedSlot);
        assert(ctrl.generation() == iter);

        std::array<uint8_t, 16> iv{};
        memcpy(iv.data(), disk.slots[expectedSlot].data() + 0x20u, 16u);
        assert(seenIvs.insert(iv).second); // Every write must have a unique 128-bit IV
    }
    assert(seenIvs.size() == 100u);
    assert(disk.writeCalls == 100u);
    assert(disk.flushCalls == 100u);

    // Reload should pick Slot 1 (gen=100)
    x1e_ean::StoreState rebootStore;
    rebootStore.init(kHostAlloc);
    x1e_ean::PersistController rebootCtrl;
    rebootCtrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(rebootCtrl.loadBestSlot(rebootStore));
    assert(rebootCtrl.activeSlot() == 1);
    assert(rebootCtrl.generation() == 100u);
    uint8_t got[32] = {};
    assert(rebootStore.read(0x414B5331u, got, sizeof(got)) == 0);
    for (size_t j = 0; j < sizeof(got); ++j) {
        assert(got[j] == static_cast<uint8_t>((100u + j * 7u) & 0xffu));
    }
    rebootStore.clear();
    store.clear();
}

void testTearRollbackAndDualCorruptionAndWrongKey()
{
    HostRng rng;
    MockDisk disk;
    auto keys = makeKeys(0x0102030405060708ULL, "C02TEARTEST1", "C02MLBTEARTEST01",
                         "00001111-2222-3333-4444-555566667777",
                         "99998888-7777-6666-5555-444433332222");
    x1e_ean::CryptoOps crypto{ &hostAes256Ctr, &hostRandomBytes, &rng };
    x1e_ean::SlotIoOps io{ &mockReadSlot, &mockWriteSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_ean::kSlotBytes);
    std::vector<uint8_t> plainBuf(x1e_ean::kMaxPayloadBytes);

    x1e_ean::StoreState store;
    store.init(kHostAlloc);
    x1e_ean::PersistController ctrl;
    ctrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);

    const uint8_t v1[] = "generation-1-good-token";
    const uint8_t v2[] = "generation-2-newer-token";
    assert(store.write(0x1111u, v1, sizeof(v1)) == 0);
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0); // Slot 0, gen=1
    assert(store.write(0x1111u, v2, sizeof(v2)) == 0);
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0); // Slot 1, gen=2

    const std::vector<uint8_t> origSlot1 = disk.slots[1];

    auto verifyRollbackToGen1 = [&](x1e_ean::SlotStatus expectedSlot1Err) {
        x1e_ean::StoreState rStore;
        rStore.init(kHostAlloc);
        x1e_ean::PersistController rCtrl;
        rCtrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
        x1e_ean::SlotStatus st[2] = {};
        assert(rCtrl.loadBestSlot(rStore, st));
        assert(st[0] == x1e_ean::SlotStatus::kOk);
        assert(st[1] == expectedSlot1Err);
        assert(rCtrl.activeSlot() == 0);
        assert(rCtrl.generation() == 1);
        uint8_t buf[64] = {};
        assert(rStore.read(0x1111u, buf, sizeof(buf)) == 0);
        assert(memcmp(buf, v1, sizeof(v1)) == 0);
        rStore.clear();
    };

    // (a) Header magic tear on Slot 1
    disk.slots[1] = origSlot1;
    disk.slots[1][0] ^= 0xffu;
    verifyRollbackToGen1(x1e_ean::SlotStatus::kBadMagic);

    // (b) Header CRC32 tear on Slot 1
    disk.slots[1] = origSlot1;
    disk.slots[1][0x7Cu] ^= 0x01u;
    verifyRollbackToGen1(x1e_ean::SlotStatus::kHeaderCrcMismatch);

    // (c) Ciphertext byte flip -> payload CRC32 mismatch
    disk.slots[1] = origSlot1;
    disk.slots[1][x1e_ean::kHeaderBytes + 4u] ^= 0x40u;
    verifyRollbackToGen1(x1e_ean::SlotStatus::kPayloadCrcMismatch);

    // (d) Forged ciphertext WITH recomputed payloadCrc32 + headerCrc32 -> caught by HMAC-SHA256!
    disk.slots[1] = origSlot1;
    disk.slots[1][x1e_ean::kHeaderBytes + 4u] ^= 0x40u;
    const uint32_t payloadLen = x1e_ean::readLe32(disk.slots[1].data() + 0x1Cu);
    const uint32_t newPayloadCrc = x1e_ean::crc32(disk.slots[1].data() + x1e_ean::kHeaderBytes, payloadLen);
    x1e_ean::writeLe32(disk.slots[1].data() + 0x60u, newPayloadCrc);
    const uint32_t newHdrCrc = x1e_ean::crc32(disk.slots[1].data(), 0x7Cu);
    x1e_ean::writeLe32(disk.slots[1].data() + 0x7Cu, newHdrCrc);
    verifyRollbackToGen1(x1e_ean::SlotStatus::kMacMismatch);

    // (e) Forged MAC bitflip WITH recomputed headerCrc32 -> caught by HMAC-SHA256!
    disk.slots[1] = origSlot1;
    disk.slots[1][0x40u] ^= 0x80u;
    x1e_ean::writeLe32(disk.slots[1].data() + 0x7Cu, x1e_ean::crc32(disk.slots[1].data(), 0x7Cu));
    verifyRollbackToGen1(x1e_ean::SlotStatus::kMacMismatch);

    // (f) Cross-machine wrong keys rejected (change each binding component individually)
    disk.slots[1] = origSlot1;
    const x1e_ean::DerivedKeys wrongKeys[] = {
        makeKeys(0x0102030405060709ULL, "C02TEARTEST1", "C02MLBTEARTEST01", "00001111-2222-3333-4444-555566667777", "99998888-7777-6666-5555-444433332222"),
        makeKeys(0x0102030405060708ULL, "C02TEARTEST2", "C02MLBTEARTEST01", "00001111-2222-3333-4444-555566667777", "99998888-7777-6666-5555-444433332222"),
        makeKeys(0x0102030405060708ULL, "C02TEARTEST1", "C02MLBTEARTEST02", "00001111-2222-3333-4444-555566667777", "99998888-7777-6666-5555-444433332222"),
        makeKeys(0x0102030405060708ULL, "C02TEARTEST1", "C02MLBTEARTEST01", "00001111-2222-3333-4444-555566667778", "99998888-7777-6666-5555-444433332222"),
        makeKeys(0x0102030405060708ULL, "C02TEARTEST1", "C02MLBTEARTEST01", "00001111-2222-3333-4444-555566667777", "99998888-7777-6666-5555-444433332223"),
    };
    for (const auto &wk : wrongKeys) {
        x1e_ean::StoreState rStore;
        rStore.init(kHostAlloc);
        x1e_ean::PersistController rCtrl;
        rCtrl.init(kHostAlloc, wk, crypto, io, slotBuf.data(), plainBuf.data(), true);
        x1e_ean::SlotStatus st[2] = {};
        assert(!rCtrl.loadBestSlot(rStore, st));
        assert(st[0] == x1e_ean::SlotStatus::kKeyMismatch);
        assert(st[1] == x1e_ean::SlotStatus::kKeyMismatch);
        assert(rStore.entryCount() == 0);
        rStore.clear();
    }

    // (g) Both slots corrupt -> safe empty store
    disk.slots[0][0] ^= 0xffu;
    disk.slots[1][0] ^= 0xffu;
    {
        x1e_ean::StoreState rStore;
        rStore.init(kHostAlloc);
        x1e_ean::PersistController rCtrl;
        rCtrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
        assert(!rCtrl.loadBestSlot(rStore));
        assert(rStore.entryCount() == 0);
        assert(rCtrl.activeSlot() == -1);
        assert(rCtrl.generation() == 0);
        auto st = rCtrl.stats(rStore);
        assert(st.loaded);
        assert(!st.dirty);
        rStore.clear();
    }

    store.clear();
}

void testSwapEraseAndSleepBusyDeferral()
{
    HostRng rng;
    MockDisk disk;
    auto keys = makeKeys(0xCAFEBABE12345678ULL, "C02SLEEPTEST", "C02MLBSLEEPTEST1",
                         "AAAAAAAA-1111-2222-3333-444444444444",
                         "BBBBBBBB-5555-6666-7777-888888888888");
    x1e_ean::CryptoOps crypto{ &hostAes256Ctr, &hostRandomBytes, &rng };
    x1e_ean::SlotIoOps io{ &mockReadSlot, &mockWriteSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_ean::kSlotBytes);
    std::vector<uint8_t> plainBuf(x1e_ean::kMaxPayloadBytes);

    x1e_ean::StoreState store;
    store.init(kHostAlloc);
    x1e_ean::PersistController ctrl;
    ctrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);

    const uint8_t aVal[] = "key-alpha";
    const uint8_t bVal[] = "key-beta-longer";
    assert(store.write(10u, aVal, sizeof(aVal)) == 0);
    assert(store.write(20u, bVal, sizeof(bVal)) == 0);
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0);

    // Swap 10 <-> 20 and no-op swaps
    assert(!store.swap(10u, 10u));
    assert(!store.swap(99u, 100u));
    assert(store.swap(10u, 20u));
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0);

    // One-sided swap (20 -> 30 where 30 does not exist) + erase(10)
    assert(store.swap(20u, 30u));
    assert(store.erase(10u));
    assert(!store.erase(10u)); // already erased
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0);
    assert(ctrl.generation() == 3);

    // Verify swap & erase survived reboot
    {
        x1e_ean::StoreState rStore;
        rStore.init(kHostAlloc);
        x1e_ean::PersistController rCtrl;
        rCtrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
        assert(rCtrl.loadBestSlot(rStore));
        assert(rStore.entryCount() == 1);
        assert(rStore.read(10u, nullptr, 0u) == -1);
        assert(rStore.read(20u, nullptr, 0u) == -1);
        uint8_t buf[32] = {};
        assert(rStore.read(30u, buf, sizeof(buf)) == 0);
        assert(memcmp(buf, aVal, sizeof(aVal)) == 0);
        rStore.clear();
    }

    // Sleep EBUSY deferral + post-wake flush state machine
    disk.suspended = true;
    const uint8_t s1[] = "written-during-sleep-1";
    const uint8_t s2[] = "written-during-sleep-2";
    assert(store.write(40u, s1, sizeof(s1)) == 0);
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == static_cast<int>(x1e_ean::kEanErrBusy));
    assert(ctrl.isDirty());
    assert(ctrl.lastErr() == static_cast<int>(x1e_ean::kEanErrBusy));
    assert(ctrl.generation() == 3); // Disk generation unchanged while suspended

    assert(store.write(50u, s2, sizeof(s2)) == 0);
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == static_cast<int>(x1e_ean::kEanErrBusy));
    assert(ctrl.isDirty());

    // Wake NVMe -> post-wake sync flushes both pending writes atomically
    disk.suspended = false;
    assert(ctrl.flushIfDirty(store, /*isSleepSync=*/true) == 0);
    assert(!ctrl.isDirty());
    assert(ctrl.lastErr() == 0);
    assert(ctrl.generation() == 4);
    auto st = ctrl.stats(store);
    assert(st.sleepSyncs == 1);
    assert(st.writes == 4);
    assert(st.flushes == 4);

    // Reboot after wake flush -> both sleep-deferred keys present
    {
        x1e_ean::StoreState rStore;
        rStore.init(kHostAlloc);
        x1e_ean::PersistController rCtrl;
        rCtrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
        assert(rCtrl.loadBestSlot(rStore));
        assert(rStore.entryCount() == 3);
        uint8_t b1[32] = {}, b2[32] = {};
        assert(rStore.read(40u, b1, sizeof(b1)) == 0);
        assert(rStore.read(50u, b2, sizeof(b2)) == 0);
        assert(memcmp(b1, s1, sizeof(s1)) == 0);
        assert(memcmp(b2, s2, sizeof(s2)) == 0);
        rStore.clear();
    }

    store.clear();
}

void testDualSlotIoErrorFailClosed()
{
    HostRng rng;
    MockDisk disk;
    auto keys = makeKeys(0x4242424242424242ULL, "C02EIOTEST01", "C02MLBEIOTEST001",
                         "CCCCCCCC-1111-2222-3333-444444444444",
                         "DDDDDDDD-5555-6666-7777-888888888888");
    x1e_ean::CryptoOps crypto{ &hostAes256Ctr, &hostRandomBytes, &rng };
    x1e_ean::SlotIoOps io{ &mockReadSlot, &mockWriteSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_ean::kSlotBytes);
    std::vector<uint8_t> plainBuf(x1e_ean::kMaxPayloadBytes);

    // Seed valid Slot 0 (gen=1) on disk.
    x1e_ean::StoreState store;
    store.init(kHostAlloc);
    x1e_ean::PersistController ctrl;
    ctrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    const uint8_t origVal[] = "must-never-be-overwritten-on-eio";
    assert(store.write(0x7777u, origVal, sizeof(origVal)) == 0);
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0);
    assert(ctrl.generation() == 1);
    const std::vector<uint8_t> savedSlot0 = disk.slots[0];
    const uint32_t writesBefore = disk.writeCalls;

    // P2-1: Reboot with transient dual-slot EIO -> fail-closed to read-only RAM mode.
    struct IoErrDisk {
        MockDisk *backing;
        int errMask; // bit0=slot0 EIO, bit1=slot1 EIO
    };
    auto readWithErr = [](uint32_t slotIndex, void *buf, uint32_t bytes, void *ctx) -> int {
        auto *ed = static_cast<IoErrDisk *>(ctx);
        if (ed->errMask & (1 << slotIndex)) return 5; // EIO
        return mockReadSlot(slotIndex, buf, bytes, ed->backing);
    };
    auto writeWithErr = [](uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush, void *ctx) -> int {
        auto *ed = static_cast<IoErrDisk *>(ctx);
        return mockWriteSlot(slotIndex, buf, bytes, flush, ed->backing);
    };

    IoErrDisk errDisk{ &disk, 0x3 }; // both Slot 0 and Slot 1 return EIO
    x1e_ean::SlotIoOps errIo{ readWithErr, writeWithErr, &errDisk };
    {
        x1e_ean::StoreState rStore;
        rStore.init(kHostAlloc);
        x1e_ean::PersistController rCtrl;
        rCtrl.init(kHostAlloc, keys, crypto, errIo, slotBuf.data(), plainBuf.data(), true);
        x1e_ean::SlotStatus st[2] = {};
        assert(!rCtrl.loadBestSlot(rStore, st));
        assert(st[0] == x1e_ean::SlotStatus::kIoError);
        assert(st[1] == x1e_ean::SlotStatus::kIoError);
        assert(!rCtrl.isNvmeReady());
        assert(rCtrl.lastErr() == 5);
        auto ps = rCtrl.stats(rStore);
        assert(!ps.loaded);
        assert(!ps.nvmeReady);
        assert(!ps.dirty);

        // Subsequent RAM writes must NEVER overwrite the untouched on-disk Slot 0.
        const uint8_t newVal[] = "ram-only-after-eio";
        assert(rStore.write(0x8888u, newVal, sizeof(newVal)) == 0);
        rCtrl.markDirty();
        assert(rCtrl.flushIfDirty(rStore) == 0);
        assert(disk.writeCalls == writesBefore);
        assert(disk.slots[0] == savedSlot0);
        assert(!rCtrl.stats(rStore).dirty);
        rStore.clear();
    }

    // Single-slot EIO (Slot 1 EIO, Slot 0 readable & valid) must still recover Slot 0 cleanly.
    errDisk.errMask = 0x2;
    {
        x1e_ean::StoreState rStore;
        rStore.init(kHostAlloc);
        x1e_ean::PersistController rCtrl;
        rCtrl.init(kHostAlloc, keys, crypto, errIo, slotBuf.data(), plainBuf.data(), true);
        x1e_ean::SlotStatus st[2] = {};
        assert(rCtrl.loadBestSlot(rStore, st));
        assert(st[0] == x1e_ean::SlotStatus::kOk);
        assert(st[1] == x1e_ean::SlotStatus::kIoError);
        assert(rCtrl.isNvmeReady());
        assert(rCtrl.generation() == 1);
        uint8_t got[64] = {};
        assert(rStore.read(0x7777u, got, sizeof(got)) == 0);
        assert(memcmp(got, origVal, sizeof(origVal)) == 0);
        rStore.clear();
    }
    store.clear();
}

void testNxsbValidationAndHostWriteClamp()
{
    constexpr uint64_t kIscFirst = 2000000ULL;
    constexpr uint64_t kIscLast = kIscFirst + 501ULL * 2048ULL - 1ULL; // exactly 501 MiB
    constexpr uint64_t kLogRingFirst = kIscLast - 2047ULL;             // last 1 MiB (2048 LBAs)

    uint8_t blk0[512] = {};
    uint64_t endLba = 0;
    bool sawNxsb = false;

    // 1. Non-NXSB (erased/unformatted iSC LBA 0) -> passes with sawNxsb=false.
    memset(blk0, 0xff, sizeof(blk0));
    assert(x1e_ean::validateIscNxsbEndBefore(blk0, kIscFirst, kLogRingFirst, &endLba, &sawNxsb));
    assert(!sawNxsb);

    // 2. Valid 500 MiB APFS NXSB (4096 B blocks, 128000 blocks = 1,024,000 sectors) -> ends at kLogRingFirst - 1.
    memset(blk0, 0, sizeof(blk0));
    x1e_ean::writeLe32(blk0 + 32u, x1e_ean::kApfsNxsbMagic);
    x1e_ean::writeLe32(blk0 + 36u, 4096u);
    x1e_ean::writeLe64(blk0 + 40u, 128000ULL);
    assert(x1e_ean::validateIscNxsbEndBefore(blk0, kIscFirst, kLogRingFirst, &endLba, &sawNxsb));
    assert(sawNxsb);
    assert(endLba == kLogRingFirst - 1ULL);

    // 3. Oversized APFS NXSB overlapping kLogRingFirst by 1 APFS block -> rejected!
    x1e_ean::writeLe64(blk0 + 40u, 128001ULL);
    assert(!x1e_ean::validateIscNxsbEndBefore(blk0, kIscFirst, kLogRingFirst, &endLba, &sawNxsb));
    assert(sawNxsb);

    // 4. Malformed NXSB (zero block count, non-power-of-2 block size, u64 overflow) -> rejected!
    x1e_ean::writeLe64(blk0 + 40u, 0ULL);
    assert(!x1e_ean::validateIscNxsbEndBefore(blk0, kIscFirst, kLogRingFirst));
    x1e_ean::writeLe32(blk0 + 36u, 3000u);
    x1e_ean::writeLe64(blk0 + 40u, 100ULL);
    assert(!x1e_ean::validateIscNxsbEndBefore(blk0, kIscFirst, kLogRingFirst));
    x1e_ean::writeLe32(blk0 + 36u, 4096u);
    x1e_ean::writeLe64(blk0 + 40u, UINT64_MAX);
    assert(!x1e_ean::validateIscNxsbEndBefore(blk0, kIscFirst, kLogRingFirst));

    // 5. Host write isolation clamp: iSC host writes capped at kLogRingFirst - 1.
    assert(x1e_ean::clampIscHostWriteLastLba(kIscFirst, kIscLast, kLogRingFirst) == kLogRingFirst - 1ULL);
    // Inside 500 MiB iSC container -> allowed.
    assert(x1e_ean::isHostIscWriteAllowed(kIscFirst, 8u, kIscFirst, kIscLast, kLogRingFirst));
    assert(x1e_ean::isHostIscWriteAllowed(kLogRingFirst - 8u, 8u, kIscFirst, kIscLast, kLogRingFirst));
    // Straddling into kLogRingFirst -> blocked.
    assert(!x1e_ean::isHostIscWriteAllowed(kLogRingFirst - 1u, 2u, kIscFirst, kIscLast, kLogRingFirst));
    // Hitting kLogRingFirst or EAN Slot A / Slot B -> blocked.
    assert(!x1e_ean::isHostIscWriteAllowed(kLogRingFirst, 1u, kIscFirst, kIscLast, kLogRingFirst));
    assert(!x1e_ean::isHostIscWriteAllowed(kLogRingFirst + 1024u, 512u, kIscFirst, kIscLast, kLogRingFirst));
    assert(!x1e_ean::isHostIscWriteAllowed(kIscLast, 1u, kIscFirst, kIscLast, kLogRingFirst));
    // Outside iSC (main macOS APFS partition) -> unaffected / allowed.
    assert(x1e_ean::isHostIscWriteAllowed(kIscLast + 1u, 128u, kIscFirst, kIscLast, kLogRingFirst));
    assert(x1e_ean::isHostIscWriteAllowed(1000000ULL, 128u, kIscFirst, kIscLast, kLogRingFirst));
}

void testNonPersistentModeDirtyZero()
{
    HostRng rng;
    MockDisk disk;
    auto keys = makeKeys(0x1111111111111111ULL, "C02NOPERSIST", "C02MLBNOPERSIST1",
                         "11111111-1111-1111-1111-111111111111",
                         "22222222-2222-2222-2222-222222222222");
    x1e_ean::CryptoOps crypto{ &hostAes256Ctr, &hostRandomBytes, &rng };
    x1e_ean::SlotIoOps io{ &mockReadSlot, &mockWriteSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_ean::kSlotBytes);
    std::vector<uint8_t> plainBuf(x1e_ean::kMaxPayloadBytes);

    x1e_ean::StoreState store;
    store.init(kHostAlloc);
    x1e_ean::PersistController ctrl;
    ctrl.init(kHostAlloc, keys, crypto, io, slotBuf.data(), plainBuf.data(), /*persistEnabled=*/false);

    const uint8_t v[] = "in-memory-only";
    assert(store.write(1u, v, sizeof(v)) == 0);
    ctrl.markDirty();
    assert(ctrl.flushIfDirty(store) == 0);
    assert(disk.writeCalls == 0);
    const auto st = ctrl.stats(store);
    assert(!st.persistEnabled);
    assert(!st.nvmeReady);
    assert(!st.dirty);
    assert(st.entries == 1);
    store.clear();
}

} // namespace

int main()
{
    testCryptoKats();
    testZeroOneMaxEntriesAndOverflow();
    testPingPong100AndIvUniqueness();
    testTearRollbackAndDualCorruptionAndWrongKey();
    testSwapEraseAndSleepBusyDeferral();
    testDualSlotIoErrorFailClosed();
    testNxsbValidationAndHostWriteClamp();
    testNonPersistentModeDirtyZero();
    std::printf("test_ean_store_host: ALL PASS\n");
    return 0;
}
