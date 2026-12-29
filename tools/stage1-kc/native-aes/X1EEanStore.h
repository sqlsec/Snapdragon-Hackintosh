// SPDX-License-Identifier: APSL-2.0
//
// X1EEanStore.h: Clean-room, self-contained C++17 persistent A/B encrypted store
// for AppleNVMeEAN backing data on Snapdragon X Elite (X1E80100).
//
// Design invariants:
//   - Zero IOKit/XNU header dependencies (compiles identically in kernel and host ASan/UBSan tests).
//   - Zero floating-point or SIMD instructions (-mgeneral-regs-only safe).
//   - Encrypt-then-MAC: AES-256-CTR (128-bit random IV per write) + HMAC-SHA256 over
//     header[0x00..0x3F] || ciphertext[0..payloadBytes-1], plus IEEE CRC32 for header & payload.
//   - Device-bound key derivation via RFC 5869 HKDF-SHA256 over immutable ADT identity fields.
//   - Dual-slot A/B Ping-Pong (2 x 256 KiB) with monotonic generation counter for crash/power-loss
//     atomicity and single-slot tear rollback.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace x1e_ean {

constexpr uint32_t kSectorBytes = 512u;
constexpr uint32_t kSlotSectors = 512u;
constexpr uint32_t kSlotBytes = kSectorBytes * kSlotSectors; // 262144 B (256 KiB)
constexpr uint32_t kHeaderBytes = 128u;
constexpr uint32_t kMaxPayloadBytes = kSlotBytes - kHeaderBytes; // 262016 B
constexpr uint32_t kMaxEntries = 32u;
constexpr uint32_t kMaxEntryBlob = 160u * 1024u; // 160 KiB single-key ceiling
constexpr uint32_t kSlotCount = 2u;

// ASCII "X1EEAN01" in little-endian u64 representation.
constexpr uint64_t kSlotMagic = 0x31304E4145453158ULL;
constexpr uint16_t kFormatVersion = 1u;
constexpr uint16_t kFlagEncrypted = 1u << 0;

constexpr uint32_t kEanErrBusy = 16u; // POSIX EBUSY (kept header-independent)

struct __attribute__((packed)) SlotHeader {
    uint64_t magic;              // 0x00: kSlotMagic ("X1EEAN01")
    uint16_t version;            // 0x08: kFormatVersion (1)
    uint16_t flags;              // 0x0A: kFlagEncrypted
    uint32_t headerSize;         // 0x0C: 128
    uint64_t generation;         // 0x10: strictly monotonic >= 1
    uint32_t entryCount;         // 0x18: 0..kMaxEntries
    uint32_t payloadBytes;       // 0x1C: 0..kMaxPayloadBytes
    uint8_t  iv[16];             // 0x20: 128-bit per-write random AES-CTR IV
    uint8_t  keyFingerprint[16]; // 0x30: HMAC-SHA256(macKey, "x1e-ean-fp-v1")[0..15]
    uint8_t  hmacSha256[32];     // 0x40: HMAC-SHA256(macKey, header[0x00..0x3F] || ciphertext)
    uint32_t payloadCrc32;       // 0x60: IEEE CRC32(ciphertext[0..payloadBytes-1])
    uint8_t  reserved[24];       // 0x64..0x7B: zero-filled
    uint32_t headerCrc32;        // 0x7C: IEEE CRC32(header[0x00..0x7B])
};
static_assert(sizeof(SlotHeader) == kHeaderBytes, "SlotHeader must be 128 bytes");

struct __attribute__((packed)) PlainEntryHeader {
    uint32_t key;
    uint32_t length;
    uint32_t flags;
    uint32_t reserved;
};
static_assert(sizeof(PlainEntryHeader) == 16u, "PlainEntryHeader must be 16 bytes");

enum class SlotStatus : int {
    kOk = 0,
    kBadMagic = 1,
    kBadVersion = 2,
    kBadBounds = 3,
    kHeaderCrcMismatch = 4,
    kPayloadCrcMismatch = 5,
    kKeyMismatch = 6,
    kMacMismatch = 7,
    kCryptoError = 8,
    kCorruptPayload = 9,
    kNoMemory = 10,
    kIoError = 11,
};

struct DerivedKeys {
    uint8_t encKey[32] = {};
    uint8_t macKey[32] = {};
    uint8_t fingerprint[16] = {};
};

struct DeviceKeyInput {
    const uint8_t *ecid = nullptr;
    size_t ecidLen = 0;
    const uint8_t *serial = nullptr;
    size_t serialLen = 0;
    const uint8_t *mlb = nullptr;
    size_t mlbLen = 0;
    const uint8_t *bootUuid = nullptr;
    size_t bootUuidLen = 0;
    const uint8_t *apfsUuid = nullptr;
    size_t apfsUuidLen = 0;
};

struct Allocator {
    void *(*allocFn)(size_t bytes) = nullptr;
    void (*freeFn)(void *ptr, size_t bytes) = nullptr;
};

struct CryptoOps {
    // AES-256-CTR (128-bit big-endian counter increment). Returns 0 on success.
    int (*aes256Ctr)(const uint8_t key[32], const uint8_t iv[16],
                     const uint8_t *in, uint8_t *out, size_t len, void *ctx) = nullptr;
    // Fill `len` cryptographically random bytes. Returns 0 on success.
    int (*randomBytes)(uint8_t *out, size_t len, void *ctx) = nullptr;
    void *ctx = nullptr;
};

struct SlotIoOps {
    int (*readSlot)(uint32_t slotIndex, void *buf, uint32_t bytes, void *ctx) = nullptr;
    int (*writeSlot)(uint32_t slotIndex, const void *buf, uint32_t bytes, bool flush, void *ctx) = nullptr;
    void *ctx = nullptr;
};

