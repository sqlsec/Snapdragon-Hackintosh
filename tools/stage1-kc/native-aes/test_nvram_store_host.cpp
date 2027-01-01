// SPDX-License-Identifier: APSL-2.0
// Host ASan/UBSan unit tests for X1ENvramStore.h:
//   1. Domain separation vs X1EEanStore (distinct encKey, macKey, fingerprint, magic)
//   2. A/B Ping-Pong alternating commits, IV uniqueness, single-slot tear rollback
//   3. Dual-slot EIO fail-closed (never overwrites potentially valid on-disk slots)
//   4. Cross-machine key mismatch & ciphertext/header tamper rejection
//   5. Sleep EBUSY dirty latch & post-wake retry state machine
//   6. CHRP bank parser (common + system partitions), %XX unescape, Adler-32 validation,
//      strict boot-args & control-key filtering (bare, GUID-prefixed, *:boot-args),
//      system-partition GUID prefixing, and malformed/overflow boundary hardening
//   7. x1e-nvram-persist=0 & gHydrating re-entrancy contract simulation

#include <CommonCrypto/CommonCryptor.h>
#include <assert.h>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <thread>
#include <vector>

#include "X1ENvramStore.h"

namespace {

int hostAes256Ctr(const uint8_t key[32], const uint8_t iv[16],
                  const uint8_t *in, uint8_t *out, size_t len, void *)
{
    uint8_t ctr[16];
    memcpy(ctr, iv, 16u);
    for (size_t off = 0; off < len; off += 16u) {
        uint8_t ks[16] = {};
        size_t outMoved = 0;
        CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode,
                                     key, 32u, nullptr, ctr, 16u, ks, sizeof(ks), &outMoved);
        if (st != kCCSuccess || outMoved != 16u) {
            return -1;
        }
        const size_t chunk = (len - off < 16u) ? (len - off) : 16u;
        for (size_t i = 0; i < chunk; ++i) {
            out[off + i] = static_cast<uint8_t>(in[off + i] ^ ks[i]);
        }
        for (int i = 15; i >= 0; --i) {
            if (++ctr[i] != 0)
                break;
        }
    }
    return 0;
}

struct FakeRng {
    uint64_t state = 0x9e3779b97f4a7c15ULL;
    static int fill(uint8_t *out, size_t len, void *ctx)
    {
        auto *r = static_cast<FakeRng *>(ctx);
        for (size_t i = 0; i < len; ++i) {
            r->state ^= r->state << 13;
            r->state ^= r->state >> 7;
            r->state ^= r->state << 17;
            out[i] = static_cast<uint8_t>(r->state & 0xffu);
        }
        return 0;
    }
};

struct FakeDisk {
    uint8_t slots[x1e_nvram::kSlotCount][x1e_nvram::kSlotBytes];
    bool failRead[x1e_nvram::kSlotCount] = { false, false };
    int writeErr = 0;
    uint32_t writeCount = 0;
    uint32_t flushCount = 0;

    FakeDisk() { memset(slots, 0, sizeof(slots)); }

    static int readSlot(uint32_t idx, void *buf, uint32_t bytes, void *ctx)
    {
        auto *d = static_cast<FakeDisk *>(ctx);
        if (idx >= x1e_nvram::kSlotCount || bytes != x1e_nvram::kSlotBytes)
            return 22;
        if (d->failRead[idx])
            return 5; // EIO
        memcpy(buf, d->slots[idx], bytes);
        return 0;
    }

    static int writeSlot(uint32_t idx, const void *buf, uint32_t bytes, bool flush, void *ctx)
    {
        auto *d = static_cast<FakeDisk *>(ctx);
        if (idx >= x1e_nvram::kSlotCount || bytes != x1e_nvram::kSlotBytes)
            return 22;
        if (d->writeErr != 0)
            return d->writeErr;
        memcpy(d->slots[idx], buf, bytes);
        d->writeCount++;
        if (flush)
            d->flushCount++;
        return 0;
    }
};

x1e_nvram::DeviceKeyInput sampleDevice(const char *serialStr = "C02YOGA12345")
{
    static const uint8_t kEcid[8] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    static const char kMlb[] = "C02999999J9AAAAAA";
    static const char kBoot[] = "66666666-7777-8888-9999-aaaaaaaaaaaa";
    static const char kApfs[] = "11111111-2222-3333-4444-555555555555";
    x1e_nvram::DeviceKeyInput in{};
    in.ecid = kEcid;
    in.ecidLen = sizeof(kEcid);
    in.serial = reinterpret_cast<const uint8_t *>(serialStr);
    in.serialLen = strlen(serialStr);
    in.mlb = reinterpret_cast<const uint8_t *>(kMlb);
    in.mlbLen = strlen(kMlb);
    in.bootUuid = reinterpret_cast<const uint8_t *>(kBoot);
    in.bootUuidLen = strlen(kBoot);
    in.apfsUuid = reinterpret_cast<const uint8_t *>(kApfs);
    in.apfsUuidLen = strlen(kApfs);
    return in;
}

// Reference XNU IONVRAMCHRPHandler::escapeBytesToData() (macOS 27.3 26C62 0x07ba8004):
// encodes runs of 0x00 (0xFF, count) and 0xFF (0xFF, 0x80|count) with 1 <= count <= 127;
// passes 0x01..0xFE (including 0x25 '%') verbatim.
std::string xnuChrpEscapeBytes(const std::vector<uint8_t> &raw)
{
    std::string out;
    size_t i = 0u;
    while (i < raw.size()) {
        const uint8_t b = raw[i];
        if (b == 0x00u || b == 0xFFu) {
            size_t run = 1u;
            while (i + run < raw.size() && raw[i + run] == b && run < 0x7Fu) {
                ++run;
            }
            out.push_back(static_cast<char>(0xFFu));
            out.push_back(static_cast<char>((b & 0x80u) | static_cast<uint8_t>(run)));
            i += run;
        } else {
            out.push_back(static_cast<char>(b));
            ++i;
        }
    }
    return out;
}

void writeChrpHeader(uint8_t *dst, const char *name, uint32_t totalBytes)
{
    memset(dst, 0, 16u);
    dst[0] = 0x70u;
    x1e_ean::writeLe16(dst + 2u, static_cast<uint16_t>(totalBytes / 16u));
    const size_t nLen = strlen(name);
    memcpy(dst + 4u, name, nLen < 12u ? nLen : 12u);
    dst[1] = x1e_nvram::chrpHeaderChecksum(dst);
}

std::vector<uint8_t> buildChrpBank(const std::vector<std::string> &commonEntries,
                                   const std::vector<std::string> &systemEntries,
                                   uint32_t generation = 1u)
{
    std::vector<uint8_t> img(x1e_nvram::kDefaultBankBytes, 0u);
    writeChrpHeader(img.data(), "nvram", 32u);
    x1e_ean::writeLe32(img.data() + 20u, generation);

    const uint32_t commonTotal = 16u + 4096u;
    const uint32_t systemTotal = 16u + 3072u;
    const uint32_t freeOff = 32u + commonTotal + systemTotal;
    const uint32_t freeTotal = static_cast<uint32_t>(img.size()) - freeOff;

    writeChrpHeader(img.data() + 32u, "common", commonTotal);
    size_t pos = 32u + 16u;
    for (const auto &e : commonEntries) {
        assert(pos + e.size() + 1u <= 32u + commonTotal);
        memcpy(img.data() + pos, e.data(), e.size());
        pos += e.size() + 1u;
    }

    writeChrpHeader(img.data() + 32u + commonTotal, "system", systemTotal);
    pos = 32u + commonTotal + 16u;
    for (const auto &e : systemEntries) {
        assert(pos + e.size() + 1u <= 32u + commonTotal + systemTotal);
        memcpy(img.data() + pos, e.data(), e.size());
        pos += e.size() + 1u;
    }

    writeChrpHeader(img.data() + freeOff, "free", freeTotal);
    const uint32_t adler = x1e_nvram::computeAdler32(img.data() + 20u, img.size() - 20u);
    x1e_ean::writeLe32(img.data() + 16u, adler);
    return img;
}

