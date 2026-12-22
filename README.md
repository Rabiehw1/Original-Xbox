<!-- Modified for Coppermine on 2026-12-18. -->
# Coppermine

Coppermine is an original Xbox emulator for Windows, with its own clean-room boot firmware in progress.

- **The emulator** runs Xbox software the same way its upstream does: you supply the BIOS, MCPX boot ROM and hard-drive image dumped from your own console.
- **The firmware** (`firmware/`) is a from-scratch replacement for the console's flash BIOS, written from public hardware documentation. It boots in Coppermine without an MCPX boot ROM and brings up a small kernel. It loads retail game discs; that work is in progress. See [`firmware/README.md`](firmware/README.md).

## Building

GitHub Actions produces x86-64 Windows packages. To build locally, run `./build.sh` in a configured MSYS2 environment, or use `./build.sh -p win64-cross` with the MinGW cross-toolchain variables `CROSSPREFIX` and `CROSSAR`. The emulator is written to `dist/coppermine.exe`.

To build the firmware, see [`firmware/README.md`](firmware/README.md).

## Releases and updates

[Coppermine release](.github/workflows/coppermine-release.yml) is the only supported release workflow. Run it manually on `master` or push to that branch. Other branch pushes and pull requests use [CI](.github/workflows/ci.yml) for builds and unit tests. Pushing a version tag alone does not publish. To check version selection without publishing, run `python3 .github/scripts/test-release-version.py` on Linux with PyYAML, Git, Make, GNU tar, zip and zstd.

