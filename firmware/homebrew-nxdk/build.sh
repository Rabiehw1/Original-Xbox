#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu

if [ "$#" -gt 1 ]; then
    echo "Usage: NXDK_DIR=/path/to/nxdk sh $0 [output-directory]" >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
: "${NXDK_DIR:?Set NXDK_DIR to your XboxDev/nxdk checkout}"
nxdk_dir=$(CDPATH= cd -- "$NXDK_DIR" && pwd -P)
cxbe="$nxdk_dir/tools/cxbe/cxbe"
exports="$nxdk_dir/lib/xboxkrnl/xboxkrnl.exe.def"
if [ ! -x "$cxbe" ] && [ -x "$cxbe.exe" ]; then
    cxbe="$cxbe.exe"
fi
if [ ! -x "$cxbe" ] || [ ! -f "$exports" ]; then
    echo "Build cxbe with make -C \"$nxdk_dir/tools/cxbe\" first." >&2
    exit 1
fi

mode=${XBE_MODE:-retail}
case "$mode" in
    retail|debug) ;;
    *)
        echo "XBE_MODE must be retail or debug." >&2
        exit 2
        ;;
esac

title=${NXDK_TITLE:-probe}
case "$title" in
    probe) name="NXDK Homebrew Probe" ;;
    playable) name="NXDK D-pad Demo" ;;
    kernel) name="NXDK Kernel Test" ;;
    fatx) name="NXDK FATX Boot Test" ;;
    *)
        echo "NXDK_TITLE must be probe, playable, kernel or fatx." >&2
        exit 2
        ;;
esac

output=${1:-"$source_dir/../build/nxdk-$title"}
mkdir -p -- "$output"
cd -- "$output"

"${LLVM_DLLTOOL:-llvm-dlltool}" -m i386 -k -d "$exports" -l xboxkrnl.lib
compile() {
    "${CLANG:-clang}" --target=i386-pc-win32 -march=pentium3 -ffreestanding \
        -fno-stack-protector -fno-builtin -mgeneral-regs-only -Os -Wall -Wextra -Werror \
        -I "$source_dir/../src" "$@"
}
compile -c "$source_dir/$title.c" -o "$title.obj"
set -- "$title.obj"
if [ "$title" = playable ]; then
    compile -DPAD_XBE -c "$source_dir/../src/pad.c" -o pad.obj
    set -- "$@" pad.obj
fi
"${LLD_LINK:-lld-link}" -nodefaultlib "-entry:nxdk_$title" -base:0x00010000 \
    -stack:4096,4096 -fixed -safeseh:no -subsystem:windows -timestamp:0 \
    "-out:$title.exe" "$@" xboxkrnl.lib

# An original blank logo. PGM dimensions are required by cxbe.
"${PYTHON:-python3}" -c 'from pathlib import Path; Path("blank.pgm").write_bytes(b"P5\n100 17\n255\n" + bytes(100 * 17))'
"$cxbe" "$title.exe" -OUT:default.xbe "-MODE:$mode" "-TITLE:$name" \
    -LOGO:blank.pgm -DUMPINFO:layout.txt
if [ "$title" = kernel ]; then
    # Start the .ondem section unloaded: clear its preload flag (0x02).
    "${PYTHON:-python3}" - default.xbe <<'PY'
import struct, sys
path = sys.argv[1]
data = bytearray(open(path, "rb").read())
base, = struct.unpack_from("<I", data, 0x104)
count, table = struct.unpack_from("<II", data, 0x11C)
for i in range(count):
    off = table - base + i * 0x38
    name_va, = struct.unpack_from("<I", data, off + 0x14)
    name = data[name_va - base:].split(b"\0", 1)[0]
    if name == b".ondem":
        flags, = struct.unpack_from("<I", data, off)
        struct.pack_into("<I", data, off, flags & ~0x02)
        open(path, "wb").write(data)
        break
else:
    sys.exit("no .ondem section")
PY
fi
printf 'Wrote %s/default.xbe\n' "$(pwd -P)"