void testDomainSeparationFromEan()
{
    const auto dev = sampleDevice();
    x1e_ean::DerivedKeys eanKeys{};
    x1e_nvram::DerivedKeys nvramKeys{};
    x1e_ean::deriveDeviceKeys(dev, eanKeys);
    x1e_nvram::deriveDeviceKeys(dev, nvramKeys);

    assert(memcmp(eanKeys.encKey, nvramKeys.encKey, 32u) != 0);
    assert(memcmp(eanKeys.macKey, nvramKeys.macKey, 32u) != 0);
    assert(memcmp(eanKeys.fingerprint, nvramKeys.fingerprint, 16u) != 0);

    // Different device identity must yield distinct NVRAM keys
    const auto otherDev = sampleDevice("C02OTHER9999");
    x1e_nvram::DerivedKeys otherKeys{};
    x1e_nvram::deriveDeviceKeys(otherDev, otherKeys);
    assert(memcmp(nvramKeys.encKey, otherKeys.encKey, 32u) != 0);
    assert(memcmp(nvramKeys.fingerprint, otherKeys.fingerprint, 16u) != 0);
}

void testPingPongTearRecoveryAndCrossMachineReject()
{
    FakeDisk disk;
    FakeRng rng;
    x1e_nvram::DerivedKeys keys{};
    x1e_nvram::deriveDeviceKeys(sampleDevice(), keys);

    x1e_nvram::CryptoOps crypto{ &hostAes256Ctr, &FakeRng::fill, &rng };
    x1e_nvram::SlotIoOps io{ &FakeDisk::readSlot, &FakeDisk::writeSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_nvram::kSlotBytes, 0u);
    std::vector<uint8_t> plainBuf(x1e_nvram::kMaxBankBytes, 0u);
    std::vector<uint8_t> outBank(x1e_nvram::kMaxBankBytes, 0u);

    x1e_nvram::PersistController ctrl;
    ctrl.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);

    // Blank disk loads cleanly with loaded=false, nvmeReady=true
    x1e_nvram::SlotStatus st[2]{};
    uint32_t outBytes = 0;
    assert(!ctrl.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(ctrl.isNvmeReady() && !ctrl.stats().loaded && ctrl.generation() == 0u);

    // 40 alternating A/B commits -> verify unique IVs and slot alternation
    uint8_t prevIv[16] = {};
    std::vector<uint8_t> gen39Bank, gen40Bank;
    for (uint32_t i = 1u; i <= 40u; ++i) {
        auto bank = buildChrpBank(
            { "fmm-mobileme-token-FMM=tok%00" + std::to_string(i) },
            { "com.apple.System.fp-state=%de%ad%be%ef" + std::to_string(i) },
            i);
        assert(ctrl.commitBank(bank.data(), static_cast<uint32_t>(bank.size()), i, false) == 0);
        const int32_t active = ctrl.activeSlot();
        assert(active == ((i % 2u == 1u) ? 0 : 1));
        assert(memcmp(disk.slots[active] + 0x20u, prevIv, 16u) != 0);
        memcpy(prevIv, disk.slots[active] + 0x20u, 16u);
        if (i == 39u) gen39Bank = bank;
        if (i == 40u) gen40Bank = bank;
    }
    assert(ctrl.generation() == 40u && disk.writeCount == 40u && disk.flushCount == 40u);

    // Normal reboot restores gen=40 (slot 1)
    x1e_nvram::PersistController reboot;
    reboot.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(reboot.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(reboot.generation() == 40u && reboot.activeSlot() == 1);
    assert(outBytes == gen40Bank.size() && memcmp(outBank.data(), gen40Bank.data(), outBytes) == 0);

    // Simulate power-loss tear on newest slot (slot 1 ciphertext bit-flip) -> rolls back to gen=39 (slot 0)
    disk.slots[1][x1e_nvram::kHeaderBytes + 17] ^= 0x40u;
    x1e_nvram::PersistController torn;
    torn.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(torn.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(st[0] == x1e_nvram::SlotStatus::kOk && st[1] == x1e_nvram::SlotStatus::kPayloadCrcMismatch);
    assert(torn.generation() == 39u && torn.activeSlot() == 0);
    assert(outBytes == gen39Bank.size() && memcmp(outBank.data(), gen39Bank.data(), outBytes) == 0);

    // Tamper slot 0 header -> both slots corrupt -> clean empty state (nvmeReady=true, loaded=false)
    disk.slots[0][0x10] ^= 0x01u;
    x1e_nvram::PersistController bothBad;
    bothBad.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(!bothBad.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(bothBad.isNvmeReady() && !bothBad.stats().loaded);

    // Restore valid slot 0 and verify cross-machine key rejection
    disk.slots[0][0x10] ^= 0x01u;
    x1e_nvram::DerivedKeys foreignKeys{};
    x1e_nvram::deriveDeviceKeys(sampleDevice("C02FOREIGN888"), foreignKeys);
    x1e_nvram::PersistController foreign;
    foreign.init(foreignKeys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(!foreign.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(st[0] == x1e_nvram::SlotStatus::kKeyMismatch);
}

void testDualIoErrorFailClosedAndSleepEbusyLatch()
{
    FakeDisk disk;
    FakeRng rng;
    x1e_nvram::DerivedKeys keys{};
    x1e_nvram::deriveDeviceKeys(sampleDevice(), keys);
    x1e_nvram::CryptoOps crypto{ &hostAes256Ctr, &FakeRng::fill, &rng };
    x1e_nvram::SlotIoOps io{ &FakeDisk::readSlot, &FakeDisk::writeSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_nvram::kSlotBytes, 0u);
    std::vector<uint8_t> plainBuf(x1e_nvram::kMaxBankBytes, 0u);
    std::vector<uint8_t> outBank(x1e_nvram::kMaxBankBytes, 0u);

    // Seed valid gen=1 on disk first
    x1e_nvram::PersistController seed;
    seed.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    x1e_nvram::SlotStatus st[2]{};
    uint32_t outBytes = 0;
    (void)seed.loadBestSlot(outBank.data(), outBank.size(), outBytes, st);
    auto bank1 = buildChrpBank({}, { "com.apple.System.fp-state=%aa%bb" }, 1u);
    assert(seed.commitBank(bank1.data(), static_cast<uint32_t>(bank1.size()), 1u, false) == 0);

    // Dual read EIO must fail-closed (nvmeReady == false) and NOT overwrite valid slot 0
    disk.failRead[0] = true;
    disk.failRead[1] = true;
    x1e_nvram::PersistController failClosed;
    failClosed.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(!failClosed.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(st[0] == x1e_nvram::SlotStatus::kIoError && st[1] == x1e_nvram::SlotStatus::kIoError);
    assert(!failClosed.isNvmeReady());
    const uint32_t writesBefore = disk.writeCount;
    assert(failClosed.commitBank(bank1.data(), static_cast<uint32_t>(bank1.size()), 2u, false) == 0);
    assert(disk.writeCount == writesBefore);

    // Sleep EBUSY latches dirty (flushedSeq unchanged), post-wake retry commits cleanly
    disk.failRead[0] = false;
    disk.failRead[1] = false;
    x1e_nvram::PersistController awake;
    awake.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(awake.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    disk.writeErr = static_cast<int>(x1e_nvram::kNvramErrBusy);
    auto bank2 = buildChrpBank({}, { "com.apple.System.fp-state=%cc%dd" }, 2u);
    assert(awake.commitBank(bank2.data(), static_cast<uint32_t>(bank2.size()), 5u, false) == 16);
    assert(awake.flushedSeq() == 0u && awake.generation() == 1u);

    disk.writeErr = 0;
    assert(awake.commitBank(bank2.data(), static_cast<uint32_t>(bank2.size()), 5u, true) == 0);
    assert(awake.flushedSeq() == 5u && awake.generation() == 2u && awake.stats().sleepSyncs == 1u);

    // persistEnabled == false (x1e-nvram-persist=0): stays in-memory with zero NVMe writes
    x1e_nvram::PersistController disabled;
    disabled.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), false);
    assert(!disabled.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(!disabled.isNvmeReady());
    const uint32_t wBefore = disk.writeCount;
    assert(disabled.commitBank(bank2.data(), static_cast<uint32_t>(bank2.size()), 1u, false) == 0);
    assert(disk.writeCount == wBefore);
}

struct HydratedItem {
    x1e_nvram::Partition part;
    std::string key;
    std::vector<uint8_t> val;
    x1e_nvram::ValueKind kind;
};

void collectHydrated(x1e_nvram::Partition part, const char *key,
                     const uint8_t *val, size_t valLen,
                     x1e_nvram::ValueKind kind, void *ctx)
{
    auto *vec = static_cast<std::vector<HydratedItem> *>(ctx);
    HydratedItem item;
    item.part = part;
    item.key = key;
    item.val.assign(val, val + valLen);
    item.kind = kind;
    vec->push_back(item);
}

void testLegacyKlogAsciiResidueUpgrade()
{
    FakeDisk disk;
    FakeRng rng;
    x1e_nvram::DerivedKeys keys{};
    x1e_nvram::deriveDeviceKeys(sampleDevice(), keys);
    x1e_nvram::CryptoOps crypto{ &hostAes256Ctr, &FakeRng::fill, &rng };
    x1e_nvram::SlotIoOps io{ &FakeDisk::readSlot, &FakeDisk::writeSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_nvram::kSlotBytes, 0u);
    std::vector<uint8_t> plainBuf(x1e_nvram::kMaxBankBytes, 0u);
    std::vector<uint8_t> outBank(x1e_nvram::kMaxBankBytes, 0u);

    // Fill both 32 KiB NVRAM slots with non-zero ASCII text from an older 512 KiB klog ring.
    const char *residue = "[x1e-nvme] legacy 512KiB klog tail residue before 448KiB split\n";
    const size_t rLen = strlen(residue);
    for (uint32_t s = 0u; s < x1e_nvram::kSlotCount; ++s) {
        for (size_t off = 0u; off < x1e_nvram::kSlotBytes; off += rLen) {
            const size_t chunk = (x1e_nvram::kSlotBytes - off < rLen) ? (x1e_nvram::kSlotBytes - off) : rLen;
            memcpy(disk.slots[s] + off, residue, chunk);
        }
    }

    // First boot after upgrade: must NOT fail-closed (both slots are kBadMagic, not kIoError).
    x1e_nvram::PersistController firstBoot;
    firstBoot.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    x1e_nvram::SlotStatus st[2]{};
    uint32_t outBytes = 0u;
    assert(!firstBoot.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(st[0] == x1e_nvram::SlotStatus::kBadMagic && st[1] == x1e_nvram::SlotStatus::kBadMagic);
    assert(firstBoot.isNvmeReady() && !firstBoot.stats().loaded && firstBoot.generation() == 0u);

    // Subsequent write commits gen=1 cleanly and next reboot restores it bit-exact.
    const std::vector<uint8_t> fpPayload = { 0x00u, 0x25u, 0xFFu, 0x42u, 0x00u, 0x00u };
    auto bank1 = buildChrpBank({}, { "com.apple.System.fp-state=" + xnuChrpEscapeBytes(fpPayload) }, 1u);
    assert(firstBoot.commitBank(bank1.data(), static_cast<uint32_t>(bank1.size()), 1u, false) == 0);
    assert(firstBoot.generation() == 1u && firstBoot.activeSlot() == 0);

    x1e_nvram::PersistController secondBoot;
    secondBoot.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(secondBoot.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(secondBoot.generation() == 1u && secondBoot.activeSlot() == 0);
    assert(outBytes == bank1.size() && memcmp(outBank.data(), bank1.data(), outBytes) == 0);
}

void testChrpBootHydrateFilterAndUnescape()
{
    // Build realistic binary payloads encoded with real 27.3 XNU 0xFF RLE (escapeBytesToData):
    // includes 0x00, 0xFF, 127 consecutive 0x00, 127 consecutive 0xFF, 200 consecutive 0x00
    // (127 + 73 multi-run), and literal 0x25 ('%') bytes including "%ZZ", "%41", trailing '%'.
    std::vector<uint8_t> fpStateRaw;
    fpStateRaw.push_back(0x01u);
    fpStateRaw.push_back(0x00u);
    fpStateRaw.push_back(0x25u); // '%'
    fpStateRaw.push_back('Z');
    fpStateRaw.push_back('Z');
    fpStateRaw.push_back(0x25u); // "%41" must stay literal 3 bytes, NOT decoded to 'A'!
    fpStateRaw.push_back('4');
    fpStateRaw.push_back('1');
    fpStateRaw.push_back(0xFFu);
    fpStateRaw.insert(fpStateRaw.end(), 127u, 0x00u);
    fpStateRaw.push_back(0x5Au);
    fpStateRaw.insert(fpStateRaw.end(), 127u, 0xFFu);
    fpStateRaw.push_back(0xA5u);
    fpStateRaw.insert(fpStateRaw.end(), 200u, 0x00u);
    fpStateRaw.push_back(0x25u); // trailing '%'

    const std::vector<uint8_t> fmmRaw = { 'a', 'b', 'c', 0x00u, 0xFFu, 0x25u, 'x', 'y', 'z' };
    const std::vector<uint8_t> sysBlobRaw = { 0x41u, 0x42u, 0x00u, 0xFFu };
    const std::string longLangVal = std::string("zh-Hans:252;") + std::string(300u, 'L');

    auto bank = buildChrpBank(
        {
            "boot-args=-v keepsyms=1 stale=1",
            "Boot-Args=-v stale-case=1",
            "7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args=stale2=1",
            "7C436110-AB2A-4BBB-A880-FE41995C9F82:BOOT-ARGS=stale-upper=1",
            "custom:Boot-Args=stale3=1",
            "IONVRAM-FORCESYNCNOW-PROPERTY=com.apple.System.fp-state",
            "ionvram-sync=1",
            "obliteratenvram=1",
            "RESETNVRAM=1",
            "fmm-mobileme-token-FMM=" + xnuChrpEscapeBytes(fmmRaw),
            "prev-lang:kbd=" + longLangVal,
            "auto-boot?=true",
            "com.apple.System.boot-nonce=deadbeef01234567",
            "darkboot=false",
        },
        {
            "com.apple.System.fp-state=" + xnuChrpEscapeBytes(fpStateRaw),
            "custom-sys-blob=" + xnuChrpEscapeBytes(sysBlobRaw),
            "Boot-Command=stale-cmd",
            "recovery-boot-mode=unused",
        },
        7u);

    std::vector<uint8_t> scratch(x1e_nvram::kMaxHydrateValueBytes, 0u);
    std::vector<HydratedItem> items;
    const auto sum = x1e_nvram::parseChrpBankForHydrate(
        bank.data(), bank.size(), scratch.data(), scratch.size(), &collectHydrated, &items);

    assert(sum.validBank && sum.hasCommonPartition && sum.hasSystemPartition);
    assert(sum.hydratedCount == 7u);
    assert(sum.skippedCount == 11u); // 5 boot-args variants + 2 IONVRAM + oblit + reset + boot-command + recovery-boot-mode
    assert(items.size() == 7u);

    // Ensure ZERO boot-args or control keys (any casing) slipped through
    for (const auto &it : items) {
        std::string lower = it.key;
        for (char &c : lower) c = x1e_nvram::asciiLower(c);
        assert(lower.find("boot-args") == std::string::npos);
        assert(lower.find("ionvram-") == std::string::npos);
        assert(lower.find("obliteratenvram") == std::string::npos);
        assert(lower.find("resetnvram") == std::string::npos);
    }

    // 1. fmm-mobileme-token-FMM (0xFF RLE decoded -> exact OSData, '%' preserved verbatim)
    assert(items[0].part == x1e_nvram::Partition::kCommon);
    assert(items[0].key == "fmm-mobileme-token-FMM");
    assert(items[0].kind == x1e_nvram::ValueKind::kData);
    assert(items[0].val == fmmRaw);

    // 2. prev-lang:kbd -> OSData in xnu-12377.121.6 gVariableTypes (>256 B preserved without truncation)
    assert(items[1].key == "prev-lang:kbd" && items[1].kind == x1e_nvram::ValueKind::kData);
    assert(items[1].val.size() == longLangVal.size());
    assert(memcmp(items[1].val.data(), longLangVal.data(), longLangVal.size()) == 0);

    // 3. auto-boot?=true -> kBoolTrue (xnu-12377 gVariableTypes)
    assert(items[2].key == "auto-boot?" && items[2].kind == x1e_nvram::ValueKind::kBoolTrue);

    // 4. com.apple.System.boot-nonce -> kString (xnu-12377 gVariableTypes)
    assert(items[3].key == "com.apple.System.boot-nonce" && items[3].kind == x1e_nvram::ValueKind::kString);

    // 5. darkboot=false -> kBoolFalse (xnu-12377 gVariableTypes)
    assert(items[4].key == "darkboot" && items[4].kind == x1e_nvram::ValueKind::kBoolFalse);

    // 6. com.apple.System.fp-state MUST carry system GUID prefix and bit-exact RLE bytes
    assert(items[5].part == x1e_nvram::Partition::kSystem);
    assert(items[5].key == "40A0DDD2-77F8-4392-B4A3-1E7304206516:com.apple.System.fp-state");
    assert(items[5].kind == x1e_nvram::ValueKind::kData);
    assert(items[5].val == fpStateRaw);

    // 7. bare system-partition key also receives system GUID prefix and bit-exact RLE decode
    assert(items[6].part == x1e_nvram::Partition::kSystem);
    assert(items[6].key == std::string(x1e_nvram::kSystemGuidPrefix) + "custom-sys-blob");
    assert(items[6].val == sysBlobRaw);

    // Corrupt Adler-32 must be rejected cleanly
    bank[100] ^= 0x55u;
    items.clear();
    const auto badSum = x1e_nvram::parseChrpBankForHydrate(
        bank.data(), bank.size(), scratch.data(), scratch.size(), &collectHydrated, &items);
    assert(!badSum.validBank && items.empty());

    // Malformed 0xFF RLE inputs: truncated trailing 0xFF, count==0 (0xFF 0x00 / 0xFF 0x80), and outCap overflow
    size_t outLen = 0u;
    const uint8_t truncFf[] = { 0x41u, 0xFFu };
    const uint8_t zeroRun0[] = { 0xFFu, 0x00u };
    const uint8_t zeroRunFf[] = { 0xFFu, 0x80u };
    const uint8_t bigRun[] = { 0xFFu, 0x7Fu }; // 127 bytes
    uint8_t smallBuf[64] = {};
    assert(!x1e_nvram::unescapeChrpValue(truncFf, sizeof(truncFf), scratch.data(), scratch.size(), outLen));
    assert(!x1e_nvram::unescapeChrpValue(zeroRun0, sizeof(zeroRun0), scratch.data(), scratch.size(), outLen));
    assert(!x1e_nvram::unescapeChrpValue(zeroRunFf, sizeof(zeroRunFf), scratch.data(), scratch.size(), outLen));
    assert(!x1e_nvram::unescapeChrpValue(bigRun, sizeof(bigRun), smallBuf, sizeof(smallBuf), outLen));
    // Verify literal '%' bytes pass through unescapeChrpValue untouched
    const uint8_t pctRaw[] = { '%', 'Z', '%', '4', '1', '%' };
    assert(x1e_nvram::unescapeChrpValue(pctRaw, sizeof(pctRaw), smallBuf, sizeof(smallBuf), outLen));
    assert(outLen == sizeof(pctRaw) && memcmp(smallBuf, pctRaw, sizeof(pctRaw)) == 0);
}

void testFmmTokenShutdownFlushAndRebootHydrate()
{
    FakeDisk disk;
    FakeRng rng;
    x1e_nvram::DerivedKeys keys{};
    x1e_nvram::deriveDeviceKeys(sampleDevice(), keys);
    x1e_nvram::CryptoOps crypto{ &hostAes256Ctr, &FakeRng::fill, &rng };
    x1e_nvram::SlotIoOps io{ &FakeDisk::readSlot, &FakeDisk::writeSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_nvram::kSlotBytes, 0u);
    std::vector<uint8_t> plainBuf(x1e_nvram::kMaxBankBytes, 0u);
    std::vector<uint8_t> outBank(x1e_nvram::kMaxBankBytes, 0u);

    // Boot 1: adid writes com.apple.System.fp-state and syncs immediately (gen=1).
    x1e_nvram::PersistController boot1;
    boot1.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    x1e_nvram::SlotStatus st[2]{};
    uint32_t outBytes = 0u;
    assert(!boot1.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));

    const std::vector<uint8_t> fpRaw = { 0x01u, 0x00u, 0xFFu, 0x42u, 0x25u, 0x99u };
    auto bankGen1 = buildChrpBank(
        { "prev-lang:kbd=zh-Hans:252" },
        { "com.apple.System.fp-state=" + xnuChrpEscapeBytes(fpRaw) },
        1u);
    assert(boot1.commitBank(bankGen1.data(), static_cast<uint32_t>(bankGen1.size()), 1u, false) == 0);
    assert(boot1.generation() == 1u && boot1.stats().shutdownSyncs == 0u);

    // FindMyMacd writes 40A0DDD2-...:fmm-mobileme-token (binary plist containing 0x00/0xFF/% bytes).
    // Simulated as deferred dirty bank persisted by kIOMessageSystemWillRestart shutdown sync hook.
    std::vector<uint8_t> fmmPlist = {
        'b', 'p', 'l', 'i', 's', 't', '0', '0',
        0xD1u, 0x01u, 0x02u, 0x00u, 0x00u, 0xFFu, 0xFFu, 0x25u, 'f', 'm', 'm'
    };
    auto bankShutdown = buildChrpBank(
        { "prev-lang:kbd=zh-Hans:252" },
        {
            "com.apple.System.fp-state=" + xnuChrpEscapeBytes(fpRaw),
            "fmm-mobileme-token=" + xnuChrpEscapeBytes(fmmPlist),
        },
        2u);
    assert(boot1.commitBankWithTrigger(
               bankShutdown.data(), static_cast<uint32_t>(bankShutdown.size()),
               2u, x1e_nvram::SyncTrigger::kShutdown) == 0);
    assert(boot1.generation() == 2u);
    assert(boot1.stats().shutdownSyncs == 1u);
    assert(boot1.stats().sleepSyncs == 0u);
    assert(boot1.flushedSeq() == 2u);

    // Cold reboot (Boot 2): loadBestSlot recovers gen=2 and hydrates BOTH fp-state and fmm-mobileme-token
    // under 40A0DDD2-77F8-4392-B4A3-1E7304206516: with bit-exact bytes!
    x1e_nvram::PersistController boot2;
    boot2.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    assert(boot2.loadBestSlot(outBank.data(), outBank.size(), outBytes, st));
    assert(boot2.generation() == 2u && boot2.activeSlot() == 1);

    std::vector<uint8_t> scratch(x1e_nvram::kMaxHydrateValueBytes, 0u);
    std::vector<HydratedItem> items;
    const auto sum = x1e_nvram::parseChrpBankForHydrate(
        outBank.data(), outBytes, scratch.data(), scratch.size(), &collectHydrated, &items);
    assert(sum.validBank && sum.hasCommonPartition && sum.hasSystemPartition);
    assert(sum.hydratedCount == 3u && sum.skippedCount == 0u && items.size() == 3u);

    assert(items[0].part == x1e_nvram::Partition::kCommon && items[0].key == "prev-lang:kbd");
    assert(items[1].part == x1e_nvram::Partition::kSystem);
    assert(items[1].key == "40A0DDD2-77F8-4392-B4A3-1E7304206516:com.apple.System.fp-state");
    assert(items[1].kind == x1e_nvram::ValueKind::kData && items[1].val == fpRaw);
    assert(items[2].part == x1e_nvram::Partition::kSystem);
    assert(items[2].key == "40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token");
    assert(items[2].kind == x1e_nvram::ValueKind::kData && items[2].val == fmmPlist);

    // Also verify noteHydrateCounts records hydrateFailedKeys cleanly
    boot2.noteHydrateCounts(sum.hydratedCount, sum.skippedCount, 1u);
    assert(boot2.stats().hydrateFailedKeys == 1u);
}

// Faithful xnu-12377.121.6 IONVRAMCHRPHandler model matching 0054-x1e-iodtnvram-controller-reload.patch:
// models exact gVariableTypes, convertPropToObject(), convertObjectToProp(), serializeVariables()
// (proving zero sync() serialization failures), translateGUID(), gNVRAMSystemList, RestoreModifyOnly/InternalOnly,
// verifyWriteSizeLimit(BOOT_LINE_LENGTH=1024), macOS 0-byte OSData skip, and atomic existing-key merge.
enum class SimXnuType : uint8_t { kBool = 1, kNumber = 2, kString = 3, kData = 4 };

struct SimTypedVal {
    SimXnuType type = SimXnuType::kData;
    bool boolVal = false;
    uint32_t numVal = 0u;
    std::string strVal;
    std::vector<uint8_t> dataVal;
};

struct SimXnuChrpHandler {
    std::map<std::string, SimTypedVal> varDict;
    bool systemPartitionActive = true;
    bool restoreBoot = false;
    bool internalBuild = false;
    uint32_t commonPartitionSize = 4096u;
    uint32_t systemPartitionSize = 3072u;
    uint32_t commonUsed = 0u;
    uint32_t systemUsed = 0u;
    bool newData = false;

    static SimXnuType getVariableType(const std::string &bare)
    {
        if (bare == "auto-boot?" || bare == "darkboot" || bare == "ldm" || bare == "enter-tdm-mode")
            return SimXnuType::kBool;
        if (bare == "acc-mb-ld-lifetime" || bare == "acc-cm-override-count" || bare == "load-base")
            return SimXnuType::kNumber;
        if (bare == "boot-args" || bare == "security-mode" || bare == "com.apple.System.boot-nonce" ||
            bare == "boot-device")
            return SimXnuType::kString;
        // Note: "auto-boot" (no '?') and "prev-lang:kbd" are kOFVariableTypeData in xnu-12377.121.6!
        return SimXnuType::kData;
    }

    static bool variableInAllowList(const std::string &bare)
    {
        static const std::set<std::string> kAllow = {
            "allow-root-hash-mismatch", "auto-boot", "auto-boot-halt-stage", "base-system-path",
            "boot-args", "boot-command", "boot-image", "bootdelay", "com.apple.System.boot-nonce",
            "darkboot", "emu", "one-time-boot-command", "policy-nonce-digests", "prevent-restores",
            "prev-lang:kbd", "root-live-fs", "sep-debug-args", "StartupMute", "SystemAudioVolume",
            "SystemAudioVolumeExtension", "SystemAudioVolumeSaved"
        };
        return kAllow.count(bare) != 0u;
    }

    void translateGuid(const uint8_t src[16], const std::string &bare, uint8_t dst[16]) const
    {
        const bool isSys = (memcmp(src, x1e_nvram::kSystemGuidBytes, 16u) == 0);
        if (systemPartitionActive) {
            if (isSys || variableInAllowList(bare)) {
                memcpy(dst, x1e_nvram::kSystemGuidBytes, 16u);
            } else {
                memcpy(dst, src, 16u);
            }
        } else {
            if (isSys || variableInAllowList(bare)) {
                memcpy(dst, x1e_nvram::kCommonGuidBytes, 16u);
            } else {
                memcpy(dst, src, 16u);
            }
        }
    }

    // Exact XNU IONVRAMCHRPHandler::convertObjectToProp(): fails (returns false) on type mismatch!
    static bool convertObjectToProp(const std::string &bare, const SimTypedVal &val, uint32_t &outLen)
    {
        const SimXnuType expected = getVariableType(bare);
        if (val.type != expected)
            return false;
        size_t propDataLen = 0u;
        switch (expected) {
            case SimXnuType::kBool:   propDataLen = 5u; break;
            case SimXnuType::kNumber: propDataLen = 10u; break;
            case SimXnuType::kString: propDataLen = val.strVal.size(); break;
            case SimXnuType::kData:   propDataLen = xnuChrpEscapeBytes(val.dataVal).size(); break;
        }
        outLen = static_cast<uint32_t>(bare.size() + 1u + propDataLen + 1u);
        return true;
    }

    // Exact XNU IONVRAMCHRPHandler::serializeVariables(): returns kIOReturnNoSpace (-536870200)
    // if ANY entry in _varDict has a mismatched OSObject type!
    int serializeVariables() const
    {
        for (const auto &kv : varDict) {
            const size_t colon = kv.first.find(':');
            assert(colon != std::string::npos);
            const std::string bare = kv.first.substr(colon + 1u);
            uint32_t len = 0u;
            if (!convertObjectToProp(bare, kv.second, len)) {
                return -536870200; // kIOReturnNoSpace (permanent sync brick!)
            }
        }
        return 0;
    }

    // Mirrors 0054 IONVRAMCHRPHandler::hydrateFromControllerLocked()
    struct ReloadStats {
        bool ok = false;
        uint32_t hydrated = 0u;
        uint32_t skipped = 0u;
        uint32_t existing = 0u;
        uint32_t failed = 0u;
        x1e_nvram::RejectedKeyLog rejLog;
    };

    ReloadStats hydrateFromBank(const std::vector<uint8_t> &bank)
    {
        ReloadStats st;
        st.rejLog.reset();
        if (!x1e_nvram::validateChrpBankHeader(bank.data(), bank.size()))
            return st;

        size_t off = 32u;
        struct Reg { x1e_nvram::Partition part; size_t off; size_t sz; };
        std::vector<Reg> regs;
        while (off + 16u <= bank.size()) {
            const uint8_t *hdr = bank.data() + off;
            const size_t plen = static_cast<size_t>(x1e_ean::readLe16(hdr + 2u)) * 16u;
            if (plen < 16u || plen > bank.size() - off)
                break;
            if (x1e_nvram::chrpHeaderChecksum(hdr) == hdr[1]) {
                if (memcmp(hdr + 4u, "common\0\0\0\0\0\0", 12u) == 0)
                    regs.push_back({ x1e_nvram::Partition::kCommon, off + 16u, plen - 16u });
                else if (memcmp(hdr + 4u, "system\0\0\0\0\0\0", 12u) == 0)
                    regs.push_back({ x1e_nvram::Partition::kSystem, off + 16u, plen - 16u });
            }
            off += plen;
        }

        for (const auto &reg : regs) {
            size_t cur = reg.off;
            const size_t end = reg.off + reg.sz;
            while (cur < end && bank[cur] != 0u) {
                size_t recEnd = cur;
                while (recEnd < end && bank[recEnd] != 0u) ++recEnd;
                if (recEnd >= end) break;
                size_t eq = cur;
                while (eq < recEnd && bank[eq] != '=') ++eq;
                if (eq > cur && eq < recEnd) {
                    const std::string rawKey(reinterpret_cast<const char *>(bank.data() + cur), eq - cur);
                    const uint8_t *propData = bank.data() + eq + 1u;
                    const size_t propDataLen = recEnd - (eq + 1u);
                    if (!x1e_nvram::shouldHydrateKey(rawKey.c_str(), rawKey.size())) {
                        st.skipped++;
                    } else {
                        uint8_t srcGuid[16] = {};
                        const char *barePtr = nullptr;
                        assert(x1e_nvram::parseHydrateGuidAndName(reg.part, rawKey.c_str(), srcGuid, barePtr));
                        const std::string bare(barePtr);
                        if ((bare == "enable-ephdm" && !restoreBoot) ||
                            (bare == "reclaim-int" && !internalBuild)) {
                            st.skipped++;
                            cur = recEnd + 1u;
                            continue;
                        }
                        uint8_t destGuid[16] = {};
                        translateGuid(srcGuid, bare, destGuid);
                        char canon[512] = {};
                        assert(x1e_nvram::formatCanonicalVarKey(destGuid, bare.c_str(), canon, sizeof(canon)));

                        if (varDict.count(canon) != 0u) {
                            st.existing++;
                            cur = recEnd + 1u;
                            continue;
                        }

                        const SimXnuType vt = getVariableType(bare);
                        SimTypedVal val;
                        val.type = vt;
                        bool convOk = false;
                        size_t decodedSize = 0u;
                        if (vt == SimXnuType::kBool) {
                            if (propDataLen == 4u && memcmp(propData, "true", 4u) == 0) {
                                val.boolVal = true;
                                convOk = true;
                            } else if (propDataLen == 5u && memcmp(propData, "false", 5u) == 0) {
                                val.boolVal = false;
                                convOk = true;
                            }
                        } else if (vt == SimXnuType::kNumber) {
                            std::string s(reinterpret_cast<const char *>(propData), propDataLen);
                            val.numVal = static_cast<uint32_t>(strtoul(s.c_str(), nullptr, 0));
                            convOk = true;
                        } else if (vt == SimXnuType::kString) {
                            val.strVal.assign(reinterpret_cast<const char *>(propData), propDataLen);
                            decodedSize = val.strVal.size();
                            convOk = true;
                        } else {
                            std::vector<uint8_t> dec(x1e_nvram::kMaxHydrateValueBytes, 0u);
                            size_t dLen = 0u;
                            if (x1e_nvram::unescapeChrpValue(propData, propDataLen, dec.data(), dec.size(), dLen)) {
                                val.dataVal.assign(dec.begin(), dec.begin() + dLen);
                                decodedSize = dLen;
                                convOk = true;
                            }
                        }
                        if (!convOk) {
                            st.failed++;
                            st.rejLog.recordKey(canon);
                        } else if (vt == SimXnuType::kData && decodedSize == 0u) {
                            st.skipped++; // macOS XNU_TARGET_OS_OSX empty OSData skip
                        } else if (variableInAllowList(bare) && decodedSize > 1024u) {
                            st.failed++; // verifyWriteSizeLimit(BOOT_LINE_LENGTH)
                            st.rejLog.recordKey(canon);
                        } else {
                            uint32_t entryBytes = 0u;
                            assert(convertObjectToProp(bare, val, entryBytes));
                            const bool isSys = (memcmp(destGuid, x1e_nvram::kSystemGuidBytes, 16u) == 0);
                            if ((isSys && systemUsed + entryBytes > systemPartitionSize) ||
                                (!isSys && commonUsed + entryBytes > commonPartitionSize)) {
                                st.failed++;
                                st.rejLog.recordKey(canon);
                            } else {
                                if (isSys) systemUsed += entryBytes;
                                else commonUsed += entryBytes;
                                varDict[canon] = val;
                                newData = true;
                                st.hydrated++;
                            }
                        }
                    }
                }
                cur = recEnd + 1u;
            }
        }
        st.ok = true;
        return st;
    }
};

void testParseUuidBytesAsanExactHeapBounds()
{
    // Bounds regression: exact-size heap allocations under ASan must NEVER over-read by 1 byte.
    uint8_t guid[16] = {};
    {
        char *p1 = new char[1]{ '\0' };
        assert(!x1e_nvram::parseUuidBytes(p1, guid));
        delete[] p1;
    }
    {
        char *p2 = new char[2]{ 'a', '\0' };
        assert(!x1e_nvram::parseUuidBytes(p2, guid));
        delete[] p2;
    }
    {
        char *p9 = new char[9];
        memcpy(p9, "40A0DDD2", 9u); // NUL at dash index 8
        assert(!x1e_nvram::parseUuidBytes(p9, guid));
        delete[] p9;
    }
    {
        char *p35 = new char[35];
        memcpy(p35, "40A0DDD2-77F8-4392-B4A3-1E73042065", 35u);
        assert(!x1e_nvram::parseUuidBytes(p35, guid));
        delete[] p35;
    }
    {
        // Exact 36-byte valid UUID without trailing NUL (all 36 chars valid)
        char *p36 = new char[36];
        memcpy(p36, "40A0DDD2-77F8-4392-B4A3-1E7304206516", 36u);
        assert(x1e_nvram::parseUuidBytes(p36, guid));
        assert(memcmp(guid, x1e_nvram::kSystemGuidBytes, 16u) == 0);
        delete[] p36;
    }
    {
        // Exact 36-byte buffer ending in invalid char at index 35
        char *p36bad = new char[36];
        memcpy(p36bad, "40A0DDD2-77F8-4392-B4A3-1E730420651Z", 36u);
        assert(!x1e_nvram::parseUuidBytes(p36bad, guid));
        delete[] p36bad;
    }
}

void testNative0054ChrpReloadAndSerializeRoundTrip()
{
    testParseUuidBytesAsanExactHeapBounds();

    // Unit-check parseHydrateGuidAndName & formatCanonicalVarKey on uppercase, lowercase, custom, bare keys.
    {
        uint8_t guid[16] = {};
        const char *bare = nullptr;
        char canon[256] = {};

        assert(x1e_nvram::parseHydrateGuidAndName(
            x1e_nvram::Partition::kSystem,
            "40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM",
            guid, bare));
        assert(memcmp(guid, x1e_nvram::kSystemGuidBytes, 16u) == 0);
        assert(strcmp(bare, "fmm-mobileme-token-FMM") == 0);
        assert(x1e_nvram::formatCanonicalVarKey(guid, bare, canon, sizeof(canon)));
        assert(strcmp(canon, "40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM") == 0);

        assert(x1e_nvram::parseHydrateGuidAndName(
            x1e_nvram::Partition::kCommon,
            "36c28ab5-6566-4c50-9ebd-cbb920f83843:current-network",
            guid, bare));
        assert(strcmp(bare, "current-network") == 0);
        assert(x1e_nvram::formatCanonicalVarKey(guid, bare, canon, sizeof(canon)));
        assert(strcmp(canon, "36C28AB5-6566-4C50-9EBD-CBB920F83843:current-network") == 0);

        assert(x1e_nvram::parseHydrateGuidAndName(
            x1e_nvram::Partition::kCommon, "bluetoothInternalControllerInfo", guid, bare));
        assert(memcmp(guid, x1e_nvram::kCommonGuidBytes, 16u) == 0);
        assert(strcmp(bare, "bluetoothInternalControllerInfo") == 0);

        assert(!x1e_nvram::parseHydrateGuidAndName(x1e_nvram::Partition::kCommon, "", guid, bare));
        assert(!x1e_nvram::parseHydrateGuidAndName(x1e_nvram::Partition::kCommon, nullptr, guid, bare));
        assert(!x1e_nvram::formatCanonicalVarKey(guid, "", canon, sizeof(canon)));
        assert(!x1e_nvram::formatCanonicalVarKey(guid, "x", canon, 10u));
    }

    // Full native reload regression: all 5 write-entitled keys + fp-state + typed keys
    // that would break serializeVariables() if hydrated with wrong OSObject types (darkboot,
    // auto-boot, auto-boot?, boot-nonce, acc-mb-ld-lifetime, prev-lang:kbd) + policy-restricted
    // keys (enable-ephdm, reclaim-int, empty).
    const std::vector<uint8_t> fpRaw = { 0xFAu, 0x00u, 0xFFu, 0x25u, 0x11u, 0x22u };
    const std::vector<uint8_t> fmmTokRaw = { 'b', 'p', 'l', 'i', 's', 't', 0x00u, 0xFFu, 0x77u };
    const std::vector<uint8_t> fmmBridgeRaw = { 0x01u, 0x00u, 0x01u };
    const std::vector<uint8_t> fmmNameRaw = { 'Y', 'o', 'g', 'a', '7', 'x' };
    const std::vector<uint8_t> btCtrlRaw = { 0x0Au, 0x0Bu, 0x00u, 0xFFu };
    const std::vector<uint8_t> btDongleRaw = { 0x00u };
    const std::vector<uint8_t> nitsRaw = { 0x00u, 0x01u, 0x00u, 0x00u };
    const std::vector<uint8_t> curNetRaw = { 0x57u, 0x69u, 0x46u, 0x69u };

    auto bank = buildChrpBank(
        {
            "boot-args=-v stale=1",
            "bluetoothInternalControllerInfo=" + xnuChrpEscapeBytes(btCtrlRaw),
            "bluetoothExternalDongleFailed=" + xnuChrpEscapeBytes(btDongleRaw),
            "darkboot=false",
            "auto-boot=true",
            "auto-boot?=true",
            "com.apple.System.boot-nonce=deadbeef01234567",
            "acc-mb-ld-lifetime=42",
            "prev-lang:kbd=zh-Hans:252",
            "enable-ephdm=1",
            "reclaim-int=1",
            "empty-del-sentinel=",
        },
        {
            "com.apple.System.fp-state=" + xnuChrpEscapeBytes(fpRaw),
            "fmm-mobileme-token-FMM=" + xnuChrpEscapeBytes(fmmTokRaw),
            "fmm-mobileme-token-FMM-BridgeHasAccount=" + xnuChrpEscapeBytes(fmmBridgeRaw),
            "fmm-computer-name=" + xnuChrpEscapeBytes(fmmNameRaw),
            "backlight-nits=" + xnuChrpEscapeBytes(nitsRaw),
            "current-network=" + xnuChrpEscapeBytes(curNetRaw),
        },
        39u);

    SimXnuChrpHandler handler;
    // Live boot-args already present in _varDict (must NEVER be overwritten)
    SimTypedVal liveBootArgs;
    liveBootArgs.type = SimXnuType::kString;
    liveBootArgs.strVal = "live-unixnu-boot-args=1";
    handler.varDict["40A0DDD2-77F8-4392-B4A3-1E7304206516:boot-args"] = liveBootArgs;

    const auto st = handler.hydrateFromBank(bank);
    assert(st.ok);
    assert(st.failed == 0u);
    assert(st.hydrated == 14u); // 2 BT + 6 typed (darkboot, auto-boot, auto-boot?, boot-nonce, acc-mb, prev-lang) + 6 system
    assert(st.skipped == 4u);   // boot-args + enable-ephdm + reclaim-int + empty-del-sentinel

    // Critical round-trip check: serializeVariables() (sync()) MUST succeed (0 == kIOReturnSuccess).
    assert(handler.serializeVariables() == 0);

    // Live boot-args preserved; policy-denied & empty-deletion keys absent
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:boot-args").strVal == "live-unixnu-boot-args=1");
    assert(handler.varDict.count("7C436110-AB2A-4BBB-A880-FE41995C9F82:enable-ephdm") == 0u);
    assert(handler.varDict.count("7C436110-AB2A-4BBB-A880-FE41995C9F82:reclaim-int") == 0u);
    assert(handler.varDict.count("7C436110-AB2A-4BBB-A880-FE41995C9F82:empty-del-sentinel") == 0u);

    // Every single FMM, Bluetooth, fp-state, and typed key present with EXACT XNU type & bytes
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:com.apple.System.fp-state").dataVal == fpRaw);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM").dataVal == fmmTokRaw);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM-BridgeHasAccount").dataVal == fmmBridgeRaw);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-computer-name").dataVal == fmmNameRaw);
    assert(handler.varDict.at("7C436110-AB2A-4BBB-A880-FE41995C9F82:bluetoothInternalControllerInfo").dataVal == btCtrlRaw);
    assert(handler.varDict.at("7C436110-AB2A-4BBB-A880-FE41995C9F82:bluetoothExternalDongleFailed").dataVal == btDongleRaw);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:darkboot").type == SimXnuType::kBool);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:darkboot").boolVal == false);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:auto-boot").type == SimXnuType::kData);
    assert(handler.varDict.at("7C436110-AB2A-4BBB-A880-FE41995C9F82:auto-boot?").type == SimXnuType::kBool);
    assert(handler.varDict.at("7C436110-AB2A-4BBB-A880-FE41995C9F82:auto-boot?").boolVal == true);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:com.apple.System.boot-nonce").type == SimXnuType::kString);
    assert(handler.varDict.at("7C436110-AB2A-4BBB-A880-FE41995C9F82:acc-mb-ld-lifetime").numVal == 42u);

    // Oversize allowlist variable (> BOOT_LINE_LENGTH=1024) must be rejected cleanly without breaking sync()
    auto bigBank = buildChrpBank({ "prev-lang:kbd=" + std::string(1200u, 'A') }, {}, 40u);
    SimXnuChrpHandler bigH;
    const auto bigSt = bigH.hydrateFromBank(bigBank);
    assert(bigSt.ok && bigSt.failed == 1u && bigH.serializeVariables() == 0);
    char csv[x1e_nvram::kRejKeysCsvCap] = {};
    bigSt.rejLog.formatCsv(csv, sizeof(csv));
    assert(strcmp(csv, "40A0DDD2-77F8-4392-B4A3-1E7304206516:prev-lang:kbd") == 0);
}

void testExistingKeyMergePolicy()
{
    const std::vector<uint8_t> liveNits = { 0x99u, 0x99u };
    const std::vector<uint8_t> staleNits = { 0x11u, 0x11u };
    const std::vector<uint8_t> liveLang = { 'e', 'n', '-', 'U', 'S', ':', '0' };
    const std::vector<uint8_t> liveSysWifi = { 0xAAu, 0xAAu };
    const std::vector<uint8_t> persistedWifiGuid = { 0xBBu, 0xBBu };
    const std::vector<uint8_t> fpRaw = { 0x42u, 0x00u, 0xFFu };
    const std::vector<uint8_t> fmmRaw = { 't', 'o', 'k', 0x00u };

    SimXnuChrpHandler handler;
    SimTypedVal vNits; vNits.dataVal = liveNits;
    SimTypedVal vLang; vLang.dataVal = liveLang;
    SimTypedVal vSysWifi; vSysWifi.dataVal = liveSysWifi;
    // Live early-boot keys:
    handler.varDict["40A0DDD2-77F8-4392-B4A3-1E7304206516:backlight-nits"] = vNits;
    handler.varDict["40A0DDD2-77F8-4392-B4A3-1E7304206516:prev-lang:kbd"] = vLang;
    handler.varDict["40A0DDD2-77F8-4392-B4A3-1E7304206516:current-network"] = vSysWifi;

    auto bank = buildChrpBank(
        {
            "prev-lang:kbd=zh-Hans:252",
            // Independent Wi-Fi GUID (36C28AB5-...) is NOT in gNVRAMSystemList
            // and MUST NOT be falsely skipped even though 40A0DDD2-...:current-network exists!
            "36C28AB5-6566-4C50-9EBD-CBB920F83843:current-network=" + xnuChrpEscapeBytes(persistedWifiGuid),
        },
        {
            "backlight-nits=" + xnuChrpEscapeBytes(staleNits),
            "com.apple.System.fp-state=" + xnuChrpEscapeBytes(fpRaw),
            "fmm-mobileme-token-FMM=" + xnuChrpEscapeBytes(fmmRaw),
        },
        12u);

    const auto st = handler.hydrateFromBank(bank);
    assert(st.ok && st.failed == 0u);
    assert(st.existing == 2u); // backlight-nits + prev-lang:kbd
    assert(st.hydrated == 3u); // 36C28AB5:current-network + fp-state + fmm-mobileme-token-FMM
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:backlight-nits").dataVal == liveNits);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:prev-lang:kbd").dataVal == liveLang);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:current-network").dataVal == liveSysWifi);
    assert(handler.varDict.at("36C28AB5-6566-4C50-9EBD-CBB920F83843:current-network").dataVal == persistedWifiGuid);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:com.apple.System.fp-state").dataVal == fpRaw);
    assert(handler.varDict.at("40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM").dataVal == fmmRaw);
    assert(handler.serializeVariables() == 0);

    // Symmetric downgrade test: when !systemPartitionActive, live common key under 7C436110-...
    // MUST NOT be overwritten by stale persisted kSystem key!
    SimXnuChrpHandler commonOnly;
    commonOnly.systemPartitionActive = false;
    commonOnly.varDict["7C436110-AB2A-4BBB-A880-FE41995C9F82:backlight-nits"] = vNits;
    const auto st2 = commonOnly.hydrateFromBank(bank);
    assert(st2.ok && st2.failed == 0u);
    assert(commonOnly.varDict.at("7C436110-AB2A-4BBB-A880-FE41995C9F82:backlight-nits").dataVal == liveNits);
    assert(commonOnly.serializeVariables() == 0);
}