Every push to `master` publishes a release on the [Releases page](https://github.com/Rabiehw1/Original-Xbox/releases), tagged `v0.1.N` (N counts up). The series number lives in `.github/release-series`; change it to start, say, `0.2.N`. Each release contains:

| File | What it is |
|------|-----------|
| `coppermine-<version>-windows-x86_64.zip` | Emulator for most Windows PCs |
| `coppermine-<version>-windows-<arch>-pdb.zip` | Debug symbols for crash reports |
| `coppermine-firmware-<version>.bin` | Clean-room firmware, also inside each Windows zip as `coppermine-firmware.bin` |
| `coppermine-windows-x86_64.zip`, `coppermine-firmware.bin` | The same files under fixed names |
| `manifest.json` | Machine-readable summary for launchers |
| `SHA256SUMS` | SHA-256 of every file |

### For launchers

- **Latest version:** `https://github.com/Rabiehw1/Original-Xbox/releases/latest/download/manifest.json` always serves the newest manifest. The fixed-name files work the same way, e.g. `.../releases/latest/download/coppermine-windows-x86_64.zip`.
- **GitHub API:** `https://api.github.com/repos/Rabiehw1/Original-Xbox/releases/latest` (unauthenticated requests are limited to 60 an hour per IP, so prefer the manifest link).
- **Manifest format** (`schema` 1):

```json
{
  "schema": 1,
  "name": "Coppermine",
  "console": "xbox",
  "version": "0.1.7",
  "tag": "v0.1.7",
  "commit": "<full git SHA>",
  "published": "2026-11-28T05:00:00Z",
  "release_url": "https://github.com/Rabiehw1/Original-Xbox/releases/tag/v0.1.7",
  "assets": {
    "windows-x86_64": { "name": "...", "url": "...", "size": 0, "sha256": "..." },
    "firmware":       { "name": "...", "url": "...", "size": 0, "sha256": "..." }
  }
}
```

Compare `version` with the installed one, download the asset's `url` (a versioned link, so it never changes under you), and check its `sha256` before installing. Versions are `MAJOR.MINOR.PATCH` numbers; compare them numerically, not as text. Each zip holds `coppermine.exe` and its files at the top level. Coppermine's own updater (Help → Check for Updates..., and the "Check for updates" setting) uses the same releases. It replaces the emulator and the bundled firmware together.

### Bundled firmware

When the BIOS setting is empty, or names a file called `coppermine-firmware.bin`, Coppermine boots the `coppermine-firmware.bin` next to `coppermine.exe` and skips the MCPX boot ROM. To use a console dump instead, choose it in Settings → System.

With the bundled firmware and an empty **Hard Disk** setting, Coppermine creates
a sparse FATX disk named `coppermine-hdd.qcow2` in its settings folder. Games use
this disk for saves and caches. The disk is reused across runs and updates.
Space that a game reserves without writing (a cache file it makes hundreds of
MB long, for example) is stored as zeros that take no room, so the disk file
grows only with real data.
You can also select an existing Xbox disk image in **Settings → System**.

## Choosing a game

In Arcadia, select an Xbox game and choose **Play**. Arcadia passes the image to Coppermine using `-dvd_path <image>`. Coppermine boots straight into the selected disc. **Machine → Quit to Launcher** and **Return to Library** in the controller menu end that game session and bring Arcadia back. The same direct-launch behavior is available to other frontends.

Coppermine starts with an empty drive and shows the launcher: the `.iso`, `.xiso` and `.chd` discs in the games folder (and its immediate subfolders). Choose one, with a double-click, Enter or the controller's A button, and Coppermine inserts it and boots it. **Quit to Launcher** (Machine menu, or the game menu opened with Xbox Guide, Esc or Back + Start) ejects the disc and returns to the list. The chosen disc is not kept for the next launch. To keep the old behaviour, turn off `general.launcher.show_on_start` in `coppermine.toml`.

Coppermine accepts a single image file, a converted XISO or a full Redump-style `.iso`. Coppermine finds the game partition in either (at byte 0 in an XISO, after the video partition in a full image) and, with the bundled firmware, serves it as the game's `D:`. With no security data the volume keeps its usual name, `\Device\CdRom0`, which retail games link `D:` to, but reports itself as a read-only disk, and both XISO and full XGD1 images support read-only DVD queries. Missing security data is reported as unavailable. Some titles may return to the dashboard. No security data is made up. An image with no Xbox game partition is refused with a message saying so. `coppermine.log` and `firmware.log` record how each image was mounted.

If you have a security-sector dump from the same disc, put it beside the image with the same base name (for example, `Game.iso` and `Game.ss`). Coppermine also recognizes binary `.ss.bin` and `.dvd` files. With one, the game partition stays on the DVD drive (`\Device\CdRom0`) and the drive serves the dump's security data as it is. Coppermine never makes security data up.

Optional 2048-byte physical format and manufacturing information files use the same stem, for example `Game.pfi.bin` and `Game.dmi.bin`. Use only companions dumped from that disc. Coppermine checks file sizes but cannot verify provenance. It logs companion availability and the SHA-256 of the unmodified root `default.xbe` in `coppermine.log`. The hash is skipped for executables over 64 MiB. Use the matching firmware for full XGD1 drive queries.

If the game requests the Xbox dashboard immediately after a failed startup disc check, Coppermine shows **Disc check failed** with the message “Coppermine does not bypass disc checks required by the game. Your disc failed this check.”

A game that starts another executable on its disc (a separate multiplayer `.xbe`, for example) gets it from the same image. Coppermine has no Xbox dashboard. When a game asks for one, or launches `xboxdash.xbe`, Coppermine pauses the console and its window says which dashboard page the game wanted, with **Restart game** and **Quit to launcher** (**Return to library** when Arcadia started the game). Conker: Live & Reloaded does this when you choose Xbox Live: with no network connection it asks for the dashboard's network settings. Coppermine never runs a dashboard, or the `dashupdate.xbe` that Xbox Live games carry on their discs, and a replacement dashboard can't be set up yet. Outside Coppermine the firmware shows the same message on screen and restarts the game when you press A.

For Broken Sword (USA), the converted XISO was verified through the opening movie when the drive still made up security data; with the hard-disk mount it needs testing again. The firmware records each security read a game makes in `firmware.log`.

### CHD images

Coppermine also plays discs compressed as CHD (MAME's Compressed Hunks of Data format), read through the bundled [libchdr](https://github.com/rtissera/libchdr). Make them from an `.iso` or `.xiso` with `chdman createdvd -i Game.iso -o Game.chd`; older chdman versions without `createdvd` can use `chdman createraw -i Game.iso -o Game.chd -hs 4096 -us 2048`. In tests, two Xbox games shrank by 15 and 27 percent.

- Only DVD CHDs work. A CHD made with `createcd` is refused with a message saying so, and so is a CHD that needs a parent file.
- A security-sector dump is found by the CHD's name, as for an ISO: `Game.chd` with `Game.ss`.
- The image is read-only, like a disc.

## Logs

Coppermine writes logs to a `logs` folder inside its settings folder. On Windows that's normally `%APPDATA%\coppermine\coppermine\logs`, or a `logs` folder next to `coppermine.exe` in portable mode. **Help → Open Logs Folder** opens it.

To put the logs somewhere else, for example a launcher's own folder, use either of these (the first one set wins):

1. the command-line option `-logs_path <folder>`, e.g. `coppermine.exe -logs_path "C:\Games\Coppermine\logs"`
2. the environment variable `COPPERMINE_LOGS=<folder>`

The folder is created if it doesn't exist. If it can't be created, Coppermine says so in `coppermine.log` and falls back to the default folder. The first line of `coppermine.log` says which folder is in use and why.

| File | Contents |
|------|----------|
| `coppermine.log` | Everything the emulator prints. If a console or a parent process's pipe is attached, output still goes there too. |
| `firmware.log` | Everything the guest firmware writes to debug port `0xE9`. The Coppermine firmware writes its whole boot log there from the first instruction, so failures before the screen is set up are recorded too. |
| `gpu-trace.log`, `gpu-trace-earlier.log` | Only with **Debug → Record GPU commands** on (`general.detailed_gpu_trace`; takes effect at the next start): the GPU's command stream, in 8 MB pieces. `gpu-trace.log` is the newest piece and `gpu-trace-earlier.log` the one before it. |
| `last-session.json` | How the current or most recent run went (below). |
| `*.prev.log`, `last-session.prev.json` | The same files from the run before. |

`last-session.json` (`schema` 1):

```json
{
  "schema": 1,
  "version": "0.1.7",
  "commit": "<git SHA>",
  "pid": 1234,
  "started": "2026-11-28T05:04:36Z",
  "ended": "2026-11-28T05:04:51Z",
  "state": "exited",
  "detail": "",
  "firmware_status": "ok: hardware and kernel started",
  "log": "coppermine.log",
  "firmware_log": "firmware.log",
  "gpu_trace_log": "gpu-trace.log",
  "gpu_trace_earlier_log": "gpu-trace-earlier.log"
}
```

- `state` is `running` while Coppermine runs, `exited` after a normal exit, or `crashed` with the reason in `detail` (e.g. `segmentation fault (signal 11)`, or a Windows exception code and address). If the process has gone and `state` still says `running`, it was killed or the PC lost power.
- `firmware_status` is the firmware's last `[fw-status]` line (filled in on exit): `ok: ...`, `warning: ...`, `failed: ...` or `crashed: ...`. It's empty when the firmware wrote none, e.g. with a Microsoft BIOS.
- The `gpu_trace_*` names are listed in every run; the files exist only when GPU recording was on.

A launcher can read `last-session.json` after Coppermine exits to show what went wrong, and offer to attach the `.log` files to a bug report.

### Uploading logs to GitHub

Coppermine can send each session's logs to the `logs` branch of this repository, so they can be read on GitHub. Each session gets a folder `logs/<start time>_<commit>/` holding `coppermine.log`, `firmware.log` and `last-session.json`, and the GPU trace files when recording is on.

1. On GitHub, create a fine-grained personal access token (Settings → Developer settings → Fine-grained tokens) for this repository only, with **Contents: Read and write**.
2. In Coppermine, paste it into Settings → General → Log upload → GitHub token. It is stored in plain text in `coppermine.toml`.

Logs of the previous session are uploaded when Coppermine starts, once each. **Help → Upload Logs Now** uploads the running session's logs as they are. Logs over 16 MB keep their first and last 8 MB. The branch is created on first use.

During gameplay, press **Xbox Guide** or **Esc** to open the game menu. Press **B** or **Esc** to go back. The opening animation ignores input. Release a held Guide button and press it again after the animation ends. **F1** still opens settings.

## Settings

Coppermine stores settings in `coppermine.toml` under the `coppermine` app-data directory.

**Save-state compatibility** — Coppermine now uses the `cppm` snapshot header. Snapshots from earlier builds or xemu cannot be loaded or migrated. Save progress in the game before upgrading. In-game saves on the Xbox hard-drive image are unaffected.

### Game compatibility at startup

When you start 2002 FIFA World Cup (4541000B) directly from an ISO or XISO with the bundled firmware, Coppermine uses software x87 emulation to draw the pitch markings correctly. This can reduce performance. It applies until you exit Coppermine and leaves your saved Hard FPU setting unchanged.

When booting Def Jam Fight for NY (45410049) directly from an ISO or XISO with the bundled firmware, Coppermine uses an instruction-based clock. This keeps controller updates running when the host misses a frame deadline. It can slow the game down. You can also select this clock at startup with `-icount shift=0,sleep=on`. The clock applies until you exit Coppermine, including if you change discs.

### Fast disc loading

**Settings → System → Fast disc loading** (`sys.fast_disc_loading`) is on by default: every disc read finishes in about a millisecond. Turn it off to have the firmware wait as long as a real Xbox DVD drive would (seeks of up to 150 ms and about 5 MB/s), for example if a game misbehaves with instant loading. The change applies at the next disc read. Arcadia shows the same setting under Original Xbox → System. The firmware reads it from I/O port `0xEA`, which only Coppermine provides; see [`firmware/README.md`](firmware/README.md).

## Credits and licence

Coppermine is a fork of [xemu](https://github.com/xemu-project/xemu) by Matt Borgerson and the xemu contributors, which is itself built on [QEMU](https://www.qemu.org). Like both, it's licensed under the GNU GPL version 2; see [`LICENSE`](LICENSE) and [`COPYING`](COPYING). Individual files keep their original copyright notices.

CHD support uses [libchdr](https://github.com/rtissera/libchdr) (BSD 3-clause), vendored in `subprojects/libchdr` with the LZMA SDK (public domain), zstd (BSD) and dr_flac (public domain or MIT-0) that it includes. Their licence texts are in [`licenses/libchdr.license.txt`](licenses/libchdr.license.txt).

Report Coppermine problems in [GitHub Issues](https://github.com/Rabiehw1/Original-Xbox/issues).

"Xbox" is a trademark of Microsoft. Coppermine isn't affiliated with or endorsed by Microsoft or the xemu project.
