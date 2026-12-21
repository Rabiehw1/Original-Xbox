"""Check fresh firmware logs from a dashboard return and a restart.

Run with python check_restart.py [--repeated-read] firmware.log [other-logs ...]. Capture from
boot until the second dashboard prompt. This checks recovery, not gameplay.
"""
import re
import sys
from pathlib import Path


def check(log, repeated_read=False):
    if "disc security check failed" in log or "[fw-status] crashed" in log:
        raise ValueError("unsupported diagnosis or crash")
    # Outside Coppermine: A restarts the game in the firmware. In Coppermine
    # the console pauses and "Restart game" cold-boots it, so the second
    # run starts with a fresh boot of the same disc.
    prompt = "press A to restart it"
    first, pressed, rest = log.partition("Disc: A pressed, restarting the game")
    if pressed and "Disc: restarting /default.xbe" in rest:
        second = rest.split("Disc: restarting /default.xbe", 1)[1]
    else:
        prompt = "Coppermine paused the console"
        first, paused, rest = log.partition("Coppermine paused the console")
        if not paused or "XDVDFS PASS: opened /default.xbe" not in rest:
            raise ValueError("missing restart (A, or Restart game in Coppermine)")
        second = rest.split("XDVDFS PASS: opened /default.xbe", 1)[1]
        first += prompt
    for run in (first, second):
        before, found, _ = run.partition(prompt)
        if not found:
            raise ValueError(f"missing {prompt!r}")
        run = before
        calls = re.findall(r"#49 from ([0-9a-fA-F]+) task \d+ -> \(no return yet\)", run)
        if not calls or f"quick reboot caller={calls[-1]} in-title=yes" not in run:
            raise ValueError("reboot caller differs from guest call trace")
        if "title asked for the Xbox dashboard (" not in run:
            raise ValueError("missing dashboard request")
        if repeated_read and (
                "authentication outcome unknown" not in run or "main menu, reason 0" not in run):
            raise ValueError("missing repeated-read main menu diagnostics")


if __name__ == "__main__":
    paths = [arg for arg in sys.argv[1:] if arg != "--repeated-read"]
    if not paths:
        sys.exit(__doc__)
    for arg in paths:
        try:
            check(Path(arg).read_text(encoding="utf-8", errors="replace"), "--repeated-read" in sys.argv)
        except ValueError as error:
            sys.exit(f"{arg}: {error}")
        print(f"{arg}: passed")
