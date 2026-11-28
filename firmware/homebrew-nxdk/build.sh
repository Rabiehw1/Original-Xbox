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

output=${1:-"$source_dir/../build/nxdk-probe"}
mkdir -p -- "$output"
cd -- "$output"

"${LLVM_DLLTOOL:-llvm-dlltool}" -m i386 -k -d "$exports" -l xboxkrnl.lib
"${CLANG:-clang}" --target=i386-pc-win32 -march=pentium3 -ffreestanding \
    -fno-stack-protector -fno-builtin -Os -Wall -Wextra -Werror \
    -c "$source_dir/probe.c" -o probe.obj
"${LLD_LINK:-lld-link}" -nodefaultlib -entry:nxdk_probe -base:0x00010000 \
    -stack:4096,4096 -fixed -safeseh:no -subsystem:windows -timestamp:0 \
    -out:probe.exe probe.obj xboxkrnl.lib

# An original blank logo. PGM dimensions are required by cxbe.
"${PYTHON:-python3}" -c 'from pathlib import Path; Path("blank.pgm").write_bytes(b"P5\n100 17\n255\n" + bytes(100 * 17))'
"$cxbe" probe.exe -OUT:default.xbe "-MODE:$mode" "-TITLE:NXDK Homebrew Probe" \
    -LOGO:blank.pgm -DUMPINFO:layout.txt
printf 'Wrote %s/default.xbe\n' "$(pwd -P)"