inline void secureZero(void *ptr, size_t len)
{
    if (!ptr || len == 0)
        return;
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (len--) {
        *p++ = 0;
    }
}

inline bool ctEqual(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

inline uint32_t alignUp4(uint32_t n)
{
    return (n + 3u) & ~3u;
}

inline uint16_t readLe16(const uint8_t *p)
{
    return static_cast<uint16_t>(
        static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8));
}

inline uint32_t readLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t readLe64(const uint8_t *p)
{
    return static_cast<uint64_t>(readLe32(p)) |
           (static_cast<uint64_t>(readLe32(p + 4)) << 32);
}

inline void writeLe16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

inline void writeLe32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline void writeLe64(uint8_t *p, uint64_t v)
{
    writeLe32(p, static_cast<uint32_t>(v & 0xffffffffu));
    writeLe32(p + 4, static_cast<uint32_t>((v >> 32) & 0xffffffffu));
}

inline uint32_t readBe32(const uint8_t *p)
{
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline void writeBe32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>((v >> 24) & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[3] = static_cast<uint8_t>(v & 0xffu);
}

inline uint32_t rotr32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

// IEEE 802.3 CRC32 (nibble-table accelerated, 64 B table, zero heap).
inline uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t len)
{
    static constexpr uint32_t kNibbleTable[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i) {
        c ^= data[i];
        c = (c >> 4) ^ kNibbleTable[c & 0x0fu];
        c = (c >> 4) ^ kNibbleTable[c & 0x0fu];
    }
    return ~c;
}

inline uint32_t crc32(const uint8_t *data, size_t len)
{
    return crc32Update(0u, data, len);
}

// RFC 6234 SHA-256 (integer-only, zero heap, scrubs internal state on final()).
class Sha256 {
public:
    static constexpr size_t kDigestBytes = 32u;
    static constexpr size_t kBlockBytes = 64u;

    Sha256() { init(); }

    void init()
    {
        h_[0] = 0x6a09e667u;
        h_[1] = 0xbb67ae85u;
        h_[2] = 0x3c6ef372u;
        h_[3] = 0xa54ff53au;
        h_[4] = 0x510e527fu;
        h_[5] = 0x9b05688cu;
        h_[6] = 0x1f83d9abu;
        h_[7] = 0x5be0cd19u;
        totalBytes_ = 0;
        bufLen_ = 0;
    }

    void update(const uint8_t *data, size_t len)
    {
        if (!data || len == 0)
            return;
        totalBytes_ += len;
        size_t off = 0;
        if (bufLen_ > 0) {
            const size_t take = (kBlockBytes - bufLen_ < len) ? (kBlockBytes - bufLen_) : len;
            memcpy(buf_ + bufLen_, data, take);
            bufLen_ += take;
            off += take;
            if (bufLen_ == kBlockBytes) {
                compress(buf_);
                bufLen_ = 0;
            }
        }
        while (off + kBlockBytes <= len) {
            compress(data + off);
            off += kBlockBytes;
        }
        if (off < len) {
            bufLen_ = len - off;
            memcpy(buf_, data + off, bufLen_);
        }
    }

    void final(uint8_t out[kDigestBytes])
    {
        const uint64_t totalBits = totalBytes_ * 8ULL;
        buf_[bufLen_++] = 0x80u;
        if (bufLen_ > 56u) {
            while (bufLen_ < kBlockBytes)
                buf_[bufLen_++] = 0;
            compress(buf_);
            bufLen_ = 0;
        }
        while (bufLen_ < 56u)
            buf_[bufLen_++] = 0;
        writeBe32(buf_ + 56, static_cast<uint32_t>(totalBits >> 32));
        writeBe32(buf_ + 60, static_cast<uint32_t>(totalBits & 0xffffffffu));
        compress(buf_);

        for (size_t i = 0; i < 8u; ++i) {
            writeBe32(out + i * 4u, h_[i]);
        }
        secureZero(h_, sizeof(h_));
        secureZero(buf_, sizeof(buf_));
        totalBytes_ = 0;
        bufLen_ = 0;
    }

private:
    uint32_t h_[8] = {};
    uint8_t buf_[kBlockBytes] = {};
    uint64_t totalBytes_ = 0;
    size_t bufLen_ = 0;

    __attribute__((noinline)) void compress(const uint8_t block[kBlockBytes])
    {
        static constexpr uint32_t kK[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
            0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
            0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
            0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
            0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
            0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };

        uint32_t w[64];
        for (size_t i = 0; i < 16u; ++i) {
            w[i] = readBe32(block + i * 4u);
        }
        for (size_t i = 16u; i < 64u; ++i) {
            const uint32_t s0 = rotr32(w[i - 15], 7u) ^ rotr32(w[i - 15], 18u) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr32(w[i - 2], 17u) ^ rotr32(w[i - 2], 19u) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];

        for (size_t i = 0; i < 64u; ++i) {
            const uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
            const uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        h_[5] += f;
        h_[6] += g;
        h_[7] += h;
        secureZero(w, sizeof(w));
    }
};

// RFC 2104 HMAC-SHA256.
class HmacSha256 {
public:
    static constexpr size_t kDigestBytes = Sha256::kDigestBytes;

    void init(const uint8_t *key, size_t keyLen)
    {
        uint8_t kBlock[Sha256::kBlockBytes] = {};
        if (key && keyLen > Sha256::kBlockBytes) {
            Sha256 kh;
            kh.update(key, keyLen);
            kh.final(kBlock);
        } else if (key && keyLen > 0) {
            memcpy(kBlock, key, keyLen);
        }

        uint8_t ipad[Sha256::kBlockBytes];
        for (size_t i = 0; i < Sha256::kBlockBytes; ++i) {
            ipad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x36u);
            opad_[i] = static_cast<uint8_t>(kBlock[i] ^ 0x5cu);
        }
        inner_.init();
        inner_.update(ipad, sizeof(ipad));
        secureZero(kBlock, sizeof(kBlock));
        secureZero(ipad, sizeof(ipad));
    }

