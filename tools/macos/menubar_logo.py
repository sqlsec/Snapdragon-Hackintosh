#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Replace the menu bar Apple glyph with the Arch logo in SFNS.ttf (26C62).

On macOS 27.3 the menu bar Apple menu is not an image from SystemAppearance Assets.car:
AppKit's +[NSMenuBarImpl appleMenuItem] is an NSMenuItem whose title is U+F8FF (Apple logo),
rendered as a glyph of the system font /System/Library/Fonts/SFNS.ttf. Replacing the glyph
uniF8FF (glyph id 2601 on 26C62) changes the top-left menu bar logo.

Reads the user's own SFNS.ttf, verifies the pinned original SHA-256, and writes only under
build/. The repository contains no Apple font file. The Arch mark comes from Simple Icons
(CC0-1.0), converted once with fontTools (cu2qu) into one TrueType simple glyph contour; the
resulting 171-byte glyph is embedded below. Advance width (1426) is unchanged; the bbox is
(30, 82)-(1396, 1448) at 2048 upem. Tested on macOS 27.3 (26C62), 20 pt .SFNS-Regular.
"""
import argparse
import hashlib
import struct
import tempfile
from pathlib import Path

OUTPUT = Path(__file__).resolve().parents[2] / 'build/menubar-logo'
FONT = Path('System/Library/Fonts/SFNS.ttf')
TARGET = 0xF8FF
ORIGINAL_SHA256 = '44890958f3e0b997028121ed7c7a789f3f5cce227c7a93ce8f86ec0db26da571'
PATCHED_SHA256 = '9ea2f02bf60bab99e8275d7bd3c3b5f99a64468aa7cd59022c87cc177f235f77'
# head.modified in the tested 26C62 output, pinned so rebuilding is deterministic.
MODIFIED = 0xE7524B4E
# Simple TrueType glyph: one contour, bbox (30, 82)-(1396, 1448), advance 1426 (lsb 30).
GLYPH = bytes.fromhex(
    '0001001e0052057405a800360000010e03071616172626270e0202073624372635373e02171e0307'
    '06071604172626272e02271616172e062702c917272529191f523e435e222156769e67a20105760b01'
    '012d482b20372915010108740103a020391b1c3f543d3e5c224e765942342c2d1b05a838605b5f3621'
    '4c2c1c371d44aadefee0b95d74162e2f07456f3d03032c485e34252517735c3a6a3215343a1f1025'
    '1592e0ae8771666b3f')
# Recommended SFNT table order used when writing; the directory itself stays sorted by tag.
TABLE_ORDER = ('head', 'hhea', 'maxp', 'OS/2', 'hmtx', 'LTSH', 'VDMX', 'hdmx', 'cmap', 'fpgm', 'prep',
               'cvt ', 'loca', 'glyf', 'kern', 'name', 'post', 'gasp', 'PCLT')


def _checksum(data):
    padded = data + b'\0' * ((-len(data)) % 4)
    return sum(struct.unpack(f'>{len(padded) // 4}I', padded)) & 0xffffffff


def _read_tables(data):
    if len(data) < 12 or data[:4] != b'\x00\x01\x00\x00':
        raise ValueError('not a TrueType SFNT font')
    num_tables = struct.unpack_from('>H', data, 4)[0]
    if len(data) < 12 + 16 * num_tables:
        raise ValueError('truncated SFNT table directory')
    tables = {}
    for i in range(num_tables):
        tag, _, offset, length = struct.unpack_from('>4sIII', data, 12 + 16 * i)
        if offset < 12 + 16 * num_tables or offset + length > len(data):
            raise ValueError(f'table {tag!r} outside the font')
        name = tag.decode('latin1')
        if name in tables:
            raise ValueError(f'duplicate SFNT table {name!r}')
        tables[name] = data[offset:offset + length]
    return tables


def _pack_tables(tables):
    tags = list(tables)
    ordered = [t for t in TABLE_ORDER if t in tables] + sorted(t for t in tags if t not in TABLE_ORDER)
    n = len(ordered)
    entry_selector = n.bit_length() - 1
    search_range = 16 << entry_selector
    header = struct.pack('>IHHHH', 0x00010000, n, search_range, entry_selector, n * 16 - search_range)
    zeros = {t: (tables[t][:8] + b'\0\0\0\0' + tables[t][12:]) if t == 'head' else tables[t] for t in tables}
    data = bytearray()
    offsets = {}
    position = 12 + 16 * n
    for tag in ordered:
        blob = zeros[tag]
        offsets[tag] = position
        data += blob
        data += b'\0' * ((-len(blob)) % 4)
        position += len(blob) + (-len(blob)) % 4
    directory = bytearray()
    for tag in sorted(tables):
        blob = zeros[tag]
        directory += struct.pack('>4sIII', tag.encode('latin1'), _checksum(blob), offsets[tag], len(tables[tag]))
    font = bytearray(header + directory + data)
    adjustment = (0xB1B0AFBA - _checksum(bytes(font))) & 0xffffffff
    struct.pack_into('>I', font, offsets['head'] + 8, adjustment)
    return bytes(font)


def _cmap_glyph(cmap, codepoint):
    if len(cmap) < 4:
        raise ValueError('truncated cmap table')
    count = struct.unpack_from('>H', cmap, 2)[0]
    for i in range(count):
        platform, encoding, offset = struct.unpack_from('>HHI', cmap, 4 + 8 * i)
        if (platform, encoding) not in ((0, 4), (3, 10)) or offset + 16 > len(cmap):
            continue
        fmt, _, length, _, groups = struct.unpack_from('>HHIII', cmap, offset)
        if fmt != 12 or length < 16 + 12 * groups or offset + length > len(cmap):
            continue
        for j in range(groups):
            start, end, glyph = struct.unpack_from('>III', cmap, offset + 16 + 12 * j)
            if start <= codepoint <= end:
                return glyph + codepoint - start
    raise ValueError('cmap has no format 12 Unicode mapping')


def _loca_offsets(loca, num_glyphs, long_format):
    size = 4 if long_format else 2
    if len(loca) < size * (num_glyphs + 1):
        raise ValueError('loca table is too short')
    if long_format:
        return [struct.unpack_from('>I', loca, i * 4)[0] for i in range(num_glyphs + 1)]
    return [struct.unpack_from('>H', loca, i * 2)[0] * 2 for i in range(num_glyphs + 1)]


def patch_font(data, glyph=GLYPH):
    """Return a copy of SFNS.ttf with the U+F8FF glyph replaced by *glyph*."""
    tables = _read_tables(data)
    for tag in ('head', 'hhea', 'maxp', 'hmtx', 'cmap', 'glyf', 'loca'):
        if tag not in tables:
            raise ValueError(f'font has no {tag!r} table')
    if len(glyph) < 10 or struct.unpack_from('>h', glyph, 0)[0] <= 0:
        raise ValueError('replacement glyph must be a non-empty simple TrueType glyph')
    head = tables['head']
    if len(head) < 54 or struct.unpack_from('>H', head, 18)[0] != 2048:
        raise ValueError('expected a 2048 upem font')
    index_to_loc = struct.unpack_from('>h', head, 50)[0]
    if index_to_loc not in (0, 1):
        raise ValueError(f'unsupported loca format {index_to_loc}')
    num_glyphs = struct.unpack_from('>H', tables['maxp'], 4)[0]
    num_hmetrics = struct.unpack_from('>H', tables['hhea'], 34)[0]
    if not 0 < num_hmetrics <= num_glyphs:
        raise ValueError('invalid hhea numberOfHMetrics')
    offsets = _loca_offsets(tables['loca'], num_glyphs, bool(index_to_loc))
    glyph_id = _cmap_glyph(tables['cmap'], TARGET)
    if not 0 < glyph_id < num_glyphs:
        raise ValueError(f'U+F8FF maps to invalid glyph id {glyph_id}')
    if any(a > b for a, b in zip(offsets, offsets[1:])) or offsets[-1] > len(tables['glyf']):
        raise ValueError('loca offsets are not monotonic or exceed glyf')
    old_glyph = tables['glyf'][offsets[glyph_id]:offsets[glyph_id + 1]]
    if not old_glyph:
        raise ValueError(f'glyph {glyph_id} is empty')
    new_offsets = [o if i <= glyph_id else o - (len(old_glyph) - len(glyph)) for i, o in enumerate(offsets)]
    new_glyf = tables['glyf'][:offsets[glyph_id]] + glyph + tables['glyf'][offsets[glyph_id + 1]:]

    hmtx = bytearray(tables['hmtx'])
    xmin = struct.unpack_from('>h', glyph, 2)[0]
    if glyph_id < num_hmetrics:
        pos = glyph_id * 4
        if pos + 4 > len(hmtx):
            raise ValueError('hmtx table is too short')
        struct.pack_into('>h', hmtx, pos + 2, xmin)
    else:
        pos = 4 * num_hmetrics + 2 * (glyph_id - num_hmetrics)
        if pos + 2 > len(hmtx):
            raise ValueError('hmtx table is too short')
        struct.pack_into('>h', hmtx, pos, xmin)

    new_head = bytearray(head)
    struct.pack_into('>h', new_head, 50, 1)
    struct.pack_into('>Q', new_head, 28, MODIFIED)
    new_tables = dict(tables)
    new_tables.update({
        'glyf': new_glyf,
        'loca': b''.join(struct.pack('>I', o) for o in new_offsets),
        'hmtx': bytes(hmtx),
        'head': bytes(new_head),
    })
    return _pack_tables(new_tables)


def prepare(system, check_only, output=OUTPUT):
    src = system / FONT
    if src.resolve() != src.absolute():
        raise ValueError(f'{FONT} path must not contain symlinks')
    data = src.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest == PATCHED_SHA256:
        raise ValueError('SFNS.ttf is already patched')
    if digest != ORIGINAL_SHA256:
        raise ValueError(f'unsupported SFNS.ttf (SHA-256 {digest})')
    patched = patch_font(data)
    patched_digest = hashlib.sha256(patched).hexdigest()
    if patched_digest != PATCHED_SHA256:
        raise ValueError(f'patched SFNS.ttf hash mismatch: {patched_digest}')
    print(f'SFNS.ttf U+F8FF (glyph 2601) -> Arch glyph; {len(data)} -> {len(patched)} B ({patched_digest[:12]}...)')
    if check_only:
        return
    if output.exists() or output.is_symlink():
        raise ValueError(f'move the previous output aside first: {output}')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        staged = Path(tmp) / 'staged'
        staged.mkdir()
        (staged / 'SFNS.ttf').write_bytes(patched)
        (staged / 'SHA256SUMS').write_text(
            f'{digest}  original/SFNS.ttf\n'
            f'{patched_digest}  SFNS.ttf\n')
        staged.rename(output)
    print(f'Staged SFNS.ttf in {output} (file size {len(patched)})')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--system', required=True, type=Path, help='mounted 26C62 System volume root (or /)')
    parser.add_argument('--check', action='store_true', help='only check the SFNS.ttf and glyph mapping')
    args = parser.parse_args()
    try:
        prepare(args.system.resolve(), args.check)
    except (OSError, ValueError, KeyError, struct.error) as error:
        parser.error(str(error))


if __name__ == '__main__':
    main()
