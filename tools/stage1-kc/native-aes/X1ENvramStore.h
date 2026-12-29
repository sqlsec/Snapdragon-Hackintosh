// SPDX-License-Identifier: APSL-2.0
//
// X1ENvramStore.h: Clean-room, self-contained C++17 persistent A/B encrypted store
// and CHRP bank boot-hydrate parser for IODTNVRAM (X1ENVRAM) on Snapdragon X Elite.
//
// Design invariants:
//   - Zero IOKit/XNU header dependencies (compiles identically in kernel and host ASan/UBSan tests).
//   - Zero floating-point or SIMD instructions (-mgeneral-regs-only safe).
//   - Reuses X1EEanStore.h RFC 6234 SHA-256 / RFC 2104 HMAC-SHA256 / RFC 5869 HKDF-SHA256 / CRC32
//     with strict cryptographic domain separation ("X1ENVRAM-KDF-SALT-v1", "X1E-NVRAM-STORE-V1-*",
//     and distinct slot magic "X1ENVR01").
//   - Dual-slot A/B Ping-Pong (2 x 32 KiB) in iSC tail slack [kLogRingFirstLba + 896 .. +1023]
//     with monotonic generation counter, Encrypt-then-MAC, CRC32, and dual-EIO fail-closed guard.
//   - Boot-hydrate parser validates CHRP header checksum & Adler-32 and strictly filters out
//     boot-args (bare or GUID-prefixed) and transient/control variables so live unixnu.toml
//     boot-args are never overwritten by a prior boot.

#pragma once

#include "X1EEanStore.h"