    void update(const uint8_t *data, size_t len)
    {
        inner_.update(data, len);
    }

    void final(uint8_t out[kDigestBytes])
    {
        uint8_t innerDigest[kDigestBytes];
        inner_.final(innerDigest);

        Sha256 outer;
        outer.update(opad_, sizeof(opad_));
        outer.update(innerDigest, sizeof(innerDigest));
        outer.final(out);

        secureZero(innerDigest, sizeof(innerDigest));
        secureZero(opad_, sizeof(opad_));
    }

private:
    Sha256 inner_;
    uint8_t opad_[Sha256::kBlockBytes] = {};
};

inline void hmacSha256(const uint8_t *key, size_t keyLen,
                       const uint8_t *data, size_t dataLen,
                       uint8_t out[HmacSha256::kDigestBytes])
{
    HmacSha256 h;
    h.init(key, keyLen);
    h.update(data, dataLen);
    h.final(out);
}

// RFC 5869 HKDF-SHA256 Extract & Expand (up to 255 * 32 bytes; used for 32-byte keys).
inline void hkdfExtract(const uint8_t *salt, size_t saltLen,
                        const uint8_t *ikm, size_t ikmLen,
                        uint8_t prk[32])
{
    static const uint8_t kZeroSalt[32] = {};
    if (!salt || saltLen == 0) {
        hmacSha256(kZeroSalt, sizeof(kZeroSalt), ikm, ikmLen, prk);
    } else {
        hmacSha256(salt, saltLen, ikm, ikmLen, prk);
    }
}

inline bool hkdfExpand(const uint8_t prk[32],
                       const uint8_t *info, size_t infoLen,
                       uint8_t *okm, size_t okmLen)
{
    if (okmLen == 0)
        return true;
    if (!okm || okmLen > 255u * 32u)
        return false;

    uint8_t prev[32] = {};
    size_t prevLen = 0;
    size_t written = 0;
    uint8_t counter = 1u;

    while (written < okmLen) {
        HmacSha256 h;
        h.init(prk, 32u);
        if (prevLen > 0)
            h.update(prev, prevLen);
        if (info && infoLen > 0)
            h.update(info, infoLen);
        h.update(&counter, 1u);
        h.final(prev);
        prevLen = 32u;

        const size_t take = (okmLen - written < 32u) ? (okmLen - written) : 32u;
        memcpy(okm + written, prev, take);
        written += take;
        ++counter;
    }
    secureZero(prev, sizeof(prev));
    return true;
}

// Streaming HKDF-SHA256 derivation over immutable ADT identity fields.
// Missing optional fields encode cleanly as zero-length tagged entries (deterministic, null-safe).
inline void deriveDeviceKeys(const DeviceKeyInput &in, DerivedKeys &out)
{
    static const uint8_t kSalt[] = "X1EEAN-KDF-SALT-v1";
    HmacSha256 extract;
    extract.init(kSalt, sizeof(kSalt) - 1u);

    auto feedField = [&](const char *tag, const uint8_t *bytes, size_t len) {
        const size_t tagLen = strlen(tag);
        uint8_t lenLe[4];
        writeLe32(lenLe, static_cast<uint32_t>(len));
        extract.update(reinterpret_cast<const uint8_t *>(tag), tagLen);
        extract.update(lenLe, sizeof(lenLe));
        if (bytes && len > 0) {
            extract.update(bytes, len);
        }
    };

    feedField("ecid:", in.ecid, in.ecid ? in.ecidLen : 0u);
    feedField("serial:", in.serial, in.serial ? in.serialLen : 0u);
    feedField("mlb:", in.mlb, in.mlb ? in.mlbLen : 0u);
    feedField("boot:", in.bootUuid, in.bootUuid ? in.bootUuidLen : 0u);
    feedField("apfs:", in.apfsUuid, in.apfsUuid ? in.apfsUuidLen : 0u);

    uint8_t prk[32];
    extract.final(prk);

    static const uint8_t kEncInfo[] = "x1e-ean-enc-v1";
    static const uint8_t kMacInfo[] = "x1e-ean-mac-v1";
    static const uint8_t kFpMsg[] = "x1e-ean-fp-v1";

    (void)hkdfExpand(prk, kEncInfo, sizeof(kEncInfo) - 1u, out.encKey, sizeof(out.encKey));
    (void)hkdfExpand(prk, kMacInfo, sizeof(kMacInfo) - 1u, out.macKey, sizeof(out.macKey));

    uint8_t fpFull[32];
    hmacSha256(out.macKey, sizeof(out.macKey), kFpMsg, sizeof(kFpMsg) - 1u, fpFull);
    memcpy(out.fingerprint, fpFull, sizeof(out.fingerprint));

    secureZero(prk, sizeof(prk));
    secureZero(fpFull, sizeof(fpFull));
}

// Helper for callers implementing CryptoOps::aes256Ctr from a single-block AES-256 encryptor.
using Aes256EncryptBlockFn = int (*)(const uint8_t key[32], const uint8_t in[16],
                                     uint8_t out[16], void *ctx);

inline int aes256CtrWithBlockFn(const uint8_t key[32], const uint8_t iv[16],
                                const uint8_t *in, uint8_t *out, size_t len,
                                Aes256EncryptBlockFn blockFn, void *ctx)
{
    if (!blockFn)
        return -1;
    uint8_t ctr[16];
    uint8_t ks[16];
    memcpy(ctr, iv, 16u);
    int rc = 0;
    for (size_t off = 0; off < len; off += 16u) {
        rc = blockFn(key, ctr, ks, ctx);
        if (rc != 0)
            break;
        const size_t chunk = (len - off < 16u) ? (len - off) : 16u;
        for (size_t i = 0; i < chunk; ++i) {
            out[off + i] = static_cast<uint8_t>(in[off + i] ^ ks[i]);
        }
        for (int i = 15; i >= 0; --i) {
            if (++ctr[i] != 0)
                break;
        }
    }
    secureZero(ctr, sizeof(ctr));
    secureZero(ks, sizeof(ks));
    return rc;
}

