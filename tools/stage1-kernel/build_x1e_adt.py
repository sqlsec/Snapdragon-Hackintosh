#!/usr/bin/env python3
"""Generate a minimal Apple Device Tree (ADT) for Lenovo Yoga Slim 7x (X1E80100).

ADT binary encoding and CHRP NVRAM proxy structure follow UniXNU
(`refs/UniXNU_UniXNU/scripts/unixnu/devicetree.py`, BSD-2-Clause-Patent).
Hardware values come from on-device Stage 0 measurements on Yoga Slim 7x:
  - 12x Oryon CPUs across 3 clusters (MPIDR Aff2 = 0..2), 19.2 MHz CNTVCT
  - GICv3: GICD 0x17000000 (64 KiB), GICR 0x17080000 (3 MiB), stride 0x40000
  - PSCI method: smc
  - Contiguous ConventionalMemory window: 0x880000000 .. 0x1000000000 (30 GiB) on the
    default 32 GiB profile; 0x880000000 .. 0xC00000000 (14 GiB) on the 16 GiB profiles
"""
import argparse
import os
import re
import struct
import sys
import zlib
from pathlib import Path
from typing import Optional


def adt_node(name: str, properties=(), children=()) -> bytes:
    props = [("name", name.encode("ascii") + b"\0"), *properties]
    out = struct.pack("<II", len(props), len(children))
    for key, data in props:
        kbytes = key.encode("ascii")
        if len(kbytes) > 31:
            raise ValueError(f"ADT property name exceeds 31 bytes: {key}")
        out += struct.pack("<32sI", kbytes, len(data))
        out += data + bytes((-len(data)) % 4)
    return out + b"".join(children)


def u32(val: int) -> bytes:
    return struct.pack("<I", val)


def u64(val: int) -> bytes:
    return struct.pack("<Q", val)


def cstr(text: str) -> bytes:
    return text.encode("ascii") + b"\0"


_UUID_RE = re.compile(r"^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$")
_MAC_RE = re.compile(r"^[0-9a-fA-F]{2}(?::[0-9a-fA-F]{2}){5}$")
PRODUCT_ID_LEN = 20


def is_laa_mac(mac: bytes) -> bool:
    """Return True if the 6-byte MAC has the IEEE 802 locally administered (LAA, 0x02) bit set."""
    return len(mac) == 6 and bool(mac[0] & 0x02)


def _parse_bool_env(raw: str, name: str) -> bool:
    val = raw.strip().lower()
    if not val or val in ("0", "false", "no", "off"):
        return False
    if val in ("1", "true", "yes", "on"):
        return True
    raise ValueError(f"{name} must be a boolean (0/1/true/false/yes/no/on/off)")


def parse_unicast_mac(text: str, *, allow_laa: bool = True) -> bytes:
    """Validate and parse a 6-byte colon-separated non-zero unicast MAC (aa:bb:cc:dd:ee:ff)."""
    cleaned = text.strip()
    if not _MAC_RE.match(cleaned):
        raise ValueError(f"Invalid MAC address format (expected aa:bb:cc:dd:ee:ff): {text!r}")
    mac = bytes(int(b, 16) for b in cleaned.split(":"))
    if mac[0] & 0x01:
        raise ValueError(f"MAC address must be unicast (bit 0 of first octet must be 0): {text!r}")
    if not any(mac):
        raise ValueError("MAC address must not be all-zero (00:00:00:00:00:00)")
    if not allow_laa and is_laa_mac(mac):
        raise ValueError("MAC address must be globally administered (non-LAA, bit 1 of first octet must be 0)")
    return mac


def _load_machine_env() -> dict:
    """Read KEY=VALUE pairs from $X1E_MACHINE_ENV or <repo>/config/machine.env; the environment wins."""
    path = Path(os.environ.get("X1E_MACHINE_ENV", Path(__file__).resolve().parents[2] / "config" / "machine.env"))
    values = {}
    if path.is_file():
        for line in path.read_text().splitlines():
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                key, val = line.split("=", 1)
                values[key.strip()] = val.strip().strip('"').strip("'")
    for key in list(values) + [k for k in os.environ if k.startswith("X1E_")]:
        if key in os.environ:
            values[key] = os.environ[key]
    return values


