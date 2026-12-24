# SPDX-License-Identifier: MIT
"""Host tests for menubar_logo.py using a synthetic minimal TrueType font."""
import hashlib
import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

if __package__:
    from . import menubar_logo as ml
else:
    import menubar_logo as ml

OLD_GLYPH = struct.pack('>hhhhh', 1, 95, -11, 120, 140) + struct.pack('>HH', 0, 0) + b'\x01' + struct.pack('>hh', 60, 80)
NEW_GLYPH = struct.pack('>hhhhh', 1, 30, 82, 156, 208) + struct.pack('>HH', 0, 0) + b'\x01' + struct.pack('>hh', 30, 82)
OTHER_GLYPH = struct.pack('>hhhhh', 1, 10, 0, 110, 100) + struct.pack('>HH', 0, 0) + b'\x01' + struct.pack('>hh', 10, 0)
EMPTY = b''


def checksum(data):
    data += b'\0' * ((-len(data)) % 4)
    return sum(struct.unpack(f'>{len(data) // 4}I', data)) & 0xffffffff


def build_font(short_loca=False):
    glyphs = [EMPTY, OTHER_GLYPH, OLD_GLYPH, EMPTY]
    offsets = [0]
    glyf = bytearray()
    for g in glyphs:
        if short_loca and len(g) % 2:
            g += b'\0'
        offsets.append(offsets[-1] + len(g))
        glyf += g
    loca = b''.join(struct.pack('>H' if short_loca else '>I', o // 2 if short_loca else o) for o in offsets)
    head = bytearray(54)
    struct.pack_into('>H', head, 18, 2048)
    struct.pack_into('>Q', head, 28, 0x11111111)
    struct.pack_into('>h', head, 50, 0 if short_loca else 1)
    maxp = struct.pack('>IH', 0x00010000, 4) + bytes(24)
    hhea = bytearray(36)
    struct.pack_into('>H', hhea, 34, 3)
    hmtx = struct.pack('>HhHhHhh', 500, 10, 600, 20, 700, 30, 40)
    sub = struct.pack('>HHIII', 12, 0, 28, 0, 1) + struct.pack('>III', 0xF8FF, 0xF8FF, 2)
    cmap = struct.pack('>HHHHI', 0, 1, 3, 10, 12) + sub
    tables = {
        'head': bytes(head), 'maxp': maxp, 'hhea': bytes(hhea), 'hmtx': hmtx,
        'loca': loca, 'glyf': bytes(glyf), 'cmap': cmap,
    }
    return pack_independent(tables)


def pack_independent(tables):
    tags = sorted(tables)
    n = len(tags)
    entry = n.bit_length() - 1
    search = 16 << entry
    head = struct.pack('>IHHHH', 0x00010000, n, search, entry, n * 16 - search)
    data = bytearray()
    offsets = {}
    pos = 12 + 16 * n
    zeroed = {t: (tables[t][:8] + b'\0\0\0\0' + tables[t][12:]) if t == 'head' else tables[t] for t in tags}
    for tag in tags:
        blob = zeroed[tag]
        offsets[tag] = pos
        data += blob + b'\0' * ((-len(blob)) % 4)
        pos += len(blob) + (-len(blob)) % 4
    directory = b''.join(struct.pack('>4sIII', t.encode('latin1'), checksum(zeroed[t]), offsets[t], len(tables[t])) for t in tags)
    out = bytearray(head + directory + data)
    struct.pack_into('>I', out, offsets['head'] + 8, (0xB1B0AFBA - checksum(bytes(out))) & 0xffffffff)
    return bytes(out)


class MenubarLogoTests(unittest.TestCase):
    def test_embedded_glyph_is_arch(self):
        self.assertEqual(len(ml.GLYPH), 171)
        self.assertEqual(struct.unpack_from('>hhhhh', ml.GLYPH, 0), (1, 30, 82, 1396, 1448))

    def test_patch_replaces_only_target_glyph(self):
        original = build_font()
        patched = ml.patch_font(original, glyph=NEW_GLYPH)
        self.assertNotEqual(patched, original)
        tables = ml._read_tables(patched)
        src = ml._read_tables(original)
        self.assertEqual(tables['cmap'], src['cmap'])
        self.assertEqual(tables['hmtx'][10:12], struct.pack('>h', 30))
        self.assertEqual(tables['hmtx'][:10], src['hmtx'][:10])
        self.assertEqual(struct.unpack_from('>h', tables['head'], 50)[0], 1)
        self.assertEqual(struct.unpack_from('>Q', tables['head'], 28)[0], ml.MODIFIED)
        offsets = ml._loca_offsets(tables['loca'], 4, True)
        src_offsets = ml._loca_offsets(src['loca'], 4, True)
        self.assertEqual(tables['glyf'][offsets[0]:offsets[1]], src['glyf'][src_offsets[0]:src_offsets[1]])
        self.assertEqual(tables['glyf'][offsets[1]:offsets[2]], OTHER_GLYPH)
        self.assertEqual(tables['glyf'][offsets[2]:offsets[3]], NEW_GLYPH)
        self.assertEqual(tables['glyf'][offsets[3]:offsets[4]], src['glyf'][src_offsets[3]:src_offsets[4]])
        self.assertEqual(offsets[-1], len(tables['glyf']))

    def test_repacked_font_checksums_and_sorted_directory(self):
        out = ml.patch_font(build_font(), glyph=NEW_GLYPH)
        n = struct.unpack_from('>H', out, 4)[0]
        directory = [struct.unpack_from('>4sIII', out, 12 + 16 * i) for i in range(n)]
        self.assertEqual([r[0] for r in directory], sorted(r[0] for r in directory))
        for tag, cs, off, length in directory:
            table = out[off:off + length]
            if tag == b'head':
                table = table[:8] + b'\0\0\0\0' + table[12:]
            self.assertEqual(checksum(table), cs, tag)
        self.assertEqual(checksum(out), 0xB1B0AFBA)

    def test_short_loca_input_becomes_long(self):
        out = ml.patch_font(build_font(short_loca=True), glyph=NEW_GLYPH)
        tables = ml._read_tables(out)
        self.assertEqual(struct.unpack_from('>h', tables['head'], 50)[0], 1)
        self.assertEqual(len(tables['loca']), 4 * 5)
        self.assertEqual(ml._cmap_glyph(tables['cmap'], 0xF8FF), 2)

    def test_rejects_bad_inputs(self):
        with self.assertRaisesRegex(ValueError, 'TrueType SFNT'):
            ml.patch_font(b'not a font')
        font = build_font()
        tables = ml._read_tables(font)
        bad_cmap = struct.pack('>HHHHI', 0, 1, 3, 10, 12) + struct.pack('>HHIII', 12, 0, 28, 0, 1) + struct.pack('>III', 0x41, 0x41, 2)
        tables['cmap'] = bad_cmap
        with self.assertRaisesRegex(ValueError, 'format 12 Unicode'):
            ml.patch_font(pack_independent(tables))
        with self.assertRaisesRegex(ValueError, 'non-empty simple'):
            ml.patch_font(font, glyph=b'\0\0\0\0')

    def test_prepare_stages_only_under_output(self):
        original = build_font()
        patched = ml.patch_font(original, glyph=ml.GLYPH)
        orig_sha = hashlib.sha256(original).hexdigest()
        patched_sha = hashlib.sha256(patched).hexdigest()
        with tempfile.TemporaryDirectory() as tmp, \
                patch.object(ml, 'ORIGINAL_SHA256', orig_sha), \
                patch.object(ml, 'PATCHED_SHA256', patched_sha):
            root = Path(tmp).resolve()
            (root / ml.FONT).parent.mkdir(parents=True)
            (root / ml.FONT).write_bytes(original)
            output = root / 'build/menubar-logo'
            ml.prepare(root, True, output)
            self.assertFalse(output.exists())
            ml.prepare(root, False, output)
            self.assertEqual((root / ml.FONT).read_bytes(), original)
            self.assertEqual(sorted(p.name for p in output.iterdir()), ['SFNS.ttf', 'SHA256SUMS'])
            self.assertEqual((output / 'SFNS.ttf').read_bytes(), patched)
            sums = (output / 'SHA256SUMS').read_text()
            self.assertIn(f'{orig_sha}  original/SFNS.ttf\n', sums)
            self.assertIn(f'{patched_sha}  SFNS.ttf\n', sums)
            with self.assertRaisesRegex(ValueError, 'move the previous output'):
                ml.prepare(root, False, output)
            (root / ml.FONT).write_bytes(patched)
            with self.assertRaisesRegex(ValueError, 'already patched'):
                ml.prepare(root, True, output)

    def test_prepare_rejects_unpinned_font(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(ml, 'ORIGINAL_SHA256', '0' * 64):
            root = Path(tmp).resolve()
            (root / ml.FONT).parent.mkdir(parents=True)
            (root / ml.FONT).write_bytes(build_font())
            with self.assertRaisesRegex(ValueError, 'unsupported SFNS.ttf'):
                ml.prepare(root, True, root / 'out')


if __name__ == '__main__':
    unittest.main()