// In-memory AppleNVMeEAN table backed by caller-provided allocator.
class StoreState {
public:
    struct Entry {
        uint8_t *data = nullptr;
        uint32_t key = 0;
        uint32_t length = 0;
        uint32_t allocSize = 0;
        bool used = false;
    };

    void init(const Allocator &alloc)
    {
        alloc_ = alloc;
        for (auto &e : entries_) {
            e = Entry{};
        }
    }

    void clear()
    {
        for (auto &e : entries_) {
            if (e.data) {
                secureZero(e.data, e.allocSize);
                if (alloc_.freeFn)
                    alloc_.freeFn(e.data, e.allocSize);
                e.data = nullptr;
            }
            e.used = false;
            e.key = 0;
            e.length = 0;
            e.allocSize = 0;
        }
    }

    uint32_t entryCount() const
    {
        uint32_t n = 0;
        for (const auto &e : entries_) {
            if (e.used)
                ++n;
        }
        return n;
    }

    uint32_t packedPayloadBytes() const
    {
        uint32_t total = 0;
        for (const auto &e : entries_) {
            if (e.used) {
                total += static_cast<uint32_t>(sizeof(PlainEntryHeader)) + alignUp4(e.length);
            }
        }
        return total;
    }

    const Entry *find(uint32_t key) const
    {
        for (const auto &e : entries_) {
            if (e.used && e.key == key)
                return &e;
        }
        return nullptr;
    }

    Entry *find(uint32_t key)
    {
        for (auto &e : entries_) {
            if (e.used && e.key == key)
                return &e;
        }
        return nullptr;
    }

    uint32_t getSize(uint32_t key) const
    {
        const Entry *e = find(key);
        return e ? e->length : 0u;
    }

    // Returns 0 on success, -1 if not found, -2 on bad arg.
    int read(uint32_t key, void *buffer, uint32_t length) const
    {
        const Entry *e = find(key);
        if (!e)
            return -1;
        if (length > 0 && !buffer)
            return -2;
        const uint32_t copyLen = (length < e->length) ? length : e->length;
        if (copyLen > 0 && e->data) {
            memcpy(buffer, e->data, copyLen);
        }
        return 0;
    }

    // Returns 0 on success, -2 bad arg, -3 no space / capacity exceeded, -4 no memory.
    int write(uint32_t key, const void *buffer, uint32_t length)
    {
        if (length > kMaxEntryBlob || (length > 0 && !buffer))
            return -2;
        if (!alloc_.allocFn || !alloc_.freeFn)
            return -4;

        Entry *existing = find(key);
        const uint32_t curBytes = packedPayloadBytes();
        const uint32_t oldEntryBytes = existing
            ? (static_cast<uint32_t>(sizeof(PlainEntryHeader)) + alignUp4(existing->length))
            : 0u;
        const uint32_t newEntryBytes = static_cast<uint32_t>(sizeof(PlainEntryHeader)) + alignUp4(length);

        if (curBytes - oldEntryBytes + newEntryBytes > kMaxPayloadBytes)
            return -3;

        Entry *slot = existing;
        if (!slot) {
            for (auto &cand : entries_) {
                if (!cand.used) {
                    slot = &cand;
                    break;
                }
            }
            if (!slot)
                return -3;
        }

        uint8_t *copy = nullptr;
        uint32_t copyAlloc = 0;
        if (length > 0) {
            copyAlloc = length;
            copy = static_cast<uint8_t *>(alloc_.allocFn(copyAlloc));
            if (!copy)
                return -4;
            memcpy(copy, buffer, length);
        }

        if (slot->data) {
            secureZero(slot->data, slot->allocSize);
            alloc_.freeFn(slot->data, slot->allocSize);
        }
        slot->used = true;
        slot->key = key;
        slot->length = length;
        slot->data = copy;
        slot->allocSize = copyAlloc;
        return 0;
    }

    // Swaps keys a and b. Returns true iff state actually changed.
    bool swap(uint32_t a, uint32_t b)
    {
        if (a == b)
            return false;
        Entry *ea = find(a);
        Entry *eb = find(b);
        if (!ea && !eb)
            return false;
        if (ea)
            ea->key = b;
        if (eb)
            eb->key = a;
        return true;
    }

    // Erases key. Returns true iff key existed and was removed.
    bool erase(uint32_t key)
    {
        Entry *e = find(key);
        if (!e)
            return false;
        if (e->data) {
            secureZero(e->data, e->allocSize);
            if (alloc_.freeFn)
                alloc_.freeFn(e->data, e->allocSize);
            e->data = nullptr;
        }
        e->used = false;
        e->key = 0;
        e->length = 0;
        e->allocSize = 0;
        return true;
    }

    // Packs all used entries into caller-provided `plainOut` (capacity >= kMaxPayloadBytes).
    bool pack(uint8_t *plainOut, size_t plainCap, uint32_t &outEntries, uint32_t &outBytes) const
    {
        if (!plainOut || plainCap < kMaxPayloadBytes)
            return false;
        uint32_t off = 0;
        uint32_t count = 0;
        for (const auto &e : entries_) {
            if (!e.used)
                continue;
            const uint32_t padded = alignUp4(e.length);
            if (off + sizeof(PlainEntryHeader) + padded > plainCap)
                return false;
            writeLe32(plainOut + off + 0u, e.key);
            writeLe32(plainOut + off + 4u, e.length);
            writeLe32(plainOut + off + 8u, 0u);
            writeLe32(plainOut + off + 12u, 0u);
            off += static_cast<uint32_t>(sizeof(PlainEntryHeader));
            if (e.length > 0 && e.data) {
                memcpy(plainOut + off, e.data, e.length);
            }
            for (uint32_t p = e.length; p < padded; ++p) {
                plainOut[off + p] = 0;
            }
            off += padded;
            ++count;
        }
        outEntries = count;
        outBytes = off;
        return true;
    }

