# Standard XBE probe

This tiny homebrew tests the standard Xbox image base `0x00010000` and a
kernel import by ordinal. It prints `NXDK HOME BREW PASS` through
`xboxkrnl.exe` ordinal 8 (`DbgPrint`) and returns 0 to Coppermine.

Build it from a public XboxDev/nxdk checkout with a C++ compiler, Make,
Clang, `lld-link`, `llvm-dlltool` and Python 3 available. Use an MSYS2
shell on Windows.

```sh
export NXDK_DIR=/path/to/nxdk
make -C "$NXDK_DIR/tools/cxbe"
sh firmware/homebrew-nxdk/build.sh
```

The default output is `firmware/build/nxdk-probe/default.xbe`. Pass a
different directory as the script's sole argument. The script also emits
the input PE and the converter's layout report. Set `XBE_MODE=debug`
and choose a separate directory to test the debug address encoding.

The build uses nxdk's unmodified `cxbe` converter and
`lib/xboxkrnl/xboxkrnl.exe.def`. Verified with nxdk commit
[`fafbe41`](https://github.com/XboxDev/nxdk/commit/fafbe41b48fa00a31b79dd49ad1f86a30adcdd9e).

## D-pad demo

Build and package the playable title from the repository root.

```sh
NXDK_TITLE=playable sh firmware/homebrew-nxdk/build.sh
make -C firmware nxdk-kit NXDK_XBE="$PWD/firmware/build/nxdk-playable/default.xbe"
```

Extract the kit alongside your CopperMine Windows executable and DLLs.
Run `Run-NXDK-Test.cmd`. The launcher attaches the included FATX disk as
an IDE hard disk and starts the supplied firmware. Use the arrow keys to
move the square and press **B** to return to the firmware screen. The
console prints `NXDK PLAYABLE INPUT` after movement and
`NXDK PLAYABLE PASS` after exiting. A gamepad can also be assigned to
port 1 in the emulator's input settings.

The title uses Xbox kernel ordinals for framebuffer setup, timing, PCI
configuration reads and contiguous memory. The XID driver runs in the
title. The current firmware implements the 640×480p scanout and the
relative, nonalertable kernel delays exercised by this demo.

## Boot the D-pad demo from disc

Build the playable XBE as above, then run:

```sh
make -C firmware nxdk-disc-kit NXDK_XBE="$PWD/firmware/build/nxdk-playable/default.xbe"
```

Extract `firmware/build-nxdk/NXDK-Disc-Test.zip` beside the Windows
`coppermine.exe` and run `Run-NXDK-Disc.cmd`. The launcher attaches
`nxdk-dpad.iso` as a DVD and supplies the disc-capable firmware. It
does not attach a hard disk. To set it up manually, use
`nxdk-test-bios.bin` as the flash ROM, insert `nxdk-dpad.iso`, and
reset. Boot should print `XDVDFS PASS`. Move the square with the arrow
keys and press **B** to see `NXDK PLAYABLE PASS` and `Disc PASS`.

The storage-demo firmware first tries the primary-slave ATAPI drive.
It supports 2,048-byte blocks and standalone XDVDFS images with a root
`default.xbe`. If no usable disc filesystem or root title is found, it
tries the existing HDD fixture. The ISO contains an Xbox game partition
starting at sector zero.

When a disc title is running, the kernel supports synchronous,
read-only `NtOpenFile`, `NtReadFile`, `NtQueryDirectoryFile`, and
`NtClose` on `D:\` and the CD-ROM device path. Directory queries
return one ANSI-name entry per call, with wildcard filtering and
restart. HDD and asynchronous I/O are outside this implementation.

The title kernel also supports immediate creation of worker threads
using `PsCreateSystemThreadEx`, independent static TLS, thread-handle
waits, and `PsTerminateSystemThread`. Title memory stays allocated
until the workers exit. Suspended creation, TLS callbacks, alertable
waits and thread extension data are outside this implementation.

Title synchronization supports unnamed manual/auto-reset event and
recursive mutant handles, in-place Xbox critical sections, and direct
`KEVENT` initialization, signalling, and single-object waiting.
Nonalertable waits support relative timeouts. Naming, APCs, waits on
multiple objects and scheduler priority boosts are outside this implementation.

Title memory supports page-granular reserve, commit, decommit, release,
protection and queries for dynamic allocations. Contiguous allocations
support inclusive physical bounds and power-of-two alignment. This
identity-mapped build backs reserved space with physical pages. Read-only
and no-access protections use the page table. The target CPU does not
provide execute-disable paging.

Retail disc asset APIs also support read-only `NtCreateFile` opens,
directory-relative paths, file and volume information queries, and
64-bit seek through `FilePositionInformation`. Disc startup assigns
`D:` to `\Device\CdRom0`; the symbolic-link exports allow the title
to query, remove, and recreate that link. Timestamps and a volume
label are unavailable. HDD paths and disc writes remain unsupported.

### FATX boot regression

Build the original FATX probe with `NXDK_TITLE=fatx`, then put its XBE
in an XDVDFS fixture. From the repository root, with the standard firmware
toolchain and nxdk configured:

```sh
NXDK_TITLE=fatx sh firmware/homebrew-nxdk/build.sh firmware/build/fatx-probe
python3 firmware/tools/make-xdvdfs-image.py firmware/build/fatx-probe/default.xbe firmware/build/fatx-probe/fatx.iso
make -C firmware STORAGE_DEMO=1 BUILD=build-fatx-boot
python3 firmware/tools/test-fatx-boot.py /path/to/coppermine.exe firmware/build-fatx-boot/bios.bin firmware/build/fatx-probe/fatx.iso
```

The runner uses a disposable, logically 8 GB raw disk and starts CopperMine
twice. It expects `FATX BOOT CREATE PASS` on the first boot and
`FATX BOOT PERSIST PASS` on the second. Both boots query free space and open
the same parent and child directories through the Xbox kernel ABI. The first
boot creates and writes a 20,003-byte save file. Both boots read it and
validate every byte.
