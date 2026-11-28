#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Write a standalone XDVDFS image containing one root default.xbe."""
import argparse
import struct
from pathlib import Path

BLOCK = 2048
VOLUME_LBA = 32
ROOT_LBA = 33
TITLE_LBA = 34
MAGIC = b"MICROSOFT*XBOX*MEDIA"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xbe", type=Path)
    parser.add_argument("iso", type=Path)
    args = parser.parse_args()

    title = args.xbe.read_bytes()
    if title[:4] != b"XBEH" or not 0x178 <= len(title) <= 0xFFFFFFFF:
        parser.error("input must be an XBE")
    if args.xbe.resolve() == args.iso.resolve():
        parser.error("input and output must be separate files")

    volume = bytearray(BLOCK)
    volume[:len(MAGIC)] = MAGIC
    volume[-len(MAGIC):] = MAGIC
    struct.pack_into("<II", volume, len(MAGIC), ROOT_LBA, BLOCK)
    name = b"default.xbe"
    root = bytearray(b"\xff" * BLOCK)
    struct.pack_into("<HHIIBB", root, 0, 0, 0, TITLE_LBA, len(title), 0x20, len(name))
    root[14:14 + len(name)] = name

    with args.iso.open("wb") as image:
        image.write(bytes(VOLUME_LBA * BLOCK))
        image.write(volume)
        image.write(root)
        image.write(title)
        image.write(bytes(-len(title) % BLOCK))


if __name__ == "__main__":
    main()