    // Unpacks TLV payload into a clean table. On error, leaves table cleared.
    SlotStatus unpack(const uint8_t *plainIn, uint32_t expectedEntries, uint32_t payloadBytes)
    {
        if (expectedEntries > kMaxEntries || payloadBytes > kMaxPayloadBytes)
            return SlotStatus::kBadBounds;

        // Pass 1: validate entire TLV stream before mutating state.
        uint32_t seenKeys[kMaxEntries] = {};
        uint32_t off = 0;
        for (uint32_t i = 0; i < expectedEntries; ++i) {
            if (off + sizeof(PlainEntryHeader) > payloadBytes)
                return SlotStatus::kCorruptPayload;
            const uint32_t key = readLe32(plainIn + off + 0u);
            const uint32_t len = readLe32(plainIn + off + 4u);
            const uint32_t flags = readLe32(plainIn + off + 8u);
            const uint32_t rsvd = readLe32(plainIn + off + 12u);
            if (len > kMaxEntryBlob || flags != 0u || rsvd != 0u)
                return SlotStatus::kCorruptPayload;
            for (uint32_t j = 0; j < i; ++j) {
                if (seenKeys[j] == key)
                    return SlotStatus::kCorruptPayload;
            }
            seenKeys[i] = key;
            const uint32_t padded = alignUp4(len);
            if (off + sizeof(PlainEntryHeader) + padded > payloadBytes)
                return SlotStatus::kCorruptPayload;
            off += static_cast<uint32_t>(sizeof(PlainEntryHeader)) + padded;
        }
        if (off != payloadBytes)
            return SlotStatus::kCorruptPayload;

        // Pass 2: replace entries.
        clear();
        off = 0;
        for (uint32_t i = 0; i < expectedEntries; ++i) {
            const uint32_t key = readLe32(plainIn + off + 0u);
            const uint32_t len = readLe32(plainIn + off + 4u);
            off += static_cast<uint32_t>(sizeof(PlainEntryHeader));
            const int rc = write(key, len ? (plainIn + off) : nullptr, len);
            if (rc != 0) {
                clear();
                return (rc == -4) ? SlotStatus::kNoMemory : SlotStatus::kCorruptPayload;
            }
            off += alignUp4(len);
        }
        return SlotStatus::kOk;
    }

    // Move entries from another StoreState without reallocating buffers.
    void adoptFrom(StoreState &other)
    {
        clear();
        for (size_t i = 0; i < kMaxEntries; ++i) {
            entries_[i] = other.entries_[i];
            other.entries_[i] = Entry{};
        }
    }

private:
    Allocator alloc_{};
    Entry entries_[kMaxEntries] = {};
};

// Serializes an already-packed plaintext payload into a full 256 KiB encrypted & authenticated slot.
inline SlotStatus serializeSlotFromPlain(const uint8_t *plainBuf,
                                         uint32_t entryCount,
                                         uint32_t payloadBytes,
                                         uint64_t generation,
                                         const DerivedKeys &keys,
                                         const CryptoOps &crypto,
                                         uint8_t *slotOut)
{
    if (!slotOut || entryCount > kMaxEntries || payloadBytes > kMaxPayloadBytes || generation == 0)
        return SlotStatus::kBadBounds;
    if (!crypto.aes256Ctr || !crypto.randomBytes)
        return SlotStatus::kCryptoError;

    memset(slotOut, 0, kSlotBytes);

    uint8_t iv[16] = {};
    if (crypto.randomBytes(iv, sizeof(iv), crypto.ctx) != 0) {
        return SlotStatus::kCryptoError;
    }

    // Header bytes [0x00..0x3F] covered by HMAC-SHA256.
    writeLe64(slotOut + 0x00u, kSlotMagic);
    writeLe16(slotOut + 0x08u, kFormatVersion);
    writeLe16(slotOut + 0x0Au, kFlagEncrypted);
    writeLe32(slotOut + 0x0Cu, kHeaderBytes);
    writeLe64(slotOut + 0x10u, generation);
    writeLe32(slotOut + 0x18u, entryCount);
    writeLe32(slotOut + 0x1Cu, payloadBytes);
    memcpy(slotOut + 0x20u, iv, 16u);
    memcpy(slotOut + 0x30u, keys.fingerprint, 16u);

    // Encrypt plaintext -> ciphertext at slotOut + kHeaderBytes.
    uint8_t *cipherOut = slotOut + kHeaderBytes;
    if (payloadBytes > 0) {
        if (crypto.aes256Ctr(keys.encKey, iv, plainBuf, cipherOut, payloadBytes, crypto.ctx) != 0) {
            secureZero(iv, sizeof(iv));
            memset(slotOut, 0, kSlotBytes);
            return SlotStatus::kCryptoError;
        }
    }

    // Encrypt-then-MAC: HMAC-SHA256(macKey, header[0x00..0x3F] || ciphertext[0..payloadBytes-1]).
    HmacSha256 mac;
    mac.init(keys.macKey, sizeof(keys.macKey));
    mac.update(slotOut, 0x40u);
    if (payloadBytes > 0) {
        mac.update(cipherOut, payloadBytes);
    }
    mac.final(slotOut + 0x40u);

    // Payload CRC32 + Header CRC32 (over [0x00..0x7B]).
    const uint32_t payloadCrc = crc32(cipherOut, payloadBytes);
    writeLe32(slotOut + 0x60u, payloadCrc);
    // reserved[0x64..0x7B] already zeroed.
    const uint32_t headerCrc = crc32(slotOut, 0x7Cu);
    writeLe32(slotOut + 0x7Cu, headerCrc);

    secureZero(iv, sizeof(iv));
    return SlotStatus::kOk;
}