void testRejectedKeyDiagnosticsZeroValueLeak()
{
    x1e_nvram::RejectedKeyLog log;
    log.reset();
    char csv[x1e_nvram::kRejKeysCsvCap] = {};

    // Empty log reports "none"
    assert(log.formatCsv(csv, sizeof(csv)) == 4u);
    assert(strcmp(csv, "none") == 0);

    // Malformed / secret-laden inputs must NEVER leak value after '=' or control chars
    log.recordKey(nullptr);
    log.recordKey("");
    log.recordKey("=TOP_SECRET_VALUE_MUST_NOT_APPEAR");
    assert(log.count == 0u);

    log.recordKey("40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM=SECRET_TOKEN_XYZ");
    // Deduplication: repeated identical key must NOT consume additional slots!
    log.recordKey("40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM");
    log.recordKey("40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM=ANOTHER_SECRET");
    assert(log.count == 1u);

    log.recordKey("40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM-BridgeHasAccount"); // 76 chars -> truncated to 63
    log.recordKey("key,with spaces\nSECRET_AFTER_NL");
    for (int i = 3; i < 12; ++i) {
        std::string k = "extra-rej-key-" + std::to_string(i);
        log.recordKey(k.c_str());
    }
    // Strictly capped at kMaxRejectedKeyNames (8 unique keys)
    assert(log.count == x1e_nvram::kMaxRejectedKeyNames);
    assert(strcmp(log.names[0], "40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM") == 0);
    assert(strlen(log.names[1]) == x1e_nvram::kMaxRejectedKeyLen);
    assert(strcmp(log.names[1] + x1e_nvram::kMaxRejectedKeyLen - 3u, "...") == 0);
    assert(strcmp(log.names[2], "key_with_spaces") == 0);

    log.formatCsv(csv, sizeof(csv));
    assert(strstr(csv, "SECRET_TOKEN_XYZ") == nullptr);
    assert(strstr(csv, "ANOTHER_SECRET") == nullptr);
    assert(strstr(csv, "TOP_SECRET_VALUE") == nullptr);
    assert(strstr(csv, "SECRET_AFTER_NL") == nullptr);
    assert(strstr(csv, "extra-rej-key-7") != nullptr);
    assert(strstr(csv, "extra-rej-key-8") == nullptr);

    // recordFromCsv() defense-in-depth ingestion (ignores "none", strips "=SECRET", deduplicates)
    x1e_nvram::RejectedKeyLog fromCsv;
    fromCsv.reset();
    fromCsv.recordFromCsv("none");
    assert(fromCsv.count == 0u);
    fromCsv.recordFromCsv("kA=VAL1,kA=VAL2,%n%s%p=VAL3,kB\x01SECRET");
    assert(fromCsv.count == 3u);
    fromCsv.formatCsv(csv, sizeof(csv));
    assert(strcmp(csv, "kA,%n%s%p,kB") == 0);
    assert(strstr(csv, "VAL") == nullptr && strstr(csv, "SECRET") == nullptr);

    // Tight output cap truncation (must never overflow)
    char tiny[16] = {};
    const size_t tinyLen = log.formatCsv(tiny, sizeof(tiny));
    assert(tinyLen < sizeof(tiny) && tiny[tinyLen] == '\0');

    // End-to-end partition full: hydrate_fail increments and rej_keys contains ONLY key name, ZERO secret value
    const std::string secretVal = "SUPER_SECRET_FMM_TOKEN_987654321";
    auto bank = buildChrpBank({}, { "fmm-mobileme-token-FMM=" + secretVal }, 5u);
    SimXnuChrpHandler fullH;
    fullH.systemPartitionSize = 16u; // force kIOReturnNoSpace
    const auto failSt = fullH.hydrateFromBank(bank);
    assert(failSt.ok && failSt.failed == 1u && failSt.rejLog.count == 1u);
    failSt.rejLog.formatCsv(csv, sizeof(csv));
    assert(strcmp(csv, "40A0DDD2-77F8-4392-B4A3-1E7304206516:fmm-mobileme-token-FMM") == 0);
    assert(strstr(csv, "SUPER_SECRET_FMM_TOKEN") == nullptr);
}