def machine_identity() -> dict:
    env = _load_machine_env()
    missing = [k for k in ("X1E_SERIAL", "X1E_MLB", "X1E_ECID", "X1E_MAC_PREFIX", "X1E_ROOT_UUID", "X1E_BOOT_UUID")
               if not env.get(k)]
    if missing:
        raise SystemExit("config/machine.env is missing " + ", ".join(missing) +
                         " (run tools/gen-identity.py and tools/detect-disk-layout.py, see docs/*/install.md)")
    mac = bytes(int(b, 16) for b in env["X1E_MAC_PREFIX"].split(":"))
    if len(mac) != 4 or not (mac[0] & 0x02) or (mac[0] & 0x01):
        raise SystemExit("X1E_MAC_PREFIX must be 4 locally administered unicast bytes, e.g. 02:ab:cd:ef")
    wifi_hw_mac = None
    raw_wifi_mac = env.get("X1E_WIFI_HW_MAC", "").strip()
    if raw_wifi_mac:
        try:
            wifi_hw_mac = parse_unicast_mac(raw_wifi_mac)
        except ValueError as exc:
            raise SystemExit(f"X1E_WIFI_HW_MAC is invalid: {exc}")
    try:
        require_wifi_hw_mac = _parse_bool_env(env.get("X1E_REQUIRE_WIFI_HW_MAC", ""), "X1E_REQUIRE_WIFI_HW_MAC")
    except ValueError as exc:
        raise SystemExit(str(exc))
    out = {
        "serial": env["X1E_SERIAL"],
        "mlb": env["X1E_MLB"],
        "ecid": int(env["X1E_ECID"], 16),
        "mac_prefix": mac,
        "wifi_hw_mac": wifi_hw_mac,
        "require_wifi_hw_mac": require_wifi_hw_mac,
        "root_uuid": env["X1E_ROOT_UUID"].upper(),
        "boot_uuid": env["X1E_BOOT_UUID"].upper(),
    }
    for key in ("root_uuid", "boot_uuid"):
        if not _UUID_RE.match(out[key]):
            raise SystemExit(f"X1E_{key.upper()} is not a UUID: {out[key]}")
    return out


