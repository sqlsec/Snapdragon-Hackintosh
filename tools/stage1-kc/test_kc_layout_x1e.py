#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host regression tests for the kc_layout_x1e.py pure layout rewrite."""
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from kc_layout_x1e import (  # noqa: E402
    ALL_MARKERS,
    DEFAULT_BORROW_PAGES,
    OTHER_MARKERS,
    PAGE,
    LayoutError,
    borrow_pages_from_env,
    compressed_reservation_enabled,
    rewrite_segaddrs,
)

BOOT_PLACE = 0x3C90000
BOOT_SIZE = 0x94000
RESERVED_END = 0x3D34000


def fresh_segaddrs(*, boot_place=BOOT_PLACE, reserved_end=RESERVED_END,
                   markers=ALL_MARKERS, step=PAGE) -> str:
    return (
        "# generated segaddrs\n"
        "KB=0xfffffff007004000\n"
        "a() { printf -- \"-Wl,-segaddr,%s,0x%x \" \"$1\" $((KB + $2)); }\n"
        "{\n"
        f"a __TEXT 0x4000; a __DATA_CONST 0x824000; a __BOOTDATA {boot_place:#x}; "
        "a __PRELINK_TEXT 0x38a8000;\n"
        f"o={reserved_end:#x}; for n in {' '.join(markers)}; "
        f"do a $n $o; o=$((o+{step:#x})); done\n"
        "a __LINKINFO 0x3e90000\n"
        "} | sed 's/ $//'\n"
    )


def marker_positions(text: str):
    """Return marker -> address from both the fresh loop and the adjusted line."""
    import re
    positions = {}
    fresh = re.search(r"(?m)^o=(0x[0-9a-fA-F]+); for n in ([^;]+);", text)
    if fresh:
        base = int(fresh.group(1), 16)
        for index, name in enumerate(fresh.group(2).split()):
            positions[name] = base + index * PAGE
        return positions
    adjusted = re.search(
        r"(?m)^a __PRELINK_DATA (0x[0-9a-fA-F]+); o=(0x[0-9a-fA-F]+); for n in ([^;]+);", text
    )
    assert adjusted, text
    positions["__PRELINK_DATA"] = int(adjusted.group(1), 16)
    base = int(adjusted.group(2), 16)
    for index, name in enumerate(adjusted.group(3).split()):
        positions[name] = base + index * PAGE
    return positions


class EnvGateTests(unittest.TestCase):
    def test_only_target_configuration_enables_compression(self):
        self.assertTrue(compressed_reservation_enabled(
            {"X1E_KC_PROFILE": "26C62", "KERNEL_CONFIG": "DEVELOPMENT", "X1E_USB4": "1"}))
        self.assertTrue(compressed_reservation_enabled(
            {"X1E_KC_PROFILE": "26C62", "X1E_USB4": "1"}))  # KERNEL_CONFIG defaults to DEVELOPMENT
        for env in (
            {"X1E_KC_PROFILE": "26C62", "KERNEL_CONFIG": "DEVELOPMENT", "X1E_USB4": "0"},
            {"X1E_KC_PROFILE": "26C62", "KERNEL_CONFIG": "DEVELOPMENT"},
            {"X1E_KC_PROFILE": "26C60", "KERNEL_CONFIG": "DEVELOPMENT", "X1E_USB4": "1"},
            {"X1E_KC_PROFILE": "26C62-control", "KERNEL_CONFIG": "DEVELOPMENT", "X1E_USB4": "1"},
            {"X1E_KC_PROFILE": "26C62", "KERNEL_CONFIG": "RELEASE", "X1E_USB4": "1"},
            {"X1E_KC_PROFILE": "26C62", "KERNEL_CONFIG": "development", "X1E_USB4": "1"},
            {"X1E_KC_PROFILE": "26C62", "KERNEL_CONFIG": "DEVELOPMENT", "X1E_USB4": "yes"},
        ):
            self.assertFalse(compressed_reservation_enabled(env), env)

    def test_borrow_pages_environment(self):
        self.assertEqual(borrow_pages_from_env({}), DEFAULT_BORROW_PAGES)
        self.assertEqual(borrow_pages_from_env({"X1E_KC_PRELINK_BORROW_PAGES": "1"}), 1)
        self.assertEqual(borrow_pages_from_env({"X1E_KC_PRELINK_BORROW_PAGES": " 3 "}), 3)
        for raw in ("0", "-1", "abc", "2.5"):
            with self.assertRaises(LayoutError, msg=raw):
                borrow_pages_from_env({"X1E_KC_PRELINK_BORROW_PAGES": raw})


