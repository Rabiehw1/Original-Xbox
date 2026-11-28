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
FIRST_XBE_CLUSTER = 3
XBE_CLUSTER_STRIDE = 4
PROOF_CLUSTER = 4
PROOF = b"Coppermine FATX fixture v1\n"
MAX_XBE_BYTES = 4 * 1024 * 1024

IMAGE_BASE = 0x01000000
PAGE_SIZE = 0x1000
TEXT_VA = IMAGE_BASE + PAGE_SIZE
DATA_VA = IMAGE_BASE + 2 * PAGE_SIZE
GAME_IMPORT_VA = IMAGE_BASE + 0x10000
MAX_GAME_TEXT = GAME_IMPORT_VA - TEXT_VA
RETAIL_ENTRY_KEY = 0xA8FC57AB
RETAIL_THUNK_KEY = 0x5B6D40B6
DBG_PRINT_ORDINAL = 8
GAME_API_ORDINAL = 0x7F00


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
        (b".text\0", 0x06, TEXT_VA, PAGE_SIZE, PAGE_SIZE, text),
        (b".data\0", 0x03, DATA_VA, PAGE_SIZE, CLUSTER_BYTES, data),
    )
    return pack_xbe(sections, DATA_VA, "Coppermine Homebrew")


def make_game_xbe(path):
    with path.open("rb") as source:
        text = source.read(MAX_GAME_TEXT + 1)
    if not text or len(text) > MAX_GAME_TEXT:
        raise ValueError(f"game text must contain 1 to {MAX_GAME_TEXT} bytes")

    text_size = (len(text) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1)
    import_offset = max(CLUSTER_BYTES, PAGE_SIZE + text_size)
    imports = struct.pack("<II", 0x80000000 | GAME_API_ORDINAL, 0)
    sections = (
        (b".text\0", 0x06, TEXT_VA, text_size, PAGE_SIZE, text),
        (b".data\0", 0x03, GAME_IMPORT_VA, PAGE_SIZE, import_offset, imports),
    )
    return pack_xbe(sections, GAME_IMPORT_VA, "Flux Rail")


def pack_xbe(sections, thunk_va, title):
    image_end = max(address + size for _, _, address, size, _, _ in sections)
    file_size = max(offset + len(payload) for _, _, _, _, offset, payload in sections)
    image = bytearray(file_size)
    image[:4] = b"XBEH"

    certificate_offset = 0x180
    certificate_size = 0x1D0
    section_table = certificate_offset + certificate_size
    section_header_size = 0x38
    name_offset = section_table + len(sections) * section_header_size
    struct.pack_into(
        "<10I", image, 0x104,
        IMAGE_BASE, PAGE_SIZE, image_end - IMAGE_BASE, 0x178, 0,
        IMAGE_BASE + certificate_offset, len(sections), IMAGE_BASE + section_table,
        0, TEXT_VA ^ RETAIL_ENTRY_KEY,
    )
    struct.pack_into("<I", image, 0x130, PAGE_SIZE)  # stack reserve
    struct.pack_into("<I", image, 0x158, thunk_va ^ RETAIL_THUNK_KEY)

    struct.pack_into("<I", image, certificate_offset, certificate_size)
    title_bytes = title.encode("utf-16le")
    title_start = certificate_offset + 12
    image[title_start:title_start + len(title_bytes)] = title_bytes
    struct.pack_into("<II", image, certificate_offset + 0x9C, 1, 7)

    for index, (name, flags, address, size, offset, payload) in enumerate(sections):
        section = section_table + index * section_header_size
        struct.pack_into(
            "<6I", image, section, flags, address, size,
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


def write_fixture(image, xbe):
    mark_sparse(image)
    image.truncate(PARTITION_START + PARTITION_BYTES)
    superblock = struct.pack("<4sIII", b"FATX", 1, CLUSTER_SECTORS, ROOT_CLUSTER)
    write_at(image, PARTITION_START, superblock + "System".encode("utf-16le"))

    fat = bytearray(FAT_BYTES)
    cluster_count = (len(xbe) + CLUSTER_BYTES - 1) // CLUSTER_BYTES
    xbe_clusters = tuple(FIRST_XBE_CLUSTER + i * XBE_CLUSTER_STRIDE
                         for i in range(cluster_count))
    chain = {
        0: 0xFFF8,
        ROOT_CLUSTER: 0xFFFF,
        HOMEBREW_CLUSTER: 0xFFFF,
        PROOF_CLUSTER: 0xFFFF,
    }
    chain.update(zip(xbe_clusters, xbe_clusters[1:] + (0xFFFF,)))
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
    input_source = parser.add_mutually_exclusive_group()
    input_source.add_argument("--input-xbe", type=Path,
                              help="use a built XBE as /homebrew/default.xbe")
    input_source.add_argument("--game-text", type=Path,
                              help="flat executable bytes linked at 0x01001000")
    parser.add_argument("--xbe", type=Path, help="also write the XBE to a new file")
    args = parser.parse_args()
    try:
        if args.input_xbe is not None:
            with args.input_xbe.open("rb") as source:
                xbe = source.read(MAX_XBE_BYTES + 1)
            if not xbe.startswith(b"XBEH") or len(xbe) > MAX_XBE_BYTES:
                parser.error("--input-xbe must be an XBE of at most 4 MiB")
        else:
            xbe = make_game_xbe(args.game_text) if args.game_text else make_xbe()
        created = []
        try:
            with args.image.open("xb") as image:
                created.append(args.image)
                write_fixture(image, xbe)
            if args.xbe:
                with args.xbe.open("xb") as output:
                    created.append(args.xbe)
                    output.write(xbe)
        except BaseException:
            for path in created:
                path.unlink(missing_ok=True)
            raise
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{parser.prog}: {exc}\n")


if __name__ == "__main__":
    main()