def empty_nvram_proxy():
    def header(name: bytes, size: int) -> bytearray:
        raw = bytearray(struct.pack("<BBH12s", 0x70, 0, size // 16, name))
        checksum = sum(raw)
        while checksum > 255:
            checksum = (checksum & 255) + (checksum >> 8)
        raw[1] = checksum
        return raw

    image = bytearray(8192)
    image[:16] = header(b"nvram", 32)
    image[32:48] = header(b"common", 16 + 2048)
    free_at = 32 + 16 + 2048
    image[free_at : free_at + 16] = header(b"free", len(image) - free_at)
    struct.pack_into("<I", image, 16, zlib.adler32(image[20:]))
    return [
        ("nvram-bank-size", u32(len(image))),
        ("nvram-bank-count", u32(1)),
        ("nvram-current-bank", u32(0)),
        ("nvram-proxy-data", bytes(image)),
    ]


# Official 26C62 IPSW 20-byte /product/product-id constants (FairPlayIOKit::GetProductID hard-checks len == 20 B):
#   - Mac16,1  (J604AP):  DeviceTree.j604ap.im4p
#   - Mac17,11 (K114cAP): DeviceTree.k114cap.im4p
_PRODUCT_ID_J604AP = bytes.fromhex("dce55e3a09f3162652f76f44f152f91ead498cf1")
_PRODUCT_ID_K114CAP = bytes.fromhex("d7d8c529da92e037b5c4ef4d7b51765b657f1de5")

# Model identity presets. Mac17,9 = MacBook Pro 14-inch M5 Pro: inferred (2026-12-08) from macOS 27.2.1 (26B131)'s
# AppleTopCaseDriverV2 actuator revisions, which follow the M4 Pro/Max order (Mac16,5..8 = 16" Max, 14" Max, 16" Pro, 14" Pro,
# revisions 11/10/11/10) for Mac17,6..9 (11/10/11/10). The model / regulatory / product-id values of the M5 Pro are not known:
# kept from Mac16,1 (J604AP) so every preset satisfies FairPlayIOKit::GetProductID's 20-byte length check.
IDENTITIES = {
    "Mac16,1": dict(
        desc="MacBook Pro (14-inch, Nov 2024)",
        soc="Apple M4 Pro",
        gpu="Apple M4 Pro GPU (Adreno X1-85)",
        product_id=_PRODUCT_ID_J604AP,
    ),
    "Mac17,9": dict(
        desc="MacBook Pro (14-inch, M5 Pro)",
        soc="Apple M5 Pro",
        gpu="Apple M5 Pro GPU (Adreno X1-85)",
        product_id=_PRODUCT_ID_J604AP,
    ),
    # 4.86/4.94 (2026-12-09): 完整 Mac17,11 / K114cAP (14-inch PROLED XDR Display) 外形与 MobileGestalt 属性，
    # 来自 UniXNU profiles/os/macos-27.3-26C5035r/profile.toml (BSD-2-Clause-Patent) 与 26B8132/26C60 官方 DeviceTree.k114cap.im4p；
    # 随着 26C60 CoreTypes.bundle 已补齐 Mac17,11 静态 UTType 与灵动岛笔记本图标，root_model 直接设为原生 "Mac17,11"。
    "Mac17,11": dict(
        root_model="Mac17,11",
        product_name="MacBook Pro (14-inch PROLED XDR Display)",
        desc="MacBook Pro (14-inch PROLED XDR Display)",
        soc="Apple M5 Pro",
        gpu="Apple M5 Pro GPU (Adreno X1-85)",
        target_type="K114c",
        target_sub_type="K114cAP",
        unique_model="K114cAP",
        fallback="Mac17,7",
        regulatory="A3375",
        product_id=_PRODUCT_ID_K114CAP,
        front_cam_offset=bytes.fromhex("00000000e12a0000e20000006400000000000000"),
        gamut="Rec2020",
        proled_k114=True,
    ),
}


DEFAULT_SOC = "x1e80100-83ed"
SOC_PROFILES = {
    # Yoga Slim 7x 83ED 32 GiB (Snapdragon X Elite X1E-78-100): 12 cores in 4+4+4, 8P+4E, 30 GiB high DRAM.
    "x1e80100-83ed": {
        "mpidrs": (
            0x00000, 0x00100, 0x00200, 0x00300,
            0x10000, 0x10100, 0x10200, 0x10300,
            0x20000, 0x20100, 0x20200, 0x20300,
        ),
        "dram_base": 0x880000000,
        "dram_size": 0x780000000,
        "ecore_count": 4,
    },
    # Yoga Slim 7x 83ED 16 GiB (Snapdragon X Elite X1E-78-100): same 12 cores in 4+4+4, 8P+4E,
    # but 14 GiB high DRAM instead of 30 GiB.
    "x1e-78-100-16g": {
        "mpidrs": (
            0x00000, 0x00100, 0x00200, 0x00300,
            0x10000, 0x10100, 0x10200, 0x10300,
            0x20000, 0x20100, 0x20200, 0x20300,
        ),
        "dram_base": 0x880000000,
        "dram_size": 0x380000000,
        "ecore_count": 4,
    },
    # Yoga Slim 7 14Q8X9 83ED 16 GiB (Snapdragon X Plus X1P-64-100): 10 online cores in 4+3+3
    # (cpu7 / 0x10300 and cpu11 / 0x20300 fused off), 14 GiB high DRAM, 7P+3E.
    "x1p-64-100-16g": {
        "mpidrs": (
            0x00000, 0x00100, 0x00200, 0x00300,
            0x10000, 0x10100, 0x10200,
            0x20000, 0x20100, 0x20200,
        ),
        "dram_base": 0x880000000,
        "dram_size": 0x380000000,
        "ecore_count": 3,
    },
    # Lenovo Yoga Air 14s Q8X9 / Yoga Slim 7x (83ED) X1P-64-100 32 GiB (10 cores 4+3+3, 7P+3E, 30 GiB high DRAM).
    "x1p-64-100-32g": {
        "mpidrs": (
            0x00000, 0x00100, 0x00200, 0x00300,
            0x10000, 0x10100, 0x10200,
            0x20000, 0x20100, 0x20200,
        ),
        "dram_base": 0x880000000,
        "dram_size": 0x780000000,
        "ecore_count": 3,
    },
}
_DEFAULT_PROFILE = SOC_PROFILES[DEFAULT_SOC]
# Opt-in ADT /chosen security-fuse profiles (closed-source AppleImage4 / AMFI consume these):
#   - "dev" (default, boot-verified safe): debug-enabled=1, production/security-mode/mix-n-match=0
#   - "prod-fuses" (opt-in A/B): certificate/effective production-status & security-mode=1;
#                                keeps debug-enabled=1 and mix-n-match-prevention-status=0
#   - "prod-all"   (opt-in A/B): retail Apple Silicon values for all 6 properties (debug=0, others=1)
ADT_SECURITY_PROFILES = ("dev", "prod-fuses", "prod-all")
DEFAULT_ADT_SECURITY_PROFILE = "dev"
# Guardrail: X1EWifi.cpp allocates its 32-bit coherent DMA pool from un-adopted < 4 GiB free runs.
MIN_HIGH_DRAM_BASE = 0x100000000


def parse_mpidrs(text: str) -> list[int]:
    vals = [int(tok.strip(), 0) for tok in text.split(",") if tok.strip()]
    if not vals:
        raise ValueError("MPIDR list must not be empty")
    if len(set(vals)) != len(vals):
        raise ValueError(f"Duplicate MPIDR in list: {text}")
    return vals


def build_adt(window_gib: int = 4, for_kc: bool = False, lp_sip0: int = 0, include_ramdisk: bool = True, include_addon: bool = False,
              display_gamut: str = "", ecore_count: int = _DEFAULT_PROFILE["ecore_count"], identity: str = "Mac17,9", root_model: str = "",
              dram_base: int = _DEFAULT_PROFILE["dram_base"], dram_size: int = _DEFAULT_PROFILE["dram_size"],
              mpidrs=_DEFAULT_PROFILE["mpidrs"],
              wifi_hw_mac: str = "", security_profile: str = DEFAULT_ADT_SECURITY_PROFILE,
              require_wifi_hw_mac: Optional[bool] = None) -> bytes:
    ident = IDENTITIES[identity]
    product_id = ident.get("product_id")
    if not isinstance(product_id, (bytes, bytearray)) or len(product_id) != PRODUCT_ID_LEN or not any(product_id):
        raise ValueError(f"Identity {identity!r} must define a non-zero {PRODUCT_ID_LEN}-byte /product/product-id")
    product_id = bytes(product_id)
    if security_profile not in ADT_SECURITY_PROFILES:
        raise ValueError(f"Unsupported security_profile={security_profile!r}; expected one of {ADT_SECURITY_PROFILES}")
    if not (1 <= window_gib <= 30) or (window_gib * 1024) % 2 != 0:
        raise ValueError("DarwinBoot window must be 1..30 GiB")
    if dram_base < MIN_HIGH_DRAM_BASE:
        raise ValueError(
            f"dram-base ({dram_base:#x}) must be >= 4 GiB ({MIN_HIGH_DRAM_BASE:#x}) "
            "to keep < 4 GiB RAM un-adopted for X1EWifi 32-bit DMA"
        )
    if dram_size <= 0 or (dram_size & 0x1fffff) != 0:
        raise ValueError(f"dram-size ({dram_size:#x}) must be a positive multiple of 2 MiB")
    window_bytes = window_gib << 30
    if window_bytes > dram_size or dram_base + dram_size >= 1 << 64:
        raise ValueError("DarwinBoot window must fit inside the high DRAM range")
    mpidr_list = list(mpidrs)
    # The first CPU is marked running. The governor maps only the 3 x 4 physical slots.
    if not mpidr_list or mpidr_list[0] != 0:
        raise ValueError("MPIDR list must start with the boot CPU (0)")
    if any(mpidr not in _DEFAULT_PROFILE["mpidrs"] for mpidr in mpidr_list):
        raise ValueError("MPIDR outside the three Oryon clusters")
    if len(set(mpidr_list)) != len(mpidr_list):
        raise ValueError("MPIDR list must not contain duplicates")
    if not 0 <= ecore_count < len(mpidr_list):
        raise ValueError("E-core count must leave at least one P-core")
    if len(mpidr_list) >= 4 and ecore_count < 2:
        raise ValueError(
            f"ecore_count={ecore_count} is unsafe for {len(mpidr_list)} CPUs: "
            "sched_amp requires >= 2 E-cores to prevent UTILITY/BG queue stalls"
        )

    # Per-machine identity (serial / MLB / ECID / MACs) comes from config/machine.env, generated by
    # tools/gen-identity.py. Every install must use its own values; nothing is hard-coded here.
    mid = machine_identity()
    serial_number = mid["serial"]
    mlb_serial = mid["mlb"]
    ecid = mid["ecid"]
    prov_udid = f"00008132-{ecid:016X}"
    # Unify /chosen/mac-address-en0 and /chosen/mac-address-wifi0 to the exact same 6-byte Wi-Fi MAC
    # (matching single-Wi-Fi MacBook Pro contract and preventing en0/wifi0/radio MAC split).
    # Optional X1E_WIFI_HW_MAC / --wifi-hw-mac supplies the WCN7850 permanent hardware MAC; when
    # omitted, fall back to a single deterministic LAA MAC derived from X1E_MAC_PREFIX (with an
    # explicit stderr warning, or a hard error when --require-wifi-hw-mac / X1E_REQUIRE_WIFI_HW_MAC=1).
    effective_require_hw_mac = mid["require_wifi_hw_mac"] if require_wifi_hw_mac is None else bool(require_wifi_hw_mac)
    if wifi_hw_mac and wifi_hw_mac.strip():
        primary_mac = parse_unicast_mac(wifi_hw_mac, allow_laa=not effective_require_hw_mac)
        mac_source = "cli"
    elif mid.get("wifi_hw_mac") is not None:
        primary_mac = mid["wifi_hw_mac"]
        mac_source = "env"
        if effective_require_hw_mac and is_laa_mac(primary_mac):
            raise ValueError(
                "X1E_WIFI_HW_MAC must be a globally administered (non-LAA, bit 1 of first octet == 0) "
                "6-byte unicast hardware MAC when --require-wifi-hw-mac / X1E_REQUIRE_WIFI_HW_MAC is enabled"
            )
    else:
        if effective_require_hw_mac:
            raise ValueError(
                "Missing Wi-Fi hardware MAC: --require-wifi-hw-mac / X1E_REQUIRE_WIFI_HW_MAC=1 requires "
                "a valid 6-byte non-LAA unicast hardware MAC via --wifi-hw-mac or X1E_WIFI_HW_MAC"
            )
        primary_mac = mid["mac_prefix"] + bytes([0x00, 0x01])
        mac_source = "fallback"

    if is_laa_mac(primary_mac):
        if mac_source == "fallback":
            print(
                "WARNING: build_x1e_adt: X1E_WIFI_HW_MAC / --wifi-hw-mac not set; falling back to a "
                "locally administered (LAA) MAC for /chosen/mac-address-{en0,wifi0}. Set X1E_WIFI_HW_MAC "
                "or pass --wifi-hw-mac with a permanent non-LAA hardware MAC (pass --require-wifi-hw-mac to enforce).",
                file=sys.stderr,
            )
        else:
            print(
                "WARNING: build_x1e_adt: configured Wi-Fi MAC has the locally administered (LAA, 0x02) bit set; "
                "use a permanent non-LAA hardware unicast MAC in X1E_WIFI_HW_MAC / --wifi-hw-mac "
                "(pass --require-wifi-hw-mac to enforce).",
                file=sys.stderr,
            )
    en0_mac = primary_mac
    wifi_mac = primary_mac
    bt_mac = mid["mac_prefix"] + bytes([0x00, 0x03])

    debug_enabled = 0 if security_profile == "prod-all" else 1
    prod_fuses = 1 if security_profile in ("prod-fuses", "prod-all") else 0
    mix_n_match_status = 1 if security_profile == "prod-all" else 0

    chosen_props = [
        ("random-seed", os.urandom(256)),
        ("dram-base", u64(dram_base)),
        ("dram-size", u64(dram_size)),
        ("dram-type", cstr("LPDDR5X")),
        ("dram-vendor", cstr("Samsung")),
        ("darwinboot-memory-size", u64(window_bytes)),
        ("darwinboot-memory-outside", bytes(16 * 16)),
        *empty_nvram_proxy(),
        ("debug-enabled", u32(debug_enabled)),
        ("chip-id", u32(0xfe00)),
        ("board-id", u32(0x20)),
        ("unique-chip-id", u64(ecid)),
        ("die-id", u64(ecid)),
        ("mlb-serial-number", cstr(mlb_serial)),
        ("provisioning-udid", cstr(prov_udid)),
        ("mac-address-en0", en0_mac),
        # Like iBoot on a Mac: MobileGestalt's Wi-Fi address (UDID inputs) reads /chosen mac-address-wifi0 first; without it every
        # process computing the UDID waited 5 s for an IONetworkController match ("giving up waiting for match", then "Could not
        # get wifi address"), e.g. system_profiler SPHardwareDataType / System Information. Unified with mac-address-en0.
        ("mac-address-wifi0", wifi_mac),
        ("mac-address-bluetooth0", bt_mac),
        ("osenvironment", cstr("main")),
        ("crypto-hash-method", cstr("sha2-384")),
        ("security-domain", u32(1)),
        ("certificate-production-status", u32(prod_fuses)),
        ("effective-production-status-ap", u32(prod_fuses)),
        ("certificate-security-mode", u32(prod_fuses)),
        ("effective-security-mode-ap", u32(prod_fuses)),
        ("gpu-model", cstr(ident["gpu"])),
        ("gpu-core-count", u32(12)),
    ]
    memmap_props = []
    if for_kc:
        # macOS 27 AppleImage4 requires /chosen/boot-manifest-hash (48-byte SHA-384)
        # to initialize its nonce magazine; DarwinBoot fills 16-byte {pa, len} in memory-map.
        chosen_props.append(("boot-manifest-hash", bytes(48)))
        # Stage 2.2b: APFS root volume matching + preboot UUID + minimal SysCfg v2 ('SCfg')
        # Note: explicit rd=md0 boot-arg still overrides root-matching for Stage 1.3/2.2a RAMDisk entries.
        root_uuid = mid["root_uuid"]   # APFS System volume ("Macintosh HD") UUID
        boot_uuid = mid["boot_uuid"]   # APFS Volume Group / Data volume UUID (Preboot/<uuid>)
        root_matching = (
            "<dict><key>IOProviderClass</key><string>IOMedia</string>"
            "<key>IOPropertyMatch</key><dict><key>UUID</key>"
            f"<string>{root_uuid}</string></dict></dict>"
        )
        chosen_props.extend([
            ("root-matching", cstr(root_matching)),
            ("boot-uuid", cstr(boot_uuid)),
            ("apfs-preboot-uuid", cstr(boot_uuid)),
            ("syscfg-v2-data", b"\xff" * 24),
            ("firmware-version", cstr("iBoot-13822.61.12")),
            ("system-firmware-version", cstr("iBoot-13822.61.12")),
            ("booter-version", cstr("iBoot-13822.61.12")),
            ("chip-epoch", u32(0)),
            ("mix-n-match-prevention-status", u32(mix_n_match_status)),
        ])
        memmap_props = [
            ("TrustCache", bytes(16)),
        ]
        if include_ramdisk:
            memmap_props.append(("RAMDisk", bytes(16)))
        if include_addon:
            # Stage 5 W4: DarwinBoot fills {pa, len} of <kernel>.gpuaddon here (WCN7850 firmware for X1EWifi).
            # Must be present exactly when the .gpuaddon file is next to the kernel, or DarwinBoot refuses to boot.
            memmap_props.append(("GpuAddon", bytes(16)))

    asmb_node = adt_node("asmb", properties=[("lp-sip0", u64(lp_sip0)), ("lp-sip1", u32(1))])
    chosen_node = adt_node(
        "chosen",
        properties=chosen_props,
        children=[adt_node("memory-map", properties=memmap_props), adt_node("manifest-properties"), asmb_node],
    )

    cpu_children = []
    # XNU's AMP scheduler (sched_amp) routes QOS_CLASS_UTILITY and QOS_CLASS_BACKGROUND
    # exclusively to E-cores via sched_amp_qos_max_parallelism() -> ecore_set->cpu_set_count.
    # If all Oryon cores are marked 'P', ecore_set is NULL (ecount == 0), so workqueue
    # sets wq_max_parallelism[UTILITY/BG] = 0 and no UTILITY/BACKGROUND dispatch blocks ever run
    # (breaking System Information.app and other macOS services). Mark the trailing cores
    # as 'E' (12-core 83ED default: cpu8..cpu11, 8P+4E; 10-core X1P-64-100 profile: 7P+3E).
    pcore_count = len(mpidr_list) - ecore_count
    for idx, mpidr in enumerate(mpidr_list):
        ctype = ord("P") if idx < pcore_count else ord("E")
        cpu_children.append(
            adt_node(
                f"cpu{idx}",
                properties=[
                    ("reg", u32(mpidr)),
                    ("state", cstr("running" if idx == 0 else "waiting")),
                    ("device_type", cstr("cpu")),
                    ("compatible", cstr("qcom,oryon")),
                    ("timebase-frequency", u32(19200000)),
                    ("cluster-type", u32(ctype)),
                ],
            )
        )
    cpus_node = adt_node("cpus", children=cpu_children)

    psci_node = adt_node(
        "psci",
        properties=[
            ("compatible", cstr("arm,psci-1.0")),
            ("method", cstr("smc")),
        ],
    )

    # arm-io base = 0x17000000, size = 0x01000000 (16 MiB)
    # GICD: offset 0x0, size 0x10000 -> 0x17000000
    # GICR: offset 0x80000, size 0x300000 -> 0x17080000
    intc_node = adt_node(
        "intc",
        properties=[
            ("compatible", cstr("arm,gic-v3")),
            ("reg", struct.pack("<QQQQ", 0x0, 0x10000, 0x80000, 0x300000)),
            ("redistributor-stride", u64(0x40000)),
            ("#interrupt-cells", u32(4)),
            ("#address-cells", u32(0)),
            ("interrupt-controller", b""),
        ],
    )
    gpu_node = adt_node(
        "gpu",
        properties=[
            ("compatible", cstr("paravirtualizedgraphics,gpu")),
        ],
    )
    # Yoga Slim 7x I2C1 @ 0x00B80000 (shared by ITE keyboard 0x3A and Synaptics touchpad 0x2C)
    # TLMM @ 0x0F100000 (stride 0x1000 per GPIO, GPIO_IN_OUT at +0x4, active-low):
    #   Keyboard ECKB:  addr 0x3A, desc reg 0x01, VID:PID 048D:8987, TLMM GPIO 67 -> 0x0F143000
    #   Touchpad TCPD:  addr 0x2C, desc reg 0x20, VID:PID 06CB:CF00, TLMM GPIO  3 -> 0x0F103000
    # NOTE: Keep /arm-io ranges as a single 24-byte entry (ArmCpu requires ranges->getLength() == 24),
    # and pass physical MMIO addresses via snapintosh,geni-phys / snapintosh,gpio-phys.
    kbd_node = adt_node(
        "i2c-hid-kbd",
        properties=[
            ("compatible", cstr("snapintosh,geni-i2c-hid")),
            ("snapintosh,geni-phys", u64(0x00B80000)),
            ("snapintosh,gpio-phys", u64(0x0F143000)),
            ("snapintosh,hid-address", u32(0x3A)),
            ("snapintosh,hid-descriptor-reg", u32(0x01)),
            ("snapintosh,hid-vendor-product", struct.pack("<II", 0x048D, 0x8987)),
            ("snapintosh,bus-hz", u32(400000)),
            ("snapintosh,poll-us", u32(8000)),
            ("snapintosh,irq-policy", u32(1)),
            ("snapintosh,attention", struct.pack("<II", 0x4, 1)),
            ("snapintosh,hid-product", cstr("Yoga Slim 7x Keyboard")),
        ],
    )
    tpd_node = adt_node(
        "i2c-hid-tpd",
        properties=[
            ("compatible", cstr("snapintosh,geni-i2c-hid")),
            ("snapintosh,geni-phys", u64(0x00B80000)),
            ("snapintosh,gpio-phys", u64(0x0F103000)),
            ("snapintosh,hid-address", u32(0x2C)),
            ("snapintosh,hid-descriptor-reg", u32(0x20)),
            ("snapintosh,bus-hz", u32(400000)),
            ("snapintosh,poll-us", u32(8000)),
            ("snapintosh,irq-policy", u32(1)),
            ("snapintosh,attention", struct.pack("<II", 0x4, 1)),
            ("snapintosh,hid-product", cstr("Yoga Slim 7x Touchpad")),
        ],
    )
    # Yoga Slim 7x Goodix 27C6:0123 Touchscreen on I2C9 @ 0x00A80000, addr 0x14, desc reg 0x01, TLMM GPIO 51 -> 0x0F133000
    ts_node = adt_node(
        "i2c-hid-ts",
        properties=[
            ("compatible", cstr("snapintosh,geni-i2c-hid")),
            ("snapintosh,geni-phys", u64(0x00A80000)),
            ("snapintosh,gpio-phys", u64(0x0F133000)),
            ("snapintosh,hid-address", u32(0x14)),
            ("snapintosh,hid-descriptor-reg", u32(0x01)),
            ("snapintosh,bus-hz", u32(400000)),
            ("snapintosh,poll-us", u32(8000)),
            ("snapintosh,irq-policy", u32(1)),
            ("snapintosh,attention", struct.pack("<II", 0x4, 1)),
            ("snapintosh,hid-product", cstr("Yoga Slim 7x Touchscreen")),
        ],
    )
    bt_node = adt_node(
        "bluetooth",
        properties=[
            ("device_type", cstr("bluetooth")),
            ("compatible", cstr("qcom,wcn7850-bt")),
            ("transport-encoding", u32(1)),
            ("transport-speed", u32(3200000)),
            ("local-mac-address", bt_mac),
        ],
    )
    devices = [intc_node, gpu_node, kbd_node, tpd_node, ts_node, bt_node]
    if os.environ.get("X1E_KC_PROFILE") in ("26C60", "26C60-control"):
        devices.append(adt_node(
            "ane",
            properties=[
                ("device_type", cstr("ane")),
                ("compatible", cstr("ane,t8132")),
                ("ane-type", u32(0xd0)),
            ],
        ))
    arm_io_node = adt_node(
        "arm-io",
        properties=[
            ("device_type", cstr("arm-io")),
            ("soc-generation", cstr("H16G")),
            ("#address-cells", u32(2)),
            ("#size-cells", u32(2)),
            ("ranges", struct.pack("<QQQ", 0, 0x17000000, 0x01000000)),
        ],
        children=devices,
    )

    product_props = [
        ("product-name", cstr(ident.get("product_name", "MacBook Pro"))),
        ("product-description", cstr(ident["desc"])),
        ("product-soc-name", cstr(ident["soc"])),
        ("sub-product-type", cstr(identity)),
        ("unique-model", cstr(ident.get("unique_model", identity))),
        *([("fdr-product-type", cstr(identity)), ("compatible-device-fallback", cstr(ident["fallback"]))]
          if "fallback" in ident else []),
        ("partition-style", cstr("macOS")),
        ("product-id", product_id),
    ]
    if ident.get("proled_k114"):
        gamut_val = display_gamut if display_gamut else ident["gamut"]
        product_props.extend([
            ("front-cam-offset-from-center", ident["front_cam_offset"]),
            ("compatible-app-variant", cstr("MacFamily20,1")),
            ("app-macho-architecture", cstr("arm64")),
            ("artwork-device-idiom", cstr("mac")),
            ("artwork-display-gamut", cstr(gamut_val)),
            ("ideal-screen-colorspace", cstr("P3A")),
            ("artwork-dynamic-displaymode", cstr("0")),
            ("framebuffer-identifier", cstr("0")),
            ("chrome-identifier", cstr("0")),
            ("graphics-featureset-class", cstr("APPLE10")),
            ("graphics-featureset-fallbacks", cstr("APPLE9:APPLE8:APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0")),
            ("mobiledevice-min-ver", cstr("1857")),
            ("udid-version", u32(2)),
            ("artwork-scale-factor", u32(2)),
            ("artwork-device-subtype", u32(1986)),
            ("device-perf-memory-class", u32(16)),
            ("allow-32bit-apps", u32(1)),
            ("oled-display", u32(1)),
            ("has-round-cornered-mac-display", u32(1)),
            ("partially-occluded-display", u32(1)),
            ("supports-burnin-mitigation", u32(1)),
            ("display-mirroring", u32(1)),
            ("sandman-support", u32(1)),
            ("lockdown-certtype", u32(1)),
            ("has-virtualization", u32(1)),
            ("upgradeable-memory", u32(0)),
            ("single-stage-boot", u32(1)),
            ("dual-iboot-support", u32(1)),
            ("atomic-firmware-update-support", u32(1)),
            ("ptp-large-files", u32(1)),
        ])
    elif display_gamut:
        # CoreAnimation picks a 10-bit 2-plane 'b3a8' framebuffer for a wide-gamut display (MobileGestalt's ArtworkDisplayGamut,
        # Mac16,1's table entry is wide); "sRGB" asks for plain 8-bit 'BGRA' (4 B/px, one plane, cheaper to compose and copy).
        product_props.append(("artwork-display-gamut", cstr(display_gamut)))
    product_node = adt_node("product", properties=product_props)

    effective_root_model = root_model if root_model else ident.get("root_model", identity)
    root_compat = b"lenovo,yoga-slim7x\0" + identity.encode() + b"\0qcom,x1e80100\0"
    if "target_sub_type" in ident:
        # 将 target_sub_type (如 K114cAP) 放到 compatible[0] 使 hw.target 与 HWModelStr 匹配真机分支；切勿放入 AppleARM。
        root_compat = ident["target_sub_type"].encode() + b"\0" + identity.encode() + b"\0"
        if effective_root_model != identity:
            root_compat += effective_root_model.encode() + b"\0"
        root_compat += b"lenovo,yoga-slim7x\0qcom,x1e80100\0"
    target_props = ([("target-type", cstr(ident["target_type"])), ("target-sub-type", cstr(ident["target_sub_type"]))]
                    if "target_type" in ident else [])
    return adt_node(
        "device-tree",
        properties=[
            ("compatible", root_compat),
            ("#address-cells", u32(2)),
            ("#size-cells", u32(2)),
            ("model", cstr(effective_root_model)),
            *target_props,
            ("manufacturer", cstr("Apple Inc.")),
            ("serial-number", cstr(serial_number)),
            ("model-number", cstr("MX2H3")),
            ("region-info", cstr("CH/A")),
            ("mlb-serial-number", cstr(mlb_serial)),
            ("regulatory-model-number", cstr(ident.get("regulatory", "A3112"))),
            ("secure-root-prefix", cstr("md")),
        ],
        children=[
            chosen_node,
            cpus_node,
            psci_node,
            arm_io_node,
            adt_node("defaults", properties=[("sleep-disabled", u32(1)), ("vmm-present", u32(0))]),
            adt_node("options"),
            product_node,
        ],
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--window-gib", type=int, default=4)
    parser.add_argument("--for-kc", action="store_true", help="Include boot-manifest-hash, TrustCache and RAMDisk placeholders")
    parser.add_argument("--no-ramdisk", action="store_true", help="Omit /chosen/memory-map/RAMDisk (required for real APFS libignition boot)")
    parser.add_argument("--addon", action="store_true", help="Add /chosen/memory-map/GpuAddon (needs <kernel>.gpuaddon on the ESP)")
    parser.add_argument("--lp-sip0", type=lambda s: int(s, 0), default=None)
    parser.add_argument("--display-gamut", default="", help='/product artwork-display-gamut, e.g. "sRGB" (empty: use the identity profile)')
    parser.add_argument("--identity", default="Mac17,9", choices=sorted(IDENTITIES), help="Model identity (default Mac17,9 = 14-inch M5 Pro)")
    parser.add_argument("--root-model", default="", help="Override root device-tree 'model' property (default: identity preset)")
    parser.add_argument("--soc", choices=sorted(SOC_PROFILES), default=DEFAULT_SOC,
                        help="SoC/board profile: x1e80100-83ed (default: 12-core 32 GiB), "
                             "x1e-78-100-16g (12-core 16 GiB) or x1p-64-100-16g (10-core 4+3+3 16 GiB)")
    parser.add_argument("--ecore-count", type=int, default=None,
                        help="Number of trailing CPUs marked cluster-type 'E' for sched_amp (default: profile value)")
    parser.add_argument("--dram-base", type=lambda s: int(s, 0), default=None,
                        help="High DRAM physical base (>= 4 GiB, keeps <4 GiB un-adopted for X1EWifi 32-bit DMA)")
    parser.add_argument("--dram-size", type=lambda s: int(s, 0), default=None,
                        help="High DRAM physical span in bytes (2 MiB aligned)")
    parser.add_argument("--mpidrs", type=parse_mpidrs, default=None,
                        help="Comma-separated hex MPIDR reg values for online CPUs")
    parser.add_argument("--wifi-hw-mac", default="",
                        help="Optional 6-byte unicast Wi-Fi hardware MAC (aa:bb:cc:dd:ee:ff); overrides X1E_WIFI_HW_MAC for both mac-address-en0 and mac-address-wifi0")
    parser.add_argument("--require-wifi-hw-mac", action="store_true", default=False,
                        help="Fail unless a valid 6-byte non-LAA unicast hardware MAC is provided via --wifi-hw-mac or X1E_WIFI_HW_MAC (env: X1E_REQUIRE_WIFI_HW_MAC=1; default: off)")
    parser.add_argument("--adt-security-profile", choices=ADT_SECURITY_PROFILES, default=None,
                        help="Opt-in /chosen security-fuse profile: dev (default, boot-safe), prod-fuses (production/security-mode=1, debug=1, mix-n-match=0), or prod-all (all 6 retail values)")
    parser.add_argument("--adt-prod-fuses", action="store_true",
                        help="Shorthand alias for --adt-security-profile prod-fuses (opt-in A/B testing only)")
    parser.add_argument(
        "--output",
        type=Path,
        default=Path(__file__).resolve().parents[2] / "build/efi/kernel-x1e.macho.adt",
    )
    args = parser.parse_args()
    if args.adt_prod_fuses:
        if args.adt_security_profile is not None and args.adt_security_profile != "prod-fuses":
            parser.error("--adt-prod-fuses cannot be combined with a different --adt-security-profile")
        security_profile = "prod-fuses"
    else:
        security_profile = args.adt_security_profile or DEFAULT_ADT_SECURITY_PROFILE
    if args.wifi_hw_mac:
        try:
            parse_unicast_mac(args.wifi_hw_mac, allow_laa=not args.require_wifi_hw_mac)
        except ValueError as exc:
            parser.error(f"--wifi-hw-mac: {exc}")
    prof = SOC_PROFILES[args.soc]
    ecore_count = prof["ecore_count"] if args.ecore_count is None else args.ecore_count
    dram_base = prof["dram_base"] if args.dram_base is None else args.dram_base
    dram_size = prof["dram_size"] if args.dram_size is None else args.dram_size
    mpidrs = prof["mpidrs"] if args.mpidrs is None else args.mpidrs
    lp_sip0 = args.lp_sip0 if args.lp_sip0 is not None else (0x2 if args.for_kc else 0x0)
    try:
        adt_bytes = build_adt(args.window_gib, for_kc=args.for_kc, lp_sip0=lp_sip0, include_ramdisk=not args.no_ramdisk, include_addon=args.addon,
                              display_gamut=args.display_gamut, ecore_count=ecore_count, identity=args.identity, root_model=args.root_model,
                              dram_base=dram_base, dram_size=dram_size, mpidrs=mpidrs,
                              wifi_hw_mac=args.wifi_hw_mac, security_profile=security_profile,
                              require_wifi_hw_mac=True if args.require_wifi_hw_mac else None)
    except ValueError as exc:
        parser.error(str(exc))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(adt_bytes)
    print(f"Built ADT: {args.output} ({len(adt_bytes)} bytes, soc={args.soc}, sec={security_profile}, cpus={len(mpidrs)}, dram={dram_base:#x}+{dram_size:#x}, window={args.window_gib} GiB, for_kc={args.for_kc}, lp_sip0={lp_sip0:#x}, ecores={ecore_count}, identity={args.identity})")


if __name__ == "__main__":
    main()