class RewriteTests(unittest.TestCase):
    def test_non_target_is_byte_identical(self):
        text = fresh_segaddrs()
        for env in (
            {"X1E_KC_PROFILE": "26C60", "KERNEL_CONFIG": "DEVELOPMENT", "X1E_USB4": "1"},
            {"X1E_KC_PROFILE": "26C62", "KERNEL_CONFIG": "DEVELOPMENT", "X1E_USB4": "0"},
            {"X1E_KC_PROFILE": "26C62", "KERNEL_CONFIG": "RELEASE", "X1E_USB4": "1"},
        ):
            enabled = compressed_reservation_enabled(env)
            self.assertEqual(rewrite_segaddrs(text, boot_size=BOOT_SIZE, enabled=enabled), text)
        # Disabled returns arbitrary text untouched, even if not a recognized layout.
        self.assertEqual(rewrite_segaddrs("not a layout\n", boot_size=BOOT_SIZE, enabled=False),
                         "not a layout\n")

    def test_target_rewrite_only_moves_prelink_data_marker(self):
        text = fresh_segaddrs()
        original = marker_positions(text)
        result = rewrite_segaddrs(text, boot_size=BOOT_SIZE, borrow_pages=2)
        adjusted = marker_positions(result)
        self.assertEqual(adjusted["__PRELINK_DATA"], RESERVED_END - 2 * PAGE)
        self.assertEqual(adjusted["__PRELINK_INFO"], RESERVED_END + PAGE)
        for name in OTHER_MARKERS:
            self.assertEqual(adjusted[name], original[name], name)
        self.assertIn(f"a __PRELINK_DATA {RESERVED_END - 2 * PAGE:#x}; "
                      f"o={RESERVED_END + PAGE:#x}; for n in {' '.join(OTHER_MARKERS)};", result)
        self.assertNotIn("for n in __PRELINK_DATA", result)
        # Everything except the rewritten loop line is untouched.
        self.assertEqual(result.splitlines()[:5], text.splitlines()[:5])
        self.assertEqual(result.splitlines()[6:], text.splitlines()[6:])

    def test_borrow_boundaries(self):
        text = fresh_segaddrs()
        one = rewrite_segaddrs(text, boot_size=BOOT_SIZE, borrow_pages=1)
        self.assertEqual(marker_positions(one)["__PRELINK_DATA"], RESERVED_END - PAGE)
        # Borrowing the whole 4-page margin is allowed (marker lands on boot end).
        all_four = rewrite_segaddrs(text, boot_size=BOOT_SIZE, borrow_pages=4)
        self.assertEqual(marker_positions(all_four)["__PRELINK_DATA"], BOOT_PLACE + BOOT_SIZE)
        # Exact one-page margin.
        tight = fresh_segaddrs(reserved_end=BOOT_PLACE + BOOT_SIZE + PAGE)
        self.assertEqual(marker_positions(
            rewrite_segaddrs(tight, boot_size=BOOT_SIZE, borrow_pages=1))["__PRELINK_DATA"],
            BOOT_PLACE + BOOT_SIZE)
        with self.assertRaises(LayoutError):
            rewrite_segaddrs(tight, boot_size=BOOT_SIZE, borrow_pages=2)
        with self.assertRaises(LayoutError):
            rewrite_segaddrs(text, boot_size=BOOT_SIZE, borrow_pages=5)

    def test_alignment_and_size_validation(self):
        text = fresh_segaddrs()
        cases = (
            (dict(boot_size=BOOT_SIZE), fresh_segaddrs(boot_place=BOOT_PLACE + 1)),
            (dict(boot_size=BOOT_SIZE + 1), text),
            (dict(boot_size=0), text),
            (dict(boot_size=-PAGE), text),
            (dict(boot_size=BOOT_SIZE), fresh_segaddrs(reserved_end=RESERVED_END + 1)),
            # boot_end beyond the reserved end
            (dict(boot_size=0x104000), text),
        )
        for kwargs, candidate in cases:
            with self.assertRaises(LayoutError, msg=str(kwargs)):
                rewrite_segaddrs(candidate, **kwargs)
        for borrow in (0, -1, True, "2", 2.0):
            with self.assertRaises(LayoutError, msg=repr(borrow)):
                rewrite_segaddrs(text, boot_size=BOOT_SIZE, borrow_pages=borrow)

    def test_unknown_layout_rejected(self):
        bad_layouts = [
            fresh_segaddrs().replace(f"a __BOOTDATA {BOOT_PLACE:#x}; ", ""),
            fresh_segaddrs().replace("a __BOOTDATA", "a __BOOTDATA 0x1; a __BOOTDATA"),
            fresh_segaddrs(markers=ALL_MARKERS[:-1]),
            fresh_segaddrs(markers=("__PRELINK_DATA", "__PRELINK_INFO", "__PLK_TEXT_EXEC",
                                    "__PLK_DATA_CONST", "__PLK_LLVM_COV", "__PLK_LINKEDIT", "__EXTRA")),
            fresh_segaddrs(markers=("__PRELINK_DATA", "__PRELINK_INFO")),
            fresh_segaddrs(step=0x8000),
            fresh_segaddrs().replace("for n in __PRELINK_DATA", "for n in __PLK_DATA_CONST"),
            fresh_segaddrs() + fresh_segaddrs(),
            # The older first-round layout shifted __PRELINK_INFO down; reject it.
            fresh_segaddrs().replace(
                f"o={RESERVED_END:#x}; for n in {' '.join(ALL_MARKERS)}; "
                f"do a $n $o; o=$((o+{PAGE:#x})); done",
                f"a __PRELINK_DATA {BOOT_PLACE + BOOT_SIZE:#x}; o={RESERVED_END:#x}; "
                f"for n in {' '.join(OTHER_MARKERS)}; do a $n $o; o=$((o+{PAGE:#x})); done",
            ),
        ]
        for candidate in bad_layouts:
            with self.assertRaises(LayoutError, msg=candidate.splitlines()[6] if len(candidate.splitlines()) > 6 else candidate):
                rewrite_segaddrs(candidate, boot_size=BOOT_SIZE, borrow_pages=2)

    def test_idempotent_and_repeat_generation(self):
        text = fresh_segaddrs()
        first = rewrite_segaddrs(text, boot_size=BOOT_SIZE, borrow_pages=2)
        self.assertEqual(rewrite_segaddrs(first, boot_size=BOOT_SIZE, borrow_pages=2), first)
        self.assertEqual(rewrite_segaddrs(text, boot_size=BOOT_SIZE, borrow_pages=2), first)


if __name__ == "__main__":
    unittest.main()
