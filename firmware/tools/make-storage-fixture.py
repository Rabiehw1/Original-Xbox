#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate a sparse raw IDE disk with an original homebrew XBE.

Formats: https://xboxdevwiki.net/Hard_Drive, https://xboxdevwiki.net/FATX,
https://xboxdevwiki.net/XBE, and the FATX directory/chain layout at
https://aerosoul94.github.io/blog/2020/02/25/fatx-reading-and-recovery.html.
"""

import argparse
import hashlib
import os
from pathlib import Path
import struct

SECTOR_SIZE = 512
CLUSTER_SECTORS = 32
CLUSTER_BYTES = CLUSTER_SECTORS * SECTOR_SIZE
PARTITION_START = 0x8CA80000
PARTITION_BYTES = 0x1F400000
FAT_OFFSET = 0x1000
FAT_BYTES = ((PARTITION_BYTES // CLUSTER_BYTES + 1) * 2 + 4095) & ~4095
DATA_OFFSET = PARTITION_START + FAT_OFFSET + FAT_BYTES

ROOT_CLUSTER = 1
HOMEBREW_CLUSTER = 2
PROOF_CLUSTER = 4
PROOF = b"Coppermine FATX fixture v1\n"
MAX_XBE_BYTES = 4 * 1024 * 1024

IMAGE_BASE = 0x01000000
PAGE_SIZE = 0x1000
TEXT_VA = IMAGE_BASE + PAGE_SIZE
DATA_VA = IMAGE_BASE + 2 * PAGE_SIZE
RETAIL_ENTRY_KEY = 0xA8FC57AB
RETAIL_THUNK_KEY = 0x5B6D40B6
DBG_PRINT_ORDINAL = 8


def make_xbe():
    # The zero-terminated kernel import table precedes the format string.
    data = struct.pack("<II", 0x80000000 | DBG_PRINT_ORDINAL, 0)
    greeting_va = DATA_VA + len(data)
    data += b"Homebrew XBE PASS\n\0"

    # Original i386 entry. Keep the stack 16-byte aligned at the call into
    # firmware, clean up the cdecl argument and return zero in EAX.
    text = (
        b"\x83\xec\x08"                              # sub esp, 8
        + b"\x68" + struct.pack("<I", greeting_va)      # push greeting_va
        + b"\xff\x15" + struct.pack("<I", DATA_VA)     # call [DATA_VA]
        + b"\x83\xc4\x0c"                              # add esp, 12
        + b"\x31\xc0\xc3"                              # xor eax, eax; ret
    )

    # Put .data in the second file cluster so the loader must traverse
    # the fragmented FAT chain to find the import and format string.
    sections = (
        (b".text\0", 0x06, TEXT_VA, PAGE_SIZE, text),        # preload, executable
        (b".data\0", 0x03, DATA_VA, CLUSTER_BYTES, data),    # preload, writable
    )
    image = bytearray(CLUSTER_BYTES + len(data))
    image[:4] = b"XBEH"

    certificate_offset = 0x180
    certificate_size = 0x1D0
    section_table = certificate_offset + certificate_size
    section_header_size = 0x38
    name_offset = section_table + len(sections) * section_header_size
    struct.pack_into(
        "<10I", image, 0x104,
        IMAGE_BASE, PAGE_SIZE, 3 * PAGE_SIZE, 0x178, 0,
        IMAGE_BASE + certificate_offset, len(sections), IMAGE_BASE + section_table,
        0, TEXT_VA ^ RETAIL_ENTRY_KEY,
    )
    struct.pack_into("<I", image, 0x130, PAGE_SIZE)  # stack reserve
    struct.pack_into("<I", image, 0x158, DATA_VA ^ RETAIL_THUNK_KEY)

    struct.pack_into("<I", image, certificate_offset, certificate_size)
    title = "Coppermine Homebrew".encode("utf-16le")
    image[certificate_offset + 12:certificate_offset + 12 + len(title)] = title
    struct.pack_into("<II", image, certificate_offset + 0x9C, 1, 7)

    for index, (name, flags, address, offset, payload) in enumerate(sections):
        section = section_table + index * section_header_size
        struct.pack_into(
            "<6I", image, section, flags, address, PAGE_SIZE,
            offset, len(payload), IMAGE_BASE + name_offset,
        )
        digest = hashlib.sha1(struct.pack("<I", len(payload)) + payload).digest()
        image[section + 0x24:section + section_header_size] = digest
        image[name_offset:name_offset + len(name)] = name
        image[offset:offset + len(payload)] = payload
        name_offset += len(name)
    return image


def directory_entry(name, attributes, cluster, size):
    return struct.pack("<BB42s5I", len(name), attributes, name, cluster, size, 0, 0, 0)


def write_at(image, offset, contents):
    image.seek(offset)
    image.write(contents)


def write_cluster(image, cluster, contents):
    write_at(image, DATA_OFFSET + (cluster - 1) * CLUSTER_BYTES, contents)


def mark_sparse(image):
    if os.name != "nt":
        return

    import ctypes
    import msvcrt
    from ctypes import wintypes

    # NTFS requires FSCTL_SET_SPARSE before setting the file's logical size.
    ioctl = ctypes.WinDLL("kernel32", use_last_error=True).DeviceIoControl
    ioctl.argtypes = (
        wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
        wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
        wintypes.LPVOID,
    )
    ioctl.restype = wintypes.BOOL
    returned = wintypes.DWORD()
    fsctl_set_sparse = 0x000900C4
    if not ioctl(msvcrt.get_osfhandle(image.fileno()), fsctl_set_sparse,
                 None, 0, None, 0, ctypes.byref(returned), None):
        raise ctypes.WinError(ctypes.get_last_error())


def write_fixture(image, xbe=None):
    if xbe is None:
        xbe = make_xbe()
    xbe_clusters = range(3, 3 + 4 * ((len(xbe) + CLUSTER_BYTES - 1) //
                                      CLUSTER_BYTES), 4)

    mark_sparse(image)
    image.truncate(PARTITION_START + PARTITION_BYTES)
    superblock = struct.pack("<4sIII", b"FATX", 1, CLUSTER_SECTORS, ROOT_CLUSTER)
    write_at(image, PARTITION_START, superblock + "System".encode("utf-16le"))

    fat = bytearray(FAT_BYTES)
    chain = {
        0: 0xFFF8,
        ROOT_CLUSTER: 0xFFFF,
        HOMEBREW_CLUSTER: 0xFFFF,
        PROOF_CLUSTER: 0xFFFF,
    }
    for cluster, following in zip(xbe_clusters, xbe_clusters[1:]):
        chain[cluster] = following
    chain[xbe_clusters[-1]] = 0xFFFF
    for cluster, next_cluster in chain.items():
        struct.pack_into("<H", fat, cluster * 2, next_cluster)
    write_at(image, PARTITION_START + FAT_OFFSET, fat)

    root = directory_entry(b"homebrew", 0x10, HOMEBREW_CLUSTER, 0)
    homebrew = (
        directory_entry(b"default.xbe", 0x20, xbe_clusters[0], len(xbe))
        + directory_entry(b"proof.txt", 0x20, PROOF_CLUSTER, len(PROOF))
    )
    write_cluster(image, ROOT_CLUSTER, root.ljust(CLUSTER_BYTES, b"\xff"))
    write_cluster(image, HOMEBREW_CLUSTER, homebrew.ljust(CLUSTER_BYTES, b"\xff"))
    write_cluster(image, PROOF_CLUSTER, PROOF)
    for index, cluster in enumerate(xbe_clusters):
        start = index * CLUSTER_BYTES
        write_cluster(image, cluster, xbe[start:start + CLUSTER_BYTES])


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("image", type=Path, help="new raw disk image path")
    parser.add_argument("--input-xbe", type=Path,
                        help="use a built XBE as /homebrew/default.xbe")
    args = parser.parse_args()
    try:
        xbe = None
        if args.input_xbe is not None:
            with args.input_xbe.open("rb") as source:
                xbe = source.read(MAX_XBE_BYTES + 1)
            if not xbe.startswith(b"XBEH") or len(xbe) > MAX_XBE_BYTES:
                parser.error("--input-xbe must be an XBE of at most 4 MiB")
        image = args.image.open("xb")
        try:
            with image:
                write_fixture(image, xbe)
        except BaseException:
            args.image.unlink(missing_ok=True)
            raise
    except OSError as exc:
        parser.exit(1, f"{parser.prog}: {exc}\n")


if __name__ == "__main__":
    main()
