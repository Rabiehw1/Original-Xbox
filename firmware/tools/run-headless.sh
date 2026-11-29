#!/bin/bash
# Run Coppermine headless and keep the logs. Expects a Linux Coppermine
# bundle in this script's folder: the binary, lib/ with its shared
# libraries and loader, and egl/50_mesa.json (software OpenGL).
#
#   run.sh FIRMWARE.bin GAME.iso [HDD.qcow2] [SECONDS] [OUT_DIR]
#
# Settings and the hard disk are copied into OUT_DIR first, so the
# originals are never changed. Coppermine ignores SIGTERM in offscreen
# mode, so it is stopped with SIGKILL at the time limit, or as soon as the
# firmware log shows the title has ended.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
firmware="$(realpath "$1")"
iso="$(realpath "$2")"
hdd="${3:-}"
seconds="${4:-90}"
out="${5:-$here/runs/$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$out/logs"

disk_line=""
if [ -n "$hdd" ]; then
    cp "$(realpath "$hdd")" "$out/hdd.qcow2"
    disk_line="hdd_path = '$out/hdd.qcow2'"
fi

cat > "$out/coppermine.toml" <<EOF
[general]
show_welcome = false

[general.updates]
check = false

[sys.files]
bootrom_path = ''
flashrom_path = '$firmware'
dvd_path = '$iso'
$disk_line
EOF

export SDL_VIDEODRIVER=offscreen
export SDL_AUDIODRIVER=dummy
export __EGL_VENDOR_LIBRARY_FILENAMES="$here/egl/50_mesa.json"
export LIBGL_ALWAYS_SOFTWARE=1
export GALLIUM_DRIVER=llvmpipe

"$here/lib/ld-linux-x86-64.so.2" --library-path "$here/lib" \
    "$here/coppermine" -config_path "$out/coppermine.toml" \
    -logs_path "$out/logs" -display none \
    > "$out/stdout.log" 2>&1 < /dev/null &
pid=$!

end=$((SECONDS + seconds))
while kill -0 $pid 2>/dev/null && [ $SECONDS -lt $end ]; do
    sleep 2
    if grep -aqE "Disc (PASS|FAIL)|returned to firmware|\[fw-status\] (crashed|failed)" \
        "$out/logs/firmware.log" 2>/dev/null; then
        sleep 3      # let the last lines reach the log
        break
    fi
done
kill -9 $pid 2>/dev/null
wait $pid 2>/dev/null
echo "$out"
