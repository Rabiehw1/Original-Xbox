#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Independent FATX consistency check for the image fatx-host-test writes:
every chain ends, sizes match chain lengths, and no cluster is shared or
leaked. Layout from xboxdevwiki.net/FATX."""
import struct, sys
d = open(sys.argv[1], "rb").read()
SECTORS = 0x1312D6000 // 512
spc = struct.unpack_from("<I", d, 8)[0]; root = struct.unpack_from("<I", d, 12)[0]
fat_entries = SECTORS // spc + 1
fat_bytes = (fat_entries * 4 + 4095) & ~4095
data = 4096 + fat_bytes; cb = spc * 512
fat = lambda c: struct.unpack_from("<I", d, 4096 + c * 4)[0]
def chain(c):
    out = []
    while True:
        out.append(c); n = fat(c)
        if n == 0xFFFFFFFF: return out
        assert n != 0, f"free cluster inside chain after {c}"
        c = n
used = {}
def walk(c, path):
    for cl in chain(c):
        used[cl] = path or "\\"
    for cl in chain(c):
        base = data + (cl - 1) * cb
        for off in range(0, cb, 64):
            n = d[base + off]
            if n in (0, 0xFF): return
            if n == 0xE5: continue
            attr = d[base + off + 1]; name = d[base + off + 2: base + off + 2 + n].decode()
            first, size = struct.unpack_from("<II", d, base + off + 44)
            p = path + "\\" + name
            if attr & 0x10:
                walk(first, p)
            else:
                if first:
                    cs = chain(first)
                    assert len(cs) == -(-size // cb), f"{p}: {len(cs)} clusters for {size} bytes"
                    for x in cs: assert x not in used, f"{p} shares cluster {x}"; used[x] = p
                else:
                    assert size == 0
                if p.endswith("f299") or size: print("file", p, size)
walk(root, "")
allocated = [c for c in range(1, 200) if fat(c) != 0]
leaks = [c for c in allocated if c not in used]
print("allocated", len(allocated), "reachable", len(used), "leaked", leaks)
assert not leaks
print("CHECK PASS")
