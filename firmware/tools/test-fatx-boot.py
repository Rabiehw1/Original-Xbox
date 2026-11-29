#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot the FATX homebrew probe twice using the same disposable disk."""
import argparse
import json
import os
import shutil
from pathlib import Path
import struct
import subprocess
import tempfile
import time


# Stock E: boundaries, matching the firmware's partition table.
START = 0xABE80000
SIZE = 0x1312D6000
CLUSTER = 32 * 512


def make_disk(path):
    fat_bytes = ((SIZE // CLUSTER + 1) * 4 + 4095) & ~4095
    with path.open("wb") as disk:
        disk.truncate(START + SIZE)
        disk.seek(START)
        disk.write(struct.pack("<4sIII", b"FATX", 1, 32, 1))
        disk.seek(START + 4096)
        disk.write(b"\xff" * 8)
        disk.seek(START + 4096 + fat_bytes)
        disk.write(b"\xff" * CLUSTER)


def boot(args, directory, disk, phase):
    log = directory / f"{phase.lower()}.log"
    settings = directory / "coppermine.toml"
    settings.write_text(
        "[general]\nshow_welcome = false\n"
        "[general.updates]\ncheck = false\n"
        "[sys.files]\nbootrom_path = ''\n"
        f"flashrom_path = {json.dumps(str(args.bios.resolve()), ensure_ascii=False)}\n"
        f"dvd_path = {json.dumps(str(args.iso.resolve()), ensure_ascii=False)}\n"
        f"eeprom_path = {json.dumps(str(directory / 'eeprom.bin'), ensure_ascii=False)}\n",
        encoding="utf-8",
    )
    logs = directory / phase.lower()
    firmware_log = logs / "firmware.log"
    env = {**os.environ, "COPPERMINE_LOGS": str(logs)}
    disk_format = "qcow2" if args.seed_disk else "raw"
    disk_option = str(disk).replace(",", ",,")
    command = [
        args.emulator, "-config_path", str(settings),
        "-drive", f"if=ide,index=0,media=disk,format={disk_format},file={disk_option}",
        "-device", "lpc47m157", "-serial", "stdio",
    ]

    def read_output():
        contents = log.read_text(errors="replace")
        if firmware_log.exists():
            contents += "\n" + firmware_log.read_text(errors="replace")
        return contents

    with log.open("wb") as output, subprocess.Popen(
        command, cwd=directory, stdin=subprocess.DEVNULL,
        stdout=output, stderr=subprocess.STDOUT, env=env,
    ) as emulator:
        try:
            deadline = time.monotonic() + (60 if args.retail_logs else 30)
            while time.monotonic() < deadline:
                contents = read_output()
                if args.retail_logs:
                    if "Disc FAIL:" in contents or "[fw-status] crashed:" in contents:
                        break
                elif f"FATX BOOT {phase} PASS" in contents:
                    print(f"FATX BOOT {phase} PASS")
                    return
                if "FATX BOOT FAIL" in contents or emulator.poll() is not None:
                    break
                time.sleep(0.1)
            if args.retail_logs:
                print("\n".join(read_output().splitlines()[-45:]))
                print(f"Logs saved in {directory}")
                return
            raise RuntimeError(f"{phase} did not pass:\n{read_output()}")
        finally:
            if emulator.poll() is None:
                emulator.terminate()
                try:
                    emulator.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    emulator.kill()
                    emulator.wait()


def installed_preview():
    local_app_data = os.environ.get("LOCALAPPDATA")
    if not local_app_data:
        raise ValueError("The Windows launcher install directory is unavailable.")
    root = Path(local_app_data) / "CopperMineLauncher"
    try:
        state = json.loads((root / "state.json").read_text(encoding="utf-8-sig"))
        preview = state["Preview"]["current"]
        install_id, tag = preview["id"], preview["tag"]
    except (OSError, ValueError, KeyError, TypeError) as exc:
        raise ValueError("No installed CopperMine Preview build was found.") from exc
    if not isinstance(install_id, str) or len(install_id) != 32 or any(
        ch not in "0123456789abcdef" for ch in install_id
    ):
        raise ValueError("The installed Preview entry has an invalid install ID.")
    emulator = root / f"install-{install_id}" / "coppermine.exe"
    if not emulator.is_file():
        raise ValueError(f"Preview {tag} is missing its emulator: {emulator}")
    print(f"Using installed CopperMine {tag}", flush=True)
    return str(emulator.resolve())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emulator", help="CopperMine executable, command on PATH, or auto for installed Preview")
    parser.add_argument("bios", type=Path)
    parser.add_argument("iso", type=Path, help="FATX probe XDVDFS image")
    parser.add_argument("--seed-disk", type=Path, help="blank FATX QCOW2 image to copy")
    parser.add_argument("--retail-logs", type=Path,
                        help="run one retail boot and keep logs under this directory")
    args = parser.parse_args()
    if args.emulator == "auto":
        try:
            args.emulator = installed_preview()
        except ValueError as exc:
            parser.exit(2, f"{exc}\n")
    if Path(args.emulator).is_file():
        args.emulator = str(Path(args.emulator).resolve())
    if args.retail_logs:
        if not args.seed_disk:
            parser.error("--retail-logs requires a blank --seed-disk")
        args.retail_logs.mkdir(parents=True, exist_ok=True)
        directory = Path(tempfile.mkdtemp(prefix="zapper-", dir=args.retail_logs.resolve()))
        disk = directory / "fatx.qcow2"
        shutil.copyfile(args.seed_disk, disk)
        boot(args, directory, disk, "Retail")
        return
    with tempfile.TemporaryDirectory(prefix="coppermine-fatx-") as temp:
        directory = Path(temp)
        if args.seed_disk:
            disk = directory / "fatx.qcow2"
            shutil.copyfile(args.seed_disk, disk)
        else:
            disk = directory / "fatx.raw"
            make_disk(disk)
        for phase in ("CREATE", "PERSIST"):
            boot(args, directory, disk, phase)


if __name__ == "__main__":
    main()
