"""Check fresh firmware logs from a repeated-read dashboard return and a restart.

Run with python check_restart.py firmware.log [other-logs ...]. Capture from
boot until the second dashboard prompt. This checks recovery, not gameplay.
"""
import re
import sys
from pathlib import Path


def check(log):
    if "disc security check failed" in log or "[fw-status] crashed" in log:
        raise ValueError("unsupported diagnosis or crash")
    # Outside Coppermine: A restarts the game in the firmware. In Coppermine
    # the console pauses and "Restart game" cold-boots it, so the second
    # run starts with a fresh boot of the same disc.
    first, pressed, rest = log.partition("Disc: A pressed, restarting the game")
    if pressed and "Disc: restarting /default.xbe" in rest:
        second = rest.split("Disc: restarting /default.xbe", 1)[1]
    else:
        first, paused, rest = log.partition("Coppermine paused the console")
        if not paused or "XDVDFS PASS: opened /default.xbe" not in rest:
            raise ValueError("missing restart (A, or Restart game in Coppermine)")
        second = rest.split("XDVDFS PASS: opened /default.xbe", 1)[1]
    for run in (first, second):
        calls = re.findall(r"#49 from ([0-9a-fA-F]+) task \d+ -> \(no return yet\)", run)
        if not calls or f"quick reboot caller={calls[-1]} in-title=yes" not in run:
            raise ValueError("reboot caller differs from guest call trace")
        for marker in ("authentication outcome unknown", "main menu, reason 0",
                       "press A to restart it"):
            if marker not in run:
                raise ValueError(f"missing {marker!r}")


if __name__ == "__main__":
    if len(sys.argv) == 1:
        sys.exit(__doc__)
    for arg in sys.argv[1:]:
        try:
            check(Path(arg).read_text(encoding="utf-8", errors="replace"))
        except ValueError as error:
            sys.exit(f"{arg}: {error}")
        print(f"{arg}: passed")
