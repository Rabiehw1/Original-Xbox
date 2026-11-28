# Coppermine

Coppermine is an original Xbox emulator for Windows, with its own clean-room boot firmware in progress.

- **The emulator** runs Xbox software the same way its upstream does: you supply the BIOS, MCPX boot ROM and hard-drive image dumped from your own console.
- **The firmware** (`firmware/`) is a from-scratch replacement for the console's flash BIOS, written only from public documentation. It boots in Coppermine with no MCPX boot ROM and brings up memory, the CPU, interrupts, timers, PCI, video and a small kernel. It doesn't run games yet. See [`firmware/README.md`](firmware/README.md).

## Building

GitHub Actions produces x86-64 and Arm64 Windows packages. To build locally, run `./build.sh` in a configured MSYS2 environment, or use `./build.sh -p win64-cross` with the MinGW cross-toolchain variables `CROSSPREFIX` and `CROSSAR`. The emulator is written to `dist/coppermine.exe`.

To build the firmware, see [`firmware/README.md`](firmware/README.md).

## Settings

Coppermine keeps its settings in its own folder (`coppermine.toml` under the `coppermine` app-data directory), separate from any xemu installation. Settings from xemu aren't imported automatically; copy `xemu.toml` over and rename it to `coppermine.toml` if you want to keep them. Save-state snapshots use the same format as xemu's.

## Credits and licence

Coppermine is a fork of [xemu](https://github.com/xemu-project/xemu) by Matt Borgerson and the xemu contributors, which is itself built on [QEMU](https://www.qemu.org). Like both, it's licensed under the GNU GPL version 2; see [`LICENSE`](LICENSE) and [`COPYING`](COPYING). Individual files keep their original copyright notices.

xemu's documentation at [xemu.app](https://xemu.app) still applies to most of the emulator. Please report Coppermine problems [here](https://github.com/Rabiehw1/Original-Xbox/issues), not to the xemu project.

"Xbox" is a trademark of Microsoft. Coppermine isn't affiliated with or endorsed by Microsoft or the xemu project.