struct ParsedSlotMeta {
    uint64_t generation = 0;
    uint32_t entryCount = 0;
    uint32_t payloadBytes = 0;
    uint8_t iv[16] = {};
};

// Validates and decrypts a 256 KiB slot into `outState` using caller-supplied `plainScratch` (>= kMaxPayloadBytes).
// Always scrubs `plainScratch` before returning.
inline SlotStatus deserializeSlot(const uint8_t *slotBuf,
                                  const DerivedKeys &keys,
                                  const CryptoOps &crypto,
                                  uint8_t *plainScratch,
                                  size_t plainScratchCap,
                                  StoreState &outState,
                                  ParsedSlotMeta *metaOut = nullptr)
{
    if (!slotBuf || !plainScratch || plainScratchCap < kMaxPayloadBytes)
        return SlotStatus::kBadBounds;
    if (!crypto.aes256Ctr)
        return SlotStatus::kCryptoError;

    const uint64_t magic = readLe64(slotBuf + 0x00u);
    if (magic != kSlotMagic)
        return SlotStatus::kBadMagic;

    const uint16_t version = readLe16(slotBuf + 0x08u);
    const uint16_t flags = readLe16(slotBuf + 0x0Au);
    const uint32_t headerSize = readLe32(slotBuf + 0x0Cu);
    if (version != kFormatVersion || flags != kFlagEncrypted || headerSize != kHeaderBytes)
        return SlotStatus::kBadVersion;

    const uint64_t generation = readLe64(slotBuf + 0x10u);
    const uint32_t entryCount = readLe32(slotBuf + 0x18u);
    const uint32_t payloadBytes = readLe32(slotBuf + 0x1Cu);
    if (generation == 0 || entryCount > kMaxEntries || payloadBytes > kMaxPayloadBytes)
        return SlotStatus::kBadBounds;

    // Header CRC32 check (covers 0x00..0x7B).
    const uint32_t storedHdrCrc = readLe32(slotBuf + 0x7Cu);
    if (crc32(slotBuf, 0x7Cu) != storedHdrCrc)
        return SlotStatus::kHeaderCrcMismatch;

    // Reserved bytes must be zero.
    for (uint32_t i = 0x64u; i < 0x7Cu; ++i) {
        if (slotBuf[i] != 0)
            return SlotStatus::kHeaderCrcMismatch;
    }

    // Payload CRC32 check.
    const uint8_t *cipher = slotBuf + kHeaderBytes;
    const uint32_t storedPayloadCrc = readLe32(slotBuf + 0x60u);
    if (crc32(cipher, payloadBytes) != storedPayloadCrc)
        return SlotStatus::kPayloadCrcMismatch;

    // Device key fingerprint check (constant time).
    if (!ctEqual(slotBuf + 0x30u, keys.fingerprint, 16u))
        return SlotStatus::kKeyMismatch;

    // Encrypt-then-MAC verification (constant time).
    uint8_t expectedMac[32];
    HmacSha256 mac;
    mac.init(keys.macKey, sizeof(keys.macKey));
    mac.update(slotBuf, 0x40u);
    if (payloadBytes > 0) {
        mac.update(cipher, payloadBytes);
    }
    mac.final(expectedMac);
    const bool macOk = ctEqual(expectedMac, slotBuf + 0x40u, 32u);
    secureZero(expectedMac, sizeof(expectedMac));
    if (!macOk)
        return SlotStatus::kMacMismatch;

    // Decrypt ciphertext into plainScratch.
    if (payloadBytes > 0) {
        if (crypto.aes256Ctr(keys.encKey, slotBuf + 0x20u, cipher, plainScratch, payloadBytes, crypto.ctx) != 0) {
            secureZero(plainScratch, payloadBytes);
            return SlotStatus::kCryptoError;
        }
    }

    const SlotStatus unpackSt = outState.unpack(plainScratch, entryCount, payloadBytes);
    if (payloadBytes > 0) {
        secureZero(plainScratch, payloadBytes);
    }
    if (unpackSt != SlotStatus::kOk)
        return unpackSt;

    if (metaOut) {
        metaOut->generation = generation;
        metaOut->entryCount = entryCount;
        metaOut->payloadBytes = payloadBytes;
        memcpy(metaOut->iv, slotBuf + 0x20u, 16u);
    }
    return SlotStatus::kOk;
}

struct PersistStats {
    bool persistEnabled = false;
    bool nvmeReady = false;
    bool loaded = false;
    int32_t activeSlot = -1;
    uint64_t generation = 0;
    uint32_t entries = 0;
    uint32_t payloadBytes = 0;
    uint64_t writes = 0;
    uint64_t flushes = 0;
    uint64_t sleepSyncs = 0;
    bool dirty = false;
    int32_t lastErr = 0;
};

// Pure A/B persistence controller (lock-free internal logic; caller supplies thread synchronization).
// Used directly by both kernel X1EEAN and host unit tests so sleep/wake EBUSY deferral and
// Ping-Pong state transitions are 100% shared and verified.
class PersistController {
public:
    void init(const Allocator &alloc,
              const DerivedKeys &keys,
              const CryptoOps &crypto,
              const SlotIoOps &io,
              uint8_t *slotBuf,
              uint8_t *plainBuf,
              bool persistEnabled)
    {
        alloc_ = alloc;
        keys_ = keys;
        crypto_ = crypto;
        io_ = io;
        slotBuf_ = slotBuf;
        plainBuf_ = plainBuf;
        persistEnabled_ = persistEnabled;
        nvmeReady_ = persistEnabled && io_.readSlot != nullptr && io_.writeSlot != nullptr;
        loaded_ = false;
        activeSlot_ = -1;
        generation_ = 0;
        dirtySeq_ = 0;
        flushedSeq_ = 0;
        writes_ = 0;
        flushes_ = 0;
        sleepSyncs_ = 0;
        lastErr_ = 0;
    }

