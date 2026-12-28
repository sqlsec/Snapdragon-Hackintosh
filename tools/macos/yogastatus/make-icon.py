#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Draw the YogaStatus app icon and write AppIcon.icns beside this script.

The icon follows the macOS app icon grid (a 824-point rounded square on a 1024-point canvas, with its drop shadow): a
gauge on a dark slate ground. AppIcon.icns is committed; run this (it needs Pillow) only to change the icon.
"""
import io
import math
from pathlib import Path
import struct

from PIL import Image, ImageDraw, ImageFilter

SCALE = 4          # drawn at 4x and reduced, for smooth edges
CANVAS = 1024
BODY, RADIUS = 824, 185
TOP, BOTTOM = (0x3a, 0x45, 0x60), (0x1b, 0x21, 0x33)
TRACK, VALUE, NEEDLE = (255, 255, 255, 46), (0x5e, 0xe0, 0xc8, 255), (255, 255, 255, 255)
START, END, READING = 150, 390, 300  # degrees, clockwise from three o'clock
# icns element types holding PNG data, by pixel size (both 1x and 2x slots)
TYPES = (('icp4', 16), ('icp5', 32), ('icp6', 64), ('ic07', 128), ('ic08', 256), ('ic09', 512), ('ic10', 1024),
         ('ic11', 32), ('ic12', 64), ('ic13', 256), ('ic14', 512))


def s(v):
    return round(v * SCALE)


def draw():
    size = s(CANVAS)
    margin = s((CANVAS - BODY) / 2)
    box = (margin, margin, size - margin, size - margin)

    mask = Image.new('L', (size, size), 0)
    ImageDraw.Draw(mask).rounded_rectangle(box, radius=s(RADIUS), fill=255)

    shadow = Image.new('RGBA', (size, size), (0, 0, 0, 0))
    offset = Image.new('L', (size, size), 0)
    offset.paste(mask, (0, s(10)))
    shadow.putalpha(offset.point(lambda a: a * 77 // 255).filter(ImageFilter.GaussianBlur(s(10))))

    ground = Image.new('RGBA', (size, size))
    for y in range(size):
        t = y / (size - 1)
        ImageDraw.Draw(ground).line([(0, y), (size, y)], fill=tuple(round(a + (b - a) * t) for a, b in zip(TOP, BOTTOM)))
    body = Image.new('RGBA', (size, size), (0, 0, 0, 0))
    body.paste(ground, (0, 0), mask)

    # A layer of its own, so the translucent track blends with the ground instead of replacing it.
    dial = Image.new('RGBA', (size, size), (0, 0, 0, 0))
    d = ImageDraw.Draw(dial)
    cx, cy, r, w = s(512), s(560), s(262), s(64)
    ring = (cx - r, cy - r, cx + r, cy + r)

    def cap(angle, fill):
        a = math.radians(angle)
        x, y = cx + (r - w / 2) * math.cos(a), cy + (r - w / 2) * math.sin(a)
        d.ellipse((x - w / 2, y - w / 2, x + w / 2, y + w / 2), fill=fill)

    d.arc(ring, START, END, fill=TRACK, width=w)
    cap(END, TRACK)
    d.arc(ring, START, READING, fill=VALUE, width=w)
    cap(START, VALUE)
    cap(READING, VALUE)

    a = math.radians(READING)
    tip = (cx + s(180) * math.cos(a), cy + s(180) * math.sin(a))
    d.line([(cx, cy), tip], fill=NEEDLE, width=s(30))
    d.ellipse((tip[0] - s(15), tip[1] - s(15), tip[0] + s(15), tip[1] + s(15)), fill=NEEDLE)
    d.ellipse((cx - s(46), cy - s(46), cx + s(46), cy + s(46)), fill=NEEDLE)

    return Image.alpha_composite(shadow, Image.alpha_composite(body, dial)).resize((CANVAS, CANVAS), Image.LANCZOS)


def icns(image):
    chunks = b''
    for kind, px in TYPES:
        png = io.BytesIO()
        image.resize((px, px), Image.LANCZOS).save(png, 'PNG', optimize=True)
        data = png.getvalue()
        chunks += kind.encode() + struct.pack('>I', len(data) + 8) + data
    return b'icns' + struct.pack('>I', len(chunks) + 8) + chunks


if __name__ == '__main__':
    (Path(__file__).resolve().parent / 'AppIcon.icns').write_bytes(icns(draw()))