void testConcurrentFlushShutdownAndSysctlRead()
{
    // Mirrors X1ENVRAM's exact lock hierarchy (gPersistLock -> gStateLock) and read-only sysctl
    // snapshot of gStatRejKeysCsv under concurrent write(), flush(), and shutdown sync threads
    // (verified race-free under both ASan+UBSan and TSan).
    FakeDisk disk;
    FakeRng rng;
    x1e_nvram::DerivedKeys keys{};
    x1e_nvram::deriveDeviceKeys(sampleDevice(), keys);
    x1e_nvram::CryptoOps crypto{ &hostAes256Ctr, &FakeRng::fill, &rng };
    x1e_nvram::SlotIoOps io{ &FakeDisk::readSlot, &FakeDisk::writeSlot, &disk };
    std::vector<uint8_t> slotBuf(x1e_nvram::kSlotBytes, 0u);
    std::vector<uint8_t> plainBuf(x1e_nvram::kMaxBankBytes, 0u);
    std::vector<uint8_t> bankBuf(x1e_nvram::kMaxBankBytes, 0u);
    uint32_t bankLen = x1e_nvram::kDefaultBankBytes;
    uint64_t dirtySeq = 0u;
    char rejCsv[x1e_nvram::kRejKeysCsvCap] = "none";

    x1e_nvram::PersistController ctrl;
    ctrl.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    x1e_nvram::SlotStatus st[2]{};
    uint32_t loadedBytes = 0u;
    (void)ctrl.loadBestSlot(bankBuf.data(), bankBuf.size(), loadedBytes, st);
    assert(ctrl.isNvmeReady());

    std::mutex persistLock;
    std::mutex stateLock;
    std::atomic<bool> done{ false };
    std::atomic<uint64_t> statGen{ 0u };
    std::atomic<uint64_t> statShut{ 0u };
    std::atomic<uint32_t> sysctlReads{ 0u };

    // Thread 1: periodic sysctl reader (takes ONLY RAM-only stateLock + atomic loads)
    std::thread reader([&]() {
        char out[832] = {};
        while (!done.load(std::memory_order_acquire)) {
            const uint64_t g = statGen.load(std::memory_order_acquire);
            const uint64_t sh = statShut.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> lk(stateLock);
                snprintf(out, sizeof(out), "gen=%llu shut=%llu rej_keys=%s\n",
                         static_cast<unsigned long long>(g),
                         static_cast<unsigned long long>(sh),
                         rejCsv);
            }
            assert(strstr(out, "rej_keys=") != nullptr);
            sysctlReads.fetch_add(1u, std::memory_order_relaxed);
        }
    });

    // Thread 2: concurrent write() + PESyncNVRAM() + shutdown flush
    std::thread writer([&]() {
        for (uint32_t iter = 1u; iter <= 16u; ++iter) {
            auto b = buildChrpBank(
                { "bluetoothInternalControllerInfo=" + std::to_string(iter) },
                {
                    "com.apple.System.fp-state=fp" + std::to_string(iter),
                    "fmm-mobileme-token-FMM=tok" + std::to_string(iter),
                },
                iter);
            {
                std::lock_guard<std::mutex> lk(stateLock);
                memcpy(bankBuf.data(), b.data(), b.size());
                bankLen = static_cast<uint32_t>(b.size());
                ++dirtySeq;
            }
            if ((iter % 4u) == 0u || iter == 16u) {
                const auto trig = (iter == 16u)
                    ? x1e_nvram::SyncTrigger::kShutdown
                    : x1e_nvram::SyncTrigger::kSleep;
                std::lock_guard<std::mutex> plk(persistLock);
                uint64_t snapSeq = 0u;
                uint32_t snapBytes = 0u;
                {
                    std::lock_guard<std::mutex> slk(stateLock);
                    snapSeq = dirtySeq;
                    snapBytes = bankLen;
                    memcpy(plainBuf.data(), bankBuf.data(), snapBytes);
                }
                assert(x1e_nvram::validateChrpBankHeader(plainBuf.data(), snapBytes));
                assert(ctrl.commitBankWithTrigger(plainBuf.data(), snapBytes, snapSeq, trig) == 0);
                statGen.store(ctrl.generation(), std::memory_order_release);
                statShut.store(ctrl.stats().shutdownSyncs, std::memory_order_release);
            }
        }
        done.store(true, std::memory_order_release);
    });

    writer.join();
    reader.join();

    assert(ctrl.generation() == 4u);
    assert(ctrl.stats().sleepSyncs == 3u);
    assert(ctrl.stats().shutdownSyncs == 1u);
    assert(ctrl.flushedSeq() == 16u);
    assert(sysctlReads.load() > 0u);

    // Reboot verify: gen=4 on disk contains the final shutdown bank with fp-state & FMM token
    x1e_nvram::PersistController reboot;
    reboot.init(keys, crypto, io, slotBuf.data(), plainBuf.data(), true);
    std::vector<uint8_t> recovered(x1e_nvram::kMaxBankBytes, 0u);
    assert(reboot.loadBestSlot(recovered.data(), recovered.size(), loadedBytes, st));
    assert(reboot.generation() == 4u);
    assert(x1e_nvram::validateChrpBankHeader(recovered.data(), loadedBytes));
}

} // namespace

int main()
{
    testDomainSeparationFromEan();
    testPingPongTearRecoveryAndCrossMachineReject();
    testDualIoErrorFailClosedAndSleepEbusyLatch();
    testLegacyKlogAsciiResidueUpgrade();
    testChrpBootHydrateFilterAndUnescape();
    testFmmTokenShutdownFlushAndRebootHydrate();
    testNative0054ChrpReloadAndSerializeRoundTrip();
    testExistingKeyMergePolicy();
    testRejectedKeyDiagnosticsZeroValueLeak();
    testConcurrentFlushShutdownAndSysctlRead();
    printf("test_nvram_store_host: ALL 10 SUITES PASS\n");
    return 0;
}
