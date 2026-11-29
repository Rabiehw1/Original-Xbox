#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Convert a 32 bpp (X8R8G8B8) frame dump to PNG: fb2png.py in.raw out.png [w h pitch]"""
import struct, sys, zlib
src, dst = sys.argv[1], sys.argv[2]
w = int(sys.argv[3]) if len(sys.argv) > 3 else 640
h = int(sys.argv[4]) if len(sys.argv) > 4 else 480
pitch = int(sys.argv[5]) if len(sys.argv) > 5 else w * 4
d = open(src, "rb").read()
rows = bytearray()
for y in range(h):
    rows.append(0)
    line = d[y * pitch: y * pitch + w * 4]
    for i in range(0, len(line), 4):
        rows += bytes((line[i + 2], line[i + 1], line[i]))
def chunk(t, b):
    return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xffffffff)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
png += chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b"")
open(dst, "wb").write(png)
