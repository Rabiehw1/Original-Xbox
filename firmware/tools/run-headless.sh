#!/bin/bash
# Run Coppermine headless (SDL offscreen display, so vertical blanks still
# happen) and keep the logs.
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

cd "$out"
"$here/lib/ld-linux-x86-64.so.2" --library-path "$here/lib" \
    "$here/coppermine" -config_path "$out/coppermine.toml" \
    -logs_path "$out/logs" \
    -monitor "unix:$out/monitor.sock,server,nowait" \
    > "$out/stdout.log" 2>&1 < /dev/null &
pid=$!

# Screenshot: read the GPU's scan-out address (NV2A PCRTC_START at
# 0xFD600800) through the QEMU monitor, dump 640x480 32 bpp from there and
# convert it to screen-<label>.png.
shot() {
    ( cd "$out" && python3 - "$out/monitor.sock" "screen-$1" "$here/fb2png.py" <<'PY' ) 2>/dev/null
import re, socket, subprocess, sys, time
sock, name, convert = sys.argv[1:4]
s = socket.socket(socket.AF_UNIX)
s.settimeout(3)
s.connect(sock)
time.sleep(0.3)
def cmd(c):
    s.sendall((c + "\n").encode())
    time.sleep(1.0)
    out = b""
    try:
        while True:
            chunk = s.recv(65536)
            if not chunk:
                break
            out += chunk
    except Exception:
        pass
    return re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", out.decode(errors="replace"))
try:
    s.recv(65536)
except Exception:
    pass
m = re.search(r"fd600800: (0x[0-9a-f]+)", cmd("xp /1wx 0xfd600800"))
start = int(m.group(1), 16) & 0x0FFFFFFF if m else 0x03C00000
cmd("pmemsave 0x%x 0x12c000 %s.raw" % (start, name))
time.sleep(1)
subprocess.run([sys.executable, convert, name + ".raw", name + ".png"])
print("scan-out at 0x%x" % start)
PY
}

start=$SECONDS
end=$((SECONDS + seconds))
next_shot=30
while kill -0 $pid 2>/dev/null && [ $SECONDS -lt $end ]; do
    sleep 2
    if [ $((SECONDS - start)) -ge $next_shot ]; then
        shot $((SECONDS - start))
        next_shot=$((next_shot + 30))
    fi
    if grep -aqE "Disc (PASS|FAIL)|returned to firmware|\[fw-status\] (crashed|failed)" \
        "$out/logs/firmware.log" 2>/dev/null; then
        sleep 3      # let the last lines reach the log
        shot end
        break
    fi
done
shot final
kill -9 $pid 2>/dev/null
wait $pid 2>/dev/null
echo "$out"
