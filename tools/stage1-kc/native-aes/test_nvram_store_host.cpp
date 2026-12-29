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
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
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
            "auto-boot=true",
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
    assert(sum.hydratedCount == 5u);
    assert(sum.skippedCount == 11u); // 5 boot-args variants + 2 IONVRAM + oblit + reset + boot-command + recovery-boot-mode
    assert(items.size() == 5u);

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

    // 2. prev-lang:kbd -> OSString (>256 B preserved without truncation, raw ASCII verbatim)
    assert(items[1].key == "prev-lang:kbd" && items[1].kind == x1e_nvram::ValueKind::kString);
    assert(items[1].val.size() == longLangVal.size());
    assert(memcmp(items[1].val.data(), longLangVal.data(), longLangVal.size()) == 0);

    // 3. auto-boot=true -> kBoolTrue
    assert(items[2].key == "auto-boot" && items[2].kind == x1e_nvram::ValueKind::kBoolTrue);

    // 4. P0-1 + P0-2: com.apple.System.fp-state MUST carry system GUID prefix and bit-exact RLE bytes
    assert(items[3].part == x1e_nvram::Partition::kSystem);
    assert(items[3].key == "40A0DDD2-77F8-4392-B4A3-1E7304206516:com.apple.System.fp-state");
    assert(items[3].kind == x1e_nvram::ValueKind::kData);
    assert(items[3].val == fpStateRaw);

    // 5. bare system-partition key also receives system GUID prefix and bit-exact RLE decode
    assert(items[4].part == x1e_nvram::Partition::kSystem);
    assert(items[4].key == std::string(x1e_nvram::kSystemGuidPrefix) + "custom-sys-blob");
    assert(items[4].val == sysBlobRaw);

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

} // namespace

int main()
{
    testDomainSeparationFromEan();
    testPingPongTearRecoveryAndCrossMachineReject();
    testDualIoErrorFailClosedAndSleepEbusyLatch();
    testLegacyKlogAsciiResidueUpgrade();
    testChrpBootHydrateFilterAndUnescape();
    printf("test_nvram_store_host: ALL 5 SUITES PASS\n");
    return 0;
}