namespace x1e_nvram {

constexpr uint32_t kSectorBytes = 512u;
constexpr uint32_t kSlotSectors = 64u;
constexpr uint32_t kSlotBytes = kSectorBytes * kSlotSectors; // 32768 B (32 KiB)
constexpr uint32_t kHeaderBytes = 128u;
constexpr uint32_t kDefaultBankBytes = 8u * 1024u;           // 8192 B (matches ADT nvram-bank-size)
constexpr uint32_t kMaxBankBytes = 16u * 1024u;              // 16384 B ceiling (< kSlotBytes - kHeaderBytes)
constexpr uint32_t kSlotCount = 2u;
constexpr uint32_t kMaxKeyLen = 255u;
constexpr uint32_t kMaxHydrateValueBytes = 4096u;

static_assert(kHeaderBytes + kMaxBankBytes <= kSlotBytes,
              "Encrypted NVRAM slot must fit header + max bank");

// ASCII "X1ENVR01" in little-endian u64 representation (distinct from X1EEAN01).
constexpr uint64_t kSlotMagic = 0x313052564E453158ULL;
static_assert(kSlotMagic != x1e_ean::kSlotMagic, "NVRAM magic must differ from EAN magic");

constexpr uint16_t kFormatVersion = 1u;
constexpr uint16_t kFlagEncrypted = 1u << 0;
constexpr uint32_t kNvramErrBusy = 16u; // POSIX EBUSY

constexpr char kSystemGuidPrefix[] = "40A0DDD2-77F8-4392-B4A3-1E7304206516:";
constexpr size_t kGuidLen = 36u;

struct __attribute__((packed)) SlotHeader {
    uint64_t magic;              // 0x00: kSlotMagic ("X1ENVR01")
    uint16_t version;            // 0x08: kFormatVersion (1)
    uint16_t flags;              // 0x0A: kFlagEncrypted
    uint32_t headerSize;         // 0x0C: 128
    uint64_t generation;         // 0x10: strictly monotonic >= 1
    uint32_t bankBytes;          // 0x18: 32..kMaxBankBytes (multiple of 16)
    uint32_t reserved0;          // 0x1C: zero
    uint8_t  iv[16];             // 0x20: 128-bit per-write random AES-CTR IV
    uint8_t  keyFingerprint[16]; // 0x30: HMAC-SHA256(macKey, "X1E-NVRAM-STORE-V1-fp")[0..15]
    uint8_t  hmacSha256[32];     // 0x40: HMAC-SHA256(macKey, header[0x00..0x3F] || ciphertext)
    uint32_t payloadCrc32;       // 0x60: IEEE CRC32(ciphertext[0..bankBytes-1])
    uint8_t  reserved[24];       // 0x64..0x7B: zero-filled
    uint32_t headerCrc32;        // 0x7C: IEEE CRC32(header[0x00..0x7B])
};
static_assert(sizeof(SlotHeader) == kHeaderBytes, "NVRAM SlotHeader must be 128 bytes");

using SlotStatus = x1e_ean::SlotStatus;
using DerivedKeys = x1e_ean::DerivedKeys;
using DeviceKeyInput = x1e_ean::DeviceKeyInput;
using CryptoOps = x1e_ean::CryptoOps;
using SlotIoOps = x1e_ean::SlotIoOps;

struct PersistStats {
    bool     persistEnabled = false;
    bool     nvmeReady = false;
    bool     loaded = false;
    int32_t  activeSlot = -1;
    uint64_t generation = 0;
    uint32_t bankBytes = 0;
    uint64_t writes = 0;
    uint64_t flushes = 0;
    uint64_t sleepSyncs = 0;
    uint32_t hydratedKeys = 0;
    uint32_t skippedKeys = 0;
    int32_t  lastErr = 0;
};

// Domain-separated HKDF-SHA256 derivation for X1ENVRAM.
// Uses distinct salt and info strings so encKey/macKey/fingerprint never collide with X1EEAN.
inline void deriveDeviceKeys(const DeviceKeyInput &in, DerivedKeys &out)
{
    static const uint8_t kSalt[] = "X1ENVRAM-KDF-SALT-v1";
    x1e_ean::HmacSha256 extract;
    extract.init(kSalt, sizeof(kSalt) - 1u);

    auto feedField = [&](const char *tag, const uint8_t *bytes, size_t len) {
        const size_t tagLen = strlen(tag);
        uint8_t lenLe[4];
        x1e_ean::writeLe32(lenLe, static_cast<uint32_t>(len));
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

    static const uint8_t kEncInfo[] = "X1E-NVRAM-STORE-V1-enc";
    static const uint8_t kMacInfo[] = "X1E-NVRAM-STORE-V1-mac";
    static const uint8_t kFpMsg[] = "X1E-NVRAM-STORE-V1-fp";

    (void)x1e_ean::hkdfExpand(prk, kEncInfo, sizeof(kEncInfo) - 1u, out.encKey, sizeof(out.encKey));
    (void)x1e_ean::hkdfExpand(prk, kMacInfo, sizeof(kMacInfo) - 1u, out.macKey, sizeof(out.macKey));

    uint8_t fpFull[32];
    x1e_ean::hmacSha256(out.macKey, sizeof(out.macKey), kFpMsg, sizeof(kFpMsg) - 1u, fpFull);
    memcpy(out.fingerprint, fpFull, sizeof(out.fingerprint));

    x1e_ean::secureZero(prk, sizeof(prk));
    x1e_ean::secureZero(fpFull, sizeof(fpFull));
}

inline void computeHeaderMac(const uint8_t macKey[32],
                             const uint8_t headerAuthPrefix[0x40],
                             const uint8_t *ciphertext,
                             uint32_t bankBytes,
                             uint8_t outMac[32])
{
    x1e_ean::HmacSha256 h;
    h.init(macKey, 32u);
    h.update(headerAuthPrefix, 0x40u);
    if (bankBytes > 0u && ciphertext) {
        h.update(ciphertext, bankBytes);
    }
    h.final(outMac);
}

inline int encodeSlot(const DerivedKeys &keys,
                      const CryptoOps &crypto,
                      uint64_t generation,
                      const uint8_t *plainBank,
                      uint32_t bankBytes,
                      uint8_t *slotOut,
                      size_t slotCap)
{
    if (!slotOut || slotCap < kSlotBytes || !crypto.aes256Ctr || !crypto.randomBytes)
        return -1;
    if (generation == 0u || !plainBank || bankBytes < 32u || bankBytes > kMaxBankBytes)
        return -2;

    memset(slotOut, 0, kSlotBytes);

    uint8_t iv[16] = {};
    if (crypto.randomBytes(iv, sizeof(iv), crypto.ctx) != 0)
        return -3;

    uint8_t *cipher = slotOut + kHeaderBytes;
    if (crypto.aes256Ctr(keys.encKey, iv, plainBank, cipher, bankBytes, crypto.ctx) != 0) {
        x1e_ean::secureZero(iv, sizeof(iv));
        x1e_ean::secureZero(slotOut, kSlotBytes);
        return -4;
    }

    x1e_ean::writeLe64(slotOut + 0x00u, kSlotMagic);
    x1e_ean::writeLe16(slotOut + 0x08u, kFormatVersion);
    x1e_ean::writeLe16(slotOut + 0x0Au, kFlagEncrypted);
    x1e_ean::writeLe32(slotOut + 0x0Cu, kHeaderBytes);
    x1e_ean::writeLe64(slotOut + 0x10u, generation);
    x1e_ean::writeLe32(slotOut + 0x18u, bankBytes);
    x1e_ean::writeLe32(slotOut + 0x1Cu, 0u);
    memcpy(slotOut + 0x20u, iv, 16u);
    memcpy(slotOut + 0x30u, keys.fingerprint, 16u);

    uint8_t mac[32];
    computeHeaderMac(keys.macKey, slotOut, cipher, bankBytes, mac);
    memcpy(slotOut + 0x40u, mac, 32u);

    const uint32_t payloadCrc = x1e_ean::crc32(cipher, bankBytes);
    x1e_ean::writeLe32(slotOut + 0x60u, payloadCrc);
    const uint32_t hdrCrc = x1e_ean::crc32(slotOut, 0x7Cu);
    x1e_ean::writeLe32(slotOut + 0x7Cu, hdrCrc);

    x1e_ean::secureZero(iv, sizeof(iv));
    x1e_ean::secureZero(mac, sizeof(mac));
    return 0;
}

inline SlotStatus decodeSlot(const DerivedKeys &keys,
                             const CryptoOps &crypto,
                             const uint8_t *slotIn,
                             size_t slotLen,
                             uint8_t *plainOut,
                             size_t plainCap,
                             uint64_t &outGeneration,
                             uint32_t &outBankBytes)
{
    outGeneration = 0u;
    outBankBytes = 0u;
    if (!slotIn || slotLen < kSlotBytes || !plainOut || plainCap < kMaxBankBytes || !crypto.aes256Ctr)
        return SlotStatus::kBadBounds;

    const uint64_t magic = x1e_ean::readLe64(slotIn + 0x00u);
    if (magic != kSlotMagic)
        return SlotStatus::kBadMagic;

    const uint32_t storedHdrCrc = x1e_ean::readLe32(slotIn + 0x7Cu);
    const uint32_t calcHdrCrc = x1e_ean::crc32(slotIn, 0x7Cu);
    if (storedHdrCrc != calcHdrCrc)
        return SlotStatus::kHeaderCrcMismatch;

    const uint16_t version = x1e_ean::readLe16(slotIn + 0x08u);
    const uint16_t flags = x1e_ean::readLe16(slotIn + 0x0Au);
    const uint32_t hdrSize = x1e_ean::readLe32(slotIn + 0x0Cu);
    if (version != kFormatVersion || flags != kFlagEncrypted || hdrSize != kHeaderBytes)
        return SlotStatus::kBadVersion;

    const uint64_t generation = x1e_ean::readLe64(slotIn + 0x10u);
    const uint32_t bankBytes = x1e_ean::readLe32(slotIn + 0x18u);
    const uint32_t reserved0 = x1e_ean::readLe32(slotIn + 0x1Cu);
    if (generation == 0u || bankBytes < 32u || bankBytes > kMaxBankBytes ||
        (bankBytes % 16u) != 0u || reserved0 != 0u)
        return SlotStatus::kBadBounds;

    if (!x1e_ean::ctEqual(slotIn + 0x30u, keys.fingerprint, 16u))
        return SlotStatus::kKeyMismatch;

    const uint8_t *cipher = slotIn + kHeaderBytes;
    const uint32_t storedPayloadCrc = x1e_ean::readLe32(slotIn + 0x60u);
    if (x1e_ean::crc32(cipher, bankBytes) != storedPayloadCrc)
        return SlotStatus::kPayloadCrcMismatch;

    uint8_t calcMac[32];
    computeHeaderMac(keys.macKey, slotIn, cipher, bankBytes, calcMac);
    const bool macOk = x1e_ean::ctEqual(calcMac, slotIn + 0x40u, 32u);
    x1e_ean::secureZero(calcMac, sizeof(calcMac));
    if (!macOk)
        return SlotStatus::kMacMismatch;

    if (crypto.aes256Ctr(keys.encKey, slotIn + 0x20u, cipher, plainOut, bankBytes, crypto.ctx) != 0) {
        x1e_ean::secureZero(plainOut, bankBytes);
        return SlotStatus::kCryptoError;
    }

    outGeneration = generation;
    outBankBytes = bankBytes;
    return SlotStatus::kOk;
}

// ============================================================================
// CHRP NVRAM bank validation, %XX unescape, and safe boot-hydrate parser
// ============================================================================

inline uint32_t computeAdler32(const uint8_t *data, size_t len)
{
    constexpr uint32_t kMod = 65521u;
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    for (size_t i = 0; i < len; ++i) {
        s1 += data[i];
        if (s1 >= kMod)
            s1 -= kMod;
        s2 += s1;
        if (s2 >= kMod)
            s2 -= kMod;
    }
    return (s2 << 16) | s1;
}

inline uint8_t chrpHeaderChecksum(const uint8_t hdr[16])
{
    uint32_t sum = hdr[0];
    for (size_t i = 2u; i < 16u; ++i) {
        sum += hdr[i];
    }
    while (sum > 255u) {
        sum = (sum & 255u) + (sum >> 8);
    }
    return static_cast<uint8_t>(sum);
}

inline bool validateChrpBankHeader(const uint8_t *bank, size_t bankLen)
{
    if (!bank || bankLen < 32u || bankLen > kMaxBankBytes || (bankLen % 16u) != 0u)
        return false;
    if (bank[0] != 0x70u)
        return false;
    if (chrpHeaderChecksum(bank) != bank[1])
        return false;
    const uint32_t hdrBytes = static_cast<uint32_t>(x1e_ean::readLe16(bank + 2u)) * 16u;
    if (hdrBytes != 32u)
        return false;
    const bool isV1 = (memcmp(bank + 4u, "nvram\0\0\0\0\0\0\0", 12u) == 0);
    const bool isV2 = (memcmp(bank + 4u, "2nvram\0\0\0\0\0\0", 12u) == 0);
    if (!isV1 && !isV2)
        return false;
    const uint32_t storedAdler = x1e_ean::readLe32(bank + 16u);
    const uint32_t calcAdler = computeAdler32(bank + 20u, bankLen - 20u);
    return storedAdler == calcAdler;
}

enum class Partition : uint8_t {
    kCommon = 1u,
    kSystem = 2u,
};

enum class ValueKind : uint8_t {
    kData = 0u,
    kString = 1u,
    kBoolTrue = 2u,
    kBoolFalse = 3u,
};

inline bool isHexChar(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline int hexVal(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

inline bool hasGuidPrefix(const char *key, size_t len)
{
    // Format: XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX:<name>
    if (!key || len <= kGuidLen + 1u || key[kGuidLen] != ':')
        return false;
    for (size_t i = 0; i < kGuidLen; ++i) {
        if (i == 8u || i == 13u || i == 18u || i == 23u) {
            if (key[i] != '-')
                return false;
        } else {
            if (!isHexChar(key[i]))
                return false;
        }
    }
    return true;
}

inline char asciiLower(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline bool strEq(const char *a, size_t aLen, const char *lit)
{
    const size_t litLen = strlen(lit);
    return aLen == litLen && memcmp(a, lit, litLen) == 0;
}

inline bool strEqIcase(const char *a, size_t aLen, const char *lit)
{
    const size_t litLen = strlen(lit);
    if (aLen != litLen)
        return false;
    for (size_t i = 0u; i < litLen; ++i) {
        if (asciiLower(a[i]) != asciiLower(lit[i]))
            return false;
    }
    return true;
}

inline bool strStartsWithIcase(const char *a, size_t aLen, const char *prefix)
{
    const size_t pLen = strlen(prefix);
    if (aLen < pLen)
        return false;
    for (size_t i = 0u; i < pLen; ++i) {
        if (asciiLower(a[i]) != asciiLower(prefix[i]))
            return false;
    }
    return true;
}

inline bool strEndsWithIcase(const char *a, size_t aLen, const char *suffix)
{
    const size_t sLen = strlen(suffix);
    if (aLen < sLen)
        return false;
    const char *tail = a + (aLen - sLen);
    for (size_t i = 0u; i < sLen; ++i) {
        if (asciiLower(tail[i]) != asciiLower(suffix[i]))
            return false;
    }
    return true;
}

inline bool isDeniedBareKey(const char *name, size_t len)
{
    if (len == 0u)
        return true;
    // Never overwrite live DarwinBoot/unixnu.toml boot-args or trigger NVRAM control actions
    // (ASCII case-insensitive to block Boot-Args / IONVRAM-* / ObliterateNVRam casing variants).
    if (strEqIcase(name, len, "boot-args") ||
        strStartsWithIcase(name, len, "IONVRAM-") ||
        strEqIcase(name, len, "ObliterateNVRam") ||
        strEqIcase(name, len, "ResetNVRam") ||
        strEqIcase(name, len, "clear-test-vars") ||
        strEqIcase(name, len, "nvram-raw") ||
        strEqIcase(name, len, "boot-command") ||
        strEqIcase(name, len, "recovery-boot-mode") ||
        strEqIcase(name, len, "boot-picker-bringup-reason") ||
        strEqIcase(name, len, "recovery-broken-seal-uuid")) {
        return true;
    }
    return false;
}

// Strict boot-hydrate allow/deny filter: guarantees stale boot-args (bare, GUID-prefixed,
// or any *:boot-args variant, case-insensitive) and transient control properties are NEVER replayed.
inline bool shouldHydrateKey(const char *key, size_t keyLen)
{
    if (!key || keyLen == 0u || keyLen > kMaxKeyLen)
        return false;
    for (size_t i = 0; i < keyLen; ++i) {
        const uint8_t c = static_cast<uint8_t>(key[i]);
        if (c < 0x20u || c >= 0x7fu || c == '=')
            return false;
    }
    if (isDeniedBareKey(key, keyLen))
        return false;
    if (strEndsWithIcase(key, keyLen, ":boot-args"))
        return false;
    if (hasGuidPrefix(key, keyLen)) {
        const char *bare = key + kGuidLen + 1u;
        const size_t bareLen = keyLen - (kGuidLen + 1u);
        if (isDeniedBareKey(bare, bareLen))
            return false;
    }
    return true;
}

// Exact XNU IONVRAMCHRPHandler::unescapeBytesToData() (0xFF RLE binary decoding):
//   - 0xFF, count        (1 <= count <= 0x7F): run of `count` 0x00 bytes
//   - 0xFF, (0x80|count) (1 <= count <= 0x7F): run of `count` 0xFF bytes
//   - 0x01..0xFE (including 0x25 '%'): literal byte passed through unchanged
// Rejects truncated trailing 0xFF, zero-length runs (0xFF 0x00 / 0xFF 0x80), and buffer overflow.
inline bool unescapeChrpValue(const uint8_t *in, size_t inLen,
                              uint8_t *out, size_t outCap, size_t &outLen)
{
    outLen = 0u;
    if ((inLen > 0u && !in) || (!out && outCap > 0u))
        return false;
    for (size_t i = 0u; i < inLen; ++i) {
        const uint8_t b = in[i];
        if (b == 0xFFu) {
            if (i + 1u >= inLen)
                return false;
            const uint8_t ctrl = in[++i];
            const size_t count = static_cast<size_t>(ctrl & 0x7Fu);
            if (count == 0u || count > outCap - outLen)
                return false;
            const uint8_t fillByte = (ctrl & 0x80u) ? 0xFFu : 0x00u;
            memset(out + outLen, fillByte, count);
            outLen += count;
        } else {
            if (outLen >= outCap)
                return false;
            out[outLen++] = b;
        }
    }
    return true;
}

inline ValueKind classifyHydrateValue(const char *key, size_t keyLen,
                                      const uint8_t *val, size_t valLen)
{
    const char *bare = key;
    size_t bareLen = keyLen;
    if (hasGuidPrefix(key, keyLen)) {
        bare = key + kGuidLen + 1u;
        bareLen = keyLen - (kGuidLen + 1u);
    }
    if (strEq(bare, bareLen, "auto-boot")) {
        if (valLen == 4u && memcmp(val, "true", 4u) == 0)
            return ValueKind::kBoolTrue;
        if (valLen == 5u && memcmp(val, "false", 5u) == 0)
            return ValueKind::kBoolFalse;
    }
    if (strEq(bare, bareLen, "prev-lang:kbd") ||
        strEq(bare, bareLen, "security-mode")) {
        return ValueKind::kString;
    }
    // com.apple.System.fp-state (type=4 kOFVariableTypeData in 26C62), fmm-mobileme-token-FMM,
    // SystemAudioVolume, and all GUID/arbitrary NVRAM keys map cleanly to OSData.
    return ValueKind::kData;
}

inline bool formatHydrateKey(Partition part, const char *rawKey, size_t rawKeyLen,
                             char *outKey, size_t outCap)
{
    if (!rawKey || rawKeyLen == 0u || !outKey || outCap == 0u)
        return false;
    // Always attach the system GUID prefix (40A0DDD2-77F8-4392-B4A3-1E7304206516:) to every
    // bare key from Partition::kSystem (including com.apple.System.fp-state, which is NOT in
    // 26C62 IODTNVRAM's gSystemAllowList and would otherwise land in options-common).
    const bool needsSysPrefix =
        (part == Partition::kSystem) &&
        !hasGuidPrefix(rawKey, rawKeyLen);
    const size_t prefixLen = needsSysPrefix ? (sizeof(kSystemGuidPrefix) - 1u) : 0u;
    if (prefixLen + rawKeyLen + 1u > outCap)
        return false;
    if (prefixLen > 0u) {
        memcpy(outKey, kSystemGuidPrefix, prefixLen);
    }
    memcpy(outKey + prefixLen, rawKey, rawKeyLen);
    outKey[prefixLen + rawKeyLen] = '\0';
    return true;
}

using HydrateCallback = void (*)(Partition part,
                                 const char *key,
                                 const uint8_t *value,
                                 size_t valueLen,
                                 ValueKind kind,
                                 void *ctx);

struct HydrateSummary {
    bool     validBank = false;
    uint32_t hydratedCount = 0u;
    uint32_t skippedCount = 0u;
    bool     hasCommonPartition = false;
    bool     hasSystemPartition = false;
};

// Parses a validated CHRP NVRAM bank (common + system partitions) and invokes `cb`
// for every permitted variable. Zero heap allocations; caller supplies `valScratch`.
inline HydrateSummary parseChrpBankForHydrate(const uint8_t *bank,
                                              size_t bankLen,
                                              uint8_t *valScratch,
                                              size_t valScratchCap,
                                              HydrateCallback cb,
                                              void *ctx)
{
    HydrateSummary summary{};
    if (!validateChrpBankHeader(bank, bankLen) || !valScratch || valScratchCap == 0u)
        return summary;

    summary.validBank = true;
    size_t off = 32u;
    while (off + 16u <= bankLen) {
        const uint8_t *hdr = bank + off;
        const uint32_t partLen = static_cast<uint32_t>(x1e_ean::readLe16(hdr + 2u)) * 16u;
        if (partLen < 16u || partLen > bankLen - off)
            break;

        bool matched = false;
        Partition part = Partition::kCommon;
        if (memcmp(hdr + 4u, "common\0\0\0\0\0\0", 12u) == 0 ||
            memcmp(hdr + 4u, "2common\0\0\0\0\0", 12u) == 0) {
            matched = true;
            part = Partition::kCommon;
            summary.hasCommonPartition = true;
        } else if (memcmp(hdr + 4u, "system\0\0\0\0\0\0", 12u) == 0 ||
                   memcmp(hdr + 4u, "2system\0\0\0\0\0", 12u) == 0) {
            matched = true;
            part = Partition::kSystem;
            summary.hasSystemPartition = true;
        }

        if (matched && chrpHeaderChecksum(hdr) == hdr[1]) {
            const size_t pStart = off + 16u;
            const size_t pEnd = off + partLen;
            size_t cur = pStart;
            while (cur < pEnd && bank[cur] != 0u) {
                size_t recEnd = cur;
                while (recEnd < pEnd && bank[recEnd] != 0u) {
                    ++recEnd;
                }
                if (recEnd >= pEnd) {
                    // Unterminated record at partition end: stop cleanly without over-read.
                    break;
                }
                size_t eqPos = cur;
                while (eqPos < recEnd && bank[eqPos] != '=') {
                    ++eqPos;
                }
                if (eqPos > cur && eqPos < recEnd) {
                    const char *rawKey = reinterpret_cast<const char *>(bank + cur);
                    const size_t rawKeyLen = eqPos - cur;
                    if (!shouldHydrateKey(rawKey, rawKeyLen)) {
                        summary.skippedCount++;
                    } else {
                        size_t decodedLen = 0u;
                        const uint8_t *rawVal = bank + eqPos + 1u;
                        const size_t rawValLen = recEnd - (eqPos + 1u);
                        char keyBuf[kMaxKeyLen + sizeof(kSystemGuidPrefix) + 1u];
                        const ValueKind kind = classifyHydrateValue(
                            rawKey, rawKeyLen, rawVal, rawValLen);
                        bool valOk = false;
                        if (kind == ValueKind::kData) {
                            valOk = unescapeChrpValue(rawVal, rawValLen, valScratch, valScratchCap, decodedLen);
                        } else if (rawValLen <= valScratchCap) {
                            if (rawValLen > 0u) {
                                memcpy(valScratch, rawVal, rawValLen);
                            }
                            decodedLen = rawValLen;
                            valOk = true;
                        }
                        if (valOk &&
                            formatHydrateKey(part, rawKey, rawKeyLen, keyBuf, sizeof(keyBuf))) {
                            if (cb) {
                                cb(part, keyBuf, valScratch, decodedLen, kind, ctx);
                            }
                            summary.hydratedCount++;
                        } else {
                            summary.skippedCount++;
                        }
                    }
                } else {
                    summary.skippedCount++;
                }
                cur = recEnd + 1u;
            }
        }
        off += partLen;
    }
    return summary;
}

// Dual-slot A/B Ping-Pong persistence controller for raw NVRAM bank images.
// Caller serializes all methods under gPersistLock (outer to gStateLock & NVMe io_lock_).
class PersistController {
public:
    void init(const DerivedKeys &keys,
              const CryptoOps &crypto,
              const SlotIoOps &io,
              uint8_t *slotBuf,
              uint8_t *plainBuf,
              bool persistEnabled)
    {
        keys_ = keys;
        crypto_ = crypto;
        io_ = io;
        slotBuf_ = slotBuf;
        plainBuf_ = plainBuf;
        stats_ = PersistStats{};
        stats_.persistEnabled = persistEnabled;
        flushedSeq_ = 0u;
    }

    void setIo(const SlotIoOps &io) { io_ = io; }

    void scrubKeys()
    {
        x1e_ean::secureZero(&keys_, sizeof(keys_));
    }

    // Loads both encrypted A/B slots and decrypts the highest-generation valid bank into `bankOut`.
    // Fail-closed: if BOTH slots fail with I/O errors, keeps nvmeReady = false so potential valid
    // on-disk state is never overwritten with generation=1.
    bool loadBestSlot(uint8_t *bankOut, size_t bankCap, uint32_t &outBankBytes,
                      SlotStatus outStatuses[kSlotCount])
    {
        outBankBytes = 0u;
        outStatuses[0] = SlotStatus::kBadMagic;
        outStatuses[1] = SlotStatus::kBadMagic;

        if (!stats_.persistEnabled || !slotBuf_ || !plainBuf_ || !bankOut ||
            bankCap < kMaxBankBytes || !io_.readSlot || !io_.writeSlot) {
            stats_.nvmeReady = false;
            return false;
        }

        int32_t bestSlot = -1;
        uint64_t bestGen = 0u;
        uint32_t bestBytes = 0u;
        int32_t lastIoErr = 0;

        for (uint32_t s = 0u; s < kSlotCount; ++s) {
            const int rc = io_.readSlot(s, slotBuf_, kSlotBytes, io_.ctx);
            if (rc != 0) {
                outStatuses[s] = SlotStatus::kIoError;
                lastIoErr = rc;
                continue;
            }
            uint64_t gen = 0u;
            uint32_t bLen = 0u;
            const SlotStatus st = decodeSlot(keys_, crypto_, slotBuf_, kSlotBytes,
                                             plainBuf_, kMaxBankBytes, gen, bLen);
            outStatuses[s] = st;
            if (st == SlotStatus::kOk && gen > bestGen) {
                memcpy(bankOut, plainBuf_, bLen);
                bestSlot = static_cast<int32_t>(s);
                bestGen = gen;
                bestBytes = bLen;
            }
            x1e_ean::secureZero(plainBuf_, kMaxBankBytes);
        }

        if (bestSlot < 0 &&
            outStatuses[0] == SlotStatus::kIoError &&
            outStatuses[1] == SlotStatus::kIoError) {
            stats_.nvmeReady = false;
            stats_.loaded = false;
            stats_.activeSlot = -1;
            stats_.generation = 0u;
            stats_.lastErr = lastIoErr ? lastIoErr : -5;
            return false;
        }

        stats_.nvmeReady = true;
        if (bestSlot >= 0) {
            stats_.loaded = true;
            stats_.activeSlot = bestSlot;
            stats_.generation = bestGen;
            stats_.bankBytes = bestBytes;
            stats_.lastErr = 0;
            outBankBytes = bestBytes;
            return true;
        }

        stats_.loaded = false;
        stats_.activeSlot = -1;
        stats_.generation = 0u;
        stats_.bankBytes = 0u;
        stats_.lastErr = 0;
        return false;
    }

    // Encrypts and atomically commits `plainBank[0..bankBytes-1]` to the inactive A/B slot.
    // Returns 0 on success, EBUSY (16) if NVMe is suspended (keeps dirty latched), or error code.
    int commitBank(const uint8_t *plainBank, uint32_t bankBytes,
                   uint64_t snapshotSeq, bool isSleepSync)
    {
        if (!stats_.persistEnabled || !stats_.nvmeReady || !slotBuf_ || !io_.writeSlot)
            return 0;

        const uint64_t nextGen = stats_.generation + 1u;
        const uint32_t targetSlot = (stats_.activeSlot == 0) ? 1u : 0u;

        const int encRc = encodeSlot(keys_, crypto_, nextGen, plainBank, bankBytes,
                                     slotBuf_, kSlotBytes);
        if (encRc != 0) {
            stats_.lastErr = encRc;
            return encRc;
        }

        const int ioRc = io_.writeSlot(targetSlot, slotBuf_, kSlotBytes, true, io_.ctx);
        if (ioRc != 0) {
            stats_.lastErr = ioRc;
            return ioRc;
        }

        stats_.activeSlot = static_cast<int32_t>(targetSlot);
        stats_.generation = nextGen;
        stats_.bankBytes = bankBytes;
        stats_.writes++;
        stats_.flushes++;
        if (isSleepSync) {
            stats_.sleepSyncs++;
        }
        stats_.lastErr = 0;
        flushedSeq_ = snapshotSeq;
        return 0;
    }

    void noteHydrateCounts(uint32_t hydrated, uint32_t skipped)
    {
        stats_.hydratedKeys = hydrated;
        stats_.skippedKeys = skipped;
    }

    uint64_t flushedSeq() const { return flushedSeq_; }
    bool isNvmeReady() const { return stats_.nvmeReady; }
    int32_t activeSlot() const { return stats_.activeSlot; }
    uint64_t generation() const { return stats_.generation; }
    const PersistStats &stats() const { return stats_; }

private:
    DerivedKeys keys_{};
    CryptoOps crypto_{};
    SlotIoOps io_{};
    uint8_t *slotBuf_ = nullptr;
    uint8_t *plainBuf_ = nullptr;
    PersistStats stats_{};
    uint64_t flushedSeq_ = 0u;
};

} // namespace x1e_nvram