    void setIo(const SlotIoOps &io)
    {
        io_ = io;
        nvmeReady_ = persistEnabled_ && io_.readSlot != nullptr && io_.writeSlot != nullptr;
    }

    void scrubKeys()
    {
        secureZero(&keys_, sizeof(keys_));
    }

    // Loads both Slot A (0) and Slot B (1) sequentially using single slotBuf_/plainBuf_,
    // adopting the valid slot with the highest generation.
    // P1-3: heap-allocates temporary StoreState via alloc_ to keep ARM64 stack frames < 1 KiB.
    // P2-1: if ALL slots fail with I/O error (SlotStatus::kIoError), fail-closed (nvmeReady_=false)
    //       so subsequent writes stay in-memory and never overwrite potentially valid on-disk slots.
    bool loadBestSlot(StoreState &store, SlotStatus *slotStatuses = nullptr)
    {
        if (!nvmeReady_ || !slotBuf_ || !plainBuf_ || !alloc_.allocFn || !alloc_.freeFn) {
            loaded_ = false;
            return false;
        }

        auto *cand = static_cast<StoreState *>(alloc_.allocFn(sizeof(StoreState)));
        if (!cand) {
            loaded_ = false;
            lastErr_ = -static_cast<int32_t>(SlotStatus::kNoMemory);
            return false;
        }
        memset(cand, 0, sizeof(StoreState));
        cand->init(alloc_);

        store.clear();
        bool haveBest = false;
        int32_t bestSlot = -1;
        uint64_t bestGen = 0;
        uint32_t ioErrCount = 0;

        for (uint32_t s = 0; s < kSlotCount; ++s) {
            const int rrc = io_.readSlot(s, slotBuf_, kSlotBytes, io_.ctx);
            if (rrc != 0) {
                lastErr_ = rrc;
                ++ioErrCount;
                if (slotStatuses)
                    slotStatuses[s] = SlotStatus::kIoError;
                continue;
            }
            ParsedSlotMeta meta{};
            const SlotStatus st = deserializeSlot(slotBuf_, keys_, crypto_,
                                                  plainBuf_, kMaxPayloadBytes, *cand, &meta);
            if (slotStatuses)
                slotStatuses[s] = st;
            if (st == SlotStatus::kOk && (!haveBest || meta.generation > bestGen)) {
                store.adoptFrom(*cand);
                haveBest = true;
                bestSlot = static_cast<int32_t>(s);
                bestGen = meta.generation;
            } else {
                cand->clear();
            }
        }
        cand->clear();
        secureZero(cand, sizeof(StoreState));
        alloc_.freeFn(cand, sizeof(StoreState));

        if (haveBest) {
            activeSlot_ = bestSlot;
            generation_ = bestGen;
            loaded_ = true;
            lastErr_ = 0;
        } else if (ioErrCount == kSlotCount) {
            // Dual-slot I/O error: cannot prove disk is empty — fail-closed to read-only RAM mode.
            store.clear();
            activeSlot_ = -1;
            generation_ = 0;
            loaded_ = false;
            nvmeReady_ = false;
        } else {
            store.clear();
            activeSlot_ = -1;
            generation_ = 0;
            loaded_ = true; // Probed disk cleanly; initialized fresh empty table.
        }
        return haveBest;
    }

    void markDirty()
    {
        ++dirtySeq_;
    }

    uint64_t dirtySeq() const { return dirtySeq_; }
    uint64_t flushedSeq() const { return flushedSeq_; }
    bool isDirty() const { return dirtySeq_ != flushedSeq_; }
    bool isNvmeReady() const { return nvmeReady_; }
    bool isPersistEnabled() const { return persistEnabled_; }
    int32_t activeSlot() const { return activeSlot_; }
    uint64_t generation() const { return generation_; }
    int32_t lastErr() const { return lastErr_; }

    // Encrypts and writes an already-captured plaintext snapshot to the inactive A/B slot.
    // Returns 0 on success, EBUSY (16) if deferred due to sleep, or negative/errno on failure.
    int commitSnapshot(uint64_t snapSeq, uint32_t entryCount, uint32_t payloadBytes,
                       bool isSleepSync = false)
    {
        if (!nvmeReady_ || !slotBuf_ || !plainBuf_) {
            secureZero(plainBuf_, payloadBytes);
            return 0;
        }
        if (snapSeq == flushedSeq_) {
            secureZero(plainBuf_, payloadBytes);
            return 0;
        }

        const uint64_t nextGen = generation_ + 1ULL;
        const uint32_t targetSlot = (activeSlot_ == 0) ? 1u : 0u;

        const SlotStatus serSt = serializeSlotFromPlain(
            plainBuf_, entryCount, payloadBytes, nextGen, keys_, crypto_, slotBuf_);
        secureZero(plainBuf_, payloadBytes);
        if (serSt != SlotStatus::kOk) {
            lastErr_ = -static_cast<int32_t>(serSt);
            return lastErr_;
        }

        const int wrc = io_.writeSlot(targetSlot, slotBuf_, kSlotBytes, /*flush=*/true, io_.ctx);
        if (wrc != 0) {
            // Preserve flushedSeq_ (dirty remains true) so post-wake or next write retries cleanly.
            lastErr_ = wrc;
            return wrc;
        }

        activeSlot_ = static_cast<int32_t>(targetSlot);
        generation_ = nextGen;
        flushedSeq_ = snapSeq;
        ++writes_;
        ++flushes_;
        if (isSleepSync)
            ++sleepSyncs_;
        lastErr_ = 0;
        return 0;
    }

    // Convenience helper for single-threaded callers (host tests): packs `store` and commits if dirty.
    int flushIfDirty(const StoreState &store, bool isSleepSync = false)
    {
        if (!isDirty() || !nvmeReady_)
            return 0;
        uint32_t count = 0, bytes = 0;
        if (!store.pack(plainBuf_, kMaxPayloadBytes, count, bytes)) {
            lastErr_ = -3;
            return -3;
        }
        return commitSnapshot(dirtySeq_, count, bytes, isSleepSync);
    }

    PersistStats stats(uint32_t entries = 0, uint32_t payloadBytes = 0) const
    {
        PersistStats s;
        s.persistEnabled = persistEnabled_;
        s.nvmeReady = nvmeReady_;
        s.loaded = loaded_;
        s.activeSlot = activeSlot_;
        s.generation = generation_;
        s.entries = entries;
        s.payloadBytes = payloadBytes;
        s.writes = writes_;
        s.flushes = flushes_;
        s.sleepSyncs = sleepSyncs_;
        s.dirty = nvmeReady_ && isDirty();
        s.lastErr = lastErr_;
        return s;
    }

    PersistStats stats(const StoreState &store) const
    {
        return stats(store.entryCount(), store.packedPayloadBytes());
    }

private:
    Allocator alloc_{};
    DerivedKeys keys_{};
    CryptoOps crypto_{};
    SlotIoOps io_{};
    uint8_t *slotBuf_ = nullptr;
    uint8_t *plainBuf_ = nullptr;
    bool persistEnabled_ = false;
    bool nvmeReady_ = false;
    bool loaded_ = false;
    int32_t activeSlot_ = -1;
    uint64_t generation_ = 0;
    uint64_t dirtySeq_ = 0;
    uint64_t flushedSeq_ = 0;
    uint64_t writes_ = 0;
    uint64_t flushes_ = 0;
    uint64_t sleepSyncs_ = 0;
    int32_t lastErr_ = 0;
};

// P2-2: Pure iSC APFS container superblock ('NXSB') & host write isolation helpers
// shared between X1ENVMeBlock.cpp and host unit tests.
constexpr uint32_t kApfsNxsbMagic = 0x4253584Eu; // "NXSB" in little-endian

// Inspects the 512-byte first sector of the iSC partition.
// If an APFS NXSB superblock is present at offset 32, verifies that
// iscFirstLba + (nx_block_count * (nx_block_size / 512)) <= reservedTailStartLba.
// Returns false (fail-closed) on malformed NXSB or overlap with the reserved tail.
// If no NXSB magic is present, returns true (caller still enforces partition size bounds).
inline bool validateIscNxsbEndBefore(const uint8_t block0[512],
                                     uint64_t iscFirstLba,
                                     uint64_t reservedTailStartLba,
                                     uint64_t *containerEndLbaOut = nullptr,
                                     bool *sawNxsbOut = nullptr)
{
    if (sawNxsbOut)
        *sawNxsbOut = false;
    if (containerEndLbaOut)
        *containerEndLbaOut = 0;
    if (!block0 || reservedTailStartLba <= iscFirstLba)
        return false;

    const uint32_t magic = readLe32(block0 + 32u);
    if (magic != kApfsNxsbMagic)
        return true;

    if (sawNxsbOut)
        *sawNxsbOut = true;

    const uint32_t blockSize = readLe32(block0 + 36u);
    const uint64_t blockCount = readLe64(block0 + 40u);
    if (blockSize < 512u || blockSize > 65536u || (blockSize & (blockSize - 1u)) != 0u || blockCount == 0u)
        return false;

    const uint64_t sectorsPerBlock = blockSize / 512u;
    const uint64_t maxAllowedSectors = reservedTailStartLba - iscFirstLba;
    if (blockCount > maxAllowedSectors / sectorsPerBlock) {
        if (containerEndLbaOut) {
            if (blockCount <= (UINT64_MAX - iscFirstLba) / sectorsPerBlock)
                *containerEndLbaOut = iscFirstLba + blockCount * sectorsPerBlock - 1ULL;
            else
                *containerEndLbaOut = UINT64_MAX;
        }
        return false;
    }

    const uint64_t totalSectors = blockCount * sectorsPerBlock;
    if (containerEndLbaOut)
        *containerEndLbaOut = iscFirstLba + totalSectors - 1ULL;
    return (iscFirstLba + totalSectors) <= reservedTailStartLba;
}

// Clamps OS/APFS host writes on the iSC partition strictly below reservedTailStartLba
// (kLogRingFirstLba - 1), isolating the trailing 1 MiB (klog ring + EAN A/B slots).
inline uint64_t clampIscHostWriteLastLba(uint64_t iscFirstLba,
                                         uint64_t iscLastLba,
                                         uint64_t reservedTailStartLba)
{
    if (reservedTailStartLba > iscFirstLba && reservedTailStartLba <= iscLastLba)
        return reservedTailStartLba - 1ULL;
    return iscLastLba;
}

inline bool isHostIscWriteAllowed(uint64_t lba,
                                  uint64_t nblks,
                                  uint64_t iscFirstLba,
                                  uint64_t iscLastLba,
                                  uint64_t reservedTailStartLba)
{
    if (nblks == 0u || nblks - 1ULL > UINT64_MAX - lba)
        return false;
    const uint64_t end = lba + nblks - 1ULL;
    // Non-overlapping writes (e.g. main APFS partition) are unaffected.
    if (end < iscFirstLba || lba > iscLastLba)
        return true;
    const uint64_t hostMaxLba = clampIscHostWriteLastLba(iscFirstLba, iscLastLba, reservedTailStartLba);
    return lba >= iscFirstLba && end <= hostMaxLba;
}

} // namespace x1e_ean
