# Coppermine clean-room firmware

A from-scratch replacement for the original Xbox flash BIOS. The long-term goal is a BIOS and kernel that can boot games with no Microsoft code, so users don't need to dump anything from their own console.

## Status: milestone 5 — read-only storage and homebrew launch

The image boots with **no MCPX boot ROM**, qualifies RAM before using it, brings up the core hardware, draws its boot screen and starts a small kernel.

![Boot screen in the fork's emulator](docs/boot-screen.png)

| Step | What it does |
|------|--------------|
| Boot | Reset vector at `0xFFFFFFF0` → 16-bit entry → flat GDT → 32-bit protected mode |
| Pre-RAM | Runs from ROM using only CPU registers, before any RAM use: diagnostics, a measured delay source, a minimal PCI route to the GPU, a chip ID check, a read-only snapshot of the memory controller, the memory profile's controller operations, then register-only RAM tests (walking 1/0, boundary markers, retention). Only then does it set up the stack and enter C with the qualified RAM size. See *Memory bring-up* below |
| Console | Enables COM1 on the Super I/O chip; mirrors output to debug port `0xE9`; keeps a log for the screen |
| RAM | Uses the size qualified by the pre-RAM stage. Emulator profiles may also probe for the emulator's 128 MiB option. After PCI and GPU setup, re-checks that memory still works |
| CPU | Identifies the CPU; enables the x87 FPU and SSE; sets MTRRs (RAM write-back, flash write-protect, everything else uncached); turns on caches |
| Interrupts | Loads an IDT with handlers for all 32 CPU exceptions (prints registers and halts); remaps the two 8259 PICs to vectors `0x20–0x2F`; puts the CPU's local APIC (if present) in virtual-wire mode so PIC interrupts reach the CPU; runs a breakpoint self-test |
| Timers | 8254 PIT at 1 kHz on IRQ0 with `sleep_ms()`; measures the CPU clock from the timestamp counter; reads the date and time from the RTC |
| PCI | Numbers buses behind bridges; sizes and assigns every BAR (memory at `0xE0000000+`, I/O at `0xC000+`); programs the AGP bridge's windows; enables decoding |
| GPU | Finds the NV2A on bus 1 and checks its registers respond |
| Board | Talks to the SMBus controller; reads the system controller's version and which AV cable is plugged in; detects which video encoder is fitted |
| Display | Programs the GPU's display controller for 640×480, 32 bits per pixel, scanning out from a framebuffer in the top 4 MiB of RAM; draws a header, a colour test strip and a scrolling text console that replays the boot log; keeps a live uptime clock |
| Kernel memory | Enables supervisor-only identity paging and allocates zeroed, contiguous 4 KiB pages. Reserves low firmware RAM, page tables and the framebuffer. Leaves the null page unmapped |
| Kernel tasks | Runs round-robin tasks with a 10 ms time slice, private stacks, floating-point context, timed sleep, yield and stack reclamation after a task returns. Tasks that wait are blocked in the scheduler (no polling) and run again within about 1 ms of being woken |
| Kernel sync and heap | Events (manual- and auto-reset), recursive mutexes, counting semaphores, all with timeouts; a 16-byte-aligned heap for small and large blocks; boot-log printing that never interleaves between tasks |
| Native test title | Exercises page allocation, timer preemption, timed sleep and manual-reset events using the same APIs available to linked firmware tasks |
| Kernel self-tests | 52 checks run at boot: heap layout and reuse, four tasks contending for a mutex across sleeps, a semaphore producer/consumer ring, auto-reset hand-off, timeout accuracy and wake latency |

The kernel runs as part of the flash image. The opt-in storage demo reads a file from a stock-layout FATX partition and launches a small, source-built homebrew XBE.

## Native task APIs

- `mm_alloc_pages(count)` returns a zeroed, page-aligned run or NULL. Pass the original pointer and count to `mm_free_pages()`. Addresses are both virtual and physical in the current identity mapping.
- `sched_create(entry, arg)` queues a kernel task. A task can call `sched_yield()` or `sched_sleep(ms)`. Returning from its entry point ends the task. Tasks share one supervisor address space.
- `kapi_ticks_ms()` returns a wrapping 32-bit monotonic millisecond count. Use unsigned subtraction for elapsed time. `kapi_delay_ms()` sleeps the current task.
- Every wait takes a timeout in milliseconds: `0` checks without waiting, `KAPI_WAIT_FOREVER` never times out. A waiting task is blocked in the scheduler. Don't wait from an interrupt handler.
- **Events:** a zero-initialized `struct kapi_event` is manual-reset: once signaled it releases every waiter until reset. `kapi_event_init(&e, true)` makes an auto-reset event that releases one waiter per signal. Signal and reset are safe from interrupt handlers.
- **Mutexes:** a zero-initialized `struct kapi_mutex` is unlocked. Locks are recursive; only the owner can unlock. Tasks only.
- **Semaphores:** `kapi_semaphore_init(&s, initial, max)`; wait takes one unit; release adds units and fails if that would pass the maximum. Release is safe from interrupt handlers.
- **Heap:** `kapi_alloc`, `kapi_alloc_zeroed` and `kapi_free` (16-byte aligned). Blocks up to 2 KiB come from shared slab pages; larger ones get their own pages.

See `src/title.c` for a linked example and `src/ktest.c` for every primitive under contention. Their results appear in the boot log as `Native title PASS` and `Kernel self-test PASS`.

## Building

Needs `clang`, LLVM's `ld.lld` and `llvm-objcopy`, `nasm` and `make`. LLVM's linker is used because it builds this ELF image on any host; on Windows, GNU `ld` only produces Windows executables.

```sh
cd firmware
make            # -> build/bios.bin (256 KiB)
```

- **Linux:** install `clang`, `lld`, `llvm`, `nasm` and `make` from your package manager.
- **Windows:** in the same MSYS2 environment you build the emulator in, install the clang, lld, LLVM tools, nasm and make packages for that environment. *The firmware build hasn't been tried on Windows yet.*

Python 3 is needed to generate the storage fixture or regenerate the font.

The memory profile is chosen at build time (see *Memory bring-up*):

```sh
make                                   # MEMPROFILE=emulator (default)
make MEMPROFILE=samsung-k4d263238m     # retail board; refuses to build until its open items are closed
```

## Running

In this fork's emulator, after building it with `./build.sh` at the repo root:

```sh
make run
```

That writes a throwaway settings file into `build/` (your normal settings are untouched) with the MCPX boot ROM left empty, and adds the `lpc47m157` Super I/O device so COM1 output appears in your terminal. It looks for `../dist/coppermine.exe` on Windows and `../dist/coppermine` elsewhere; override with `make run EMU=/path/to/coppermine`.

You can also pick `build/bios.bin` as the BIOS in the emulator's settings and leave the MCPX boot ROM path empty. The boot screen appears in the emulator window either way.

For a quick check on a generic PC model, `make run-qemu` builds with the `qemu-pc` memory profile into `build-qemu/` and boots it in stock QEMU. It checks pre-RAM qualification, CPU setup, interrupts, the timer and the kernel core. Look for `Native title PASS` on the debug console. Xbox-specific display hardware is unavailable in this test.

## Playing Flux Rail

Extract `Flux-Rail.zip` next to `coppermine.exe` and double-click
`Play-Flux-Rail.cmd`. Press A or Enter to start or replay, A to switch tracks,
and B or Backspace to return to the firmware screen. For a gamepad, bind it
to Port 1 in CopperMine and use A, Start, B or Back.

Build the kit from source with `make flux-rail-kit` (also needs Python 3 and
`qemu-img`). The game is an original freestanding i386 XBE. It uses the
included firmware's private versioned ABI for double-buffered video,
timing and controller input. The firmware polls Xbox XID reports through
the MCPX USB OHCI controller. The kit boots its own FATX disk with a
disposable disk copy and temporary settings.

## Running the storage and XBE smoke test

From `firmware/`, run `make run-storage` in the same MSYS2 environment used to build the emulator. To use another emulator binary, pass `EMU=/path/to/coppermine.exe`.

This builds a separate BIOS in `build-storage/` and generates a sparse raw disk image with the standard Xbox C: partition. Use an NTFS workspace on Windows. The emulator attaches the fixture as the primary IDE disk with snapshot mode enabled and uses a separate settings file. The fixture generator never overwrites an existing image. Run `make clean` to regenerate the demo with a fresh image.

The firmware identifies the drive with ATA PIO, mounts FATX read-only, verifies `/homebrew/proof.txt` and loads the fragmented `/homebrew/default.xbe`. The expected output includes:

```
  ATA primary HDD: 5633024 sectors (read-only PIO)
  FATX PASS: Coppermine FATX fixture v1
Homebrew XBE PASS
  Storage PASS: homebrew XBE returned 0
  Storage PASS: a second task read the disk concurrently
```

The launch path is enabled only in the storage demo build. Use it with trusted homebrew. Titles run in the kernel address space, with a separate stack supporting up to 1 MiB of requested stack space. Flux Rail uses the private CopperMine test API. The independently built probe and D-pad demo exercise standard kernel imports. The previous `0x01000000` test layout still supports 4 MiB of image memory. A standard image can load at `0x00010000` with up to 8 MiB of image memory and either retail or debug address encoding. The initial title thread supports a static TLS template, zero-fill and a TLS index. The loader reports unsupported TLS callbacks, non-kernel import tables, and unresolved kernel ordinals before executing a title. Disk access is serialised with a kernel mutex. The ATA driver supports an unlocked primary master with 512-byte sectors and LBA28.

## Running the nxdk XBE probe

The [probe source and build instructions](homebrew-nxdk/README.md) produce
an independently built `default.xbe` using nxdk's `cxbe`. Package it with
the matching firmware and a FATX fixture using Python 3 and `qemu-img`:

```sh
make -C firmware nxdk-kit NXDK_XBE=/absolute/path/to/default.xbe
```

Extract `firmware/build-nxdk/Standard-XBE-Test.zip` next to
`coppermine.exe` and open `Run-NXDK-Test.cmd`. A successful test prints
`NXDK HOME BREW PASS` through the standard `DbgPrint` import and
`Storage PASS: homebrew XBE returned 0`. The launcher uses its own
temporary settings and disk copy. Builds with CopperMine session logging
save the test logs under `%LOCALAPPDATA%\CopperMine\NXDK-Test` after exit.

## Status lines

Besides the boot log, the firmware writes machine-readable status lines. Coppermine saves them in `logs/firmware.log` and copies the last one into `logs/last-session.json` (see the top-level README, "Logs"):

| Line | When |
|------|------|
| `[fw-status] ok: hardware and kernel started` | Bring-up finished; the scheduler is starting |
| `[fw-status] warning: kernel self-test failed (N of M)` | A boot-time kernel self-test failed |
| `[fw-status] failed: <reason>` | Boot stopped, e.g. `failed: pre-RAM stage 0x00000017: RAM test failed` |
| `[fw-status] crashed: CPU exception <n> (<name>) at <address>` | The CPU hit a fault |

## Tested output

Coppermine (based on xemu 0.8.139), 64 MiB, no MCPX boot ROM, `emulator` profile (abridged):

```
pre-RAM: start, profile emulator: RAM already initialised, no DRAM commands
pre-RAM: RAM qualified, MiB = 0x00000040

Coppermine firmware 0.4.1
...
[  367 ms] Display
  640x480, 32 bpp, framebuffer at 03c00000
[  408 ms] Kernel memory
  paging enabled, 14959 free pages
[  412 ms] Kernel scheduler
  Native title PASS: pages, preemption, sleep, event handoff
  Kernel self-test PASS: 52 checks (heap, mutex, semaphore, events) in 153 ms
```

Stock QEMU also passed the kernel smoke test with 64 MiB and 128 MiB.

## Memory bring-up

Implements `docs/specs/memory-bring-up.txt` ("Original Xbox cold-boot DDR bring-up — hardware behavior specification"). Code: `src/mem/preram.asm`; profiles: `src/mem/profiles/`.

### How the pre-RAM stage works

- Runs straight after the switch to 32-bit mode, before the stack, `.data` or `.bss` exist.
- Code and tables are in ROM. There is no stack: subroutines return through a register (`EBP`), and values that must survive are kept in MMX registers.
- Interrupts stay off, caching stays off, and no PCI device is given bus-master rights.
- Every wait is bounded. Every failure prints a stage code and message on COM1 and port `0xE9`, writes the code to POST port `0x80`, and halts without touching RAM.
- The delay source is 8254 timer channel 2, polled through port `0x61`. Delays are counted for the standard 1.193182 MHz input clock; if the console's clock is slower, delays come out longer, which is the safe direction for minimum timings.

### Memory profiles

| Profile | Use | Controller operations | Status |
|---------|-----|-----------------------|--------|
| `emulator` (default) | This fork's emulator | None issued (RAM works from reset); one read-only check exercises the table interpreter | Tested |
| `qemu-pc` | `make run-qemu` | None; no GPU route | Tested |
| `samsung-k4d263238m` | Retail board, 4× K4D263238M-QC50, 64 MiB | Spec steps listed, **all open** | **Refuses to build**: 12 open controller items and 7 open datasheet values |

A profile's controller operations are a table of `MEMOP_WRITE`, `MEMOP_POLL`, `MEMOP_POLL_NONZERO` and `MEMOP_DELAY_US` entries, each carrying a description and a source. The pre-RAM stage prints each one as it runs it. An operation the spec requires but nothing yet defines is a `MEMOP_OPEN` entry. The assembler lists every open item and fails the build while any remain. That's how the spec's rule "gate each write on a sourced definition or repeatable observed effect" is enforced. `docs/bench/README.md` describes the evidence needed to close an item.

### Spec coverage

| Spec section | Done | Open (needs a physical board) |
|--------------|------|-------------------------------|
| 1. Board profile | Samsung profile created with capacity and chip type | Board revision, NV2A stepping and chip markings from the specimen |
| 2. Pre-RAM stage | Inserted before stack/`.data`/`.bss`/`fw_main`; ROM and registers only; interrupts and caching off; no bus masters; bounded failure path with stage markers; PCI route to BAR0, using what decodes at reset and falling back to `0xFD000000`; ID `10de:02a0` and chip ID checks; PFB located and snapshotted read-only | Which diagnostic channel is observable on a retail board |
| 3. DDR bus behaviour | Measured delay source; command sequence a–f laid out in the profile; ns-to-clock rounding helper | Every controller operation that produces it; datasheet timing values; refresh interval check at the pins |
| 4. NV2A profile validation | Gate that blocks unsourced writes; evidence template | All bench evidence |
| 5. Handoff | Walking 1/0; markers at every power-of-two address, all written before any is read; retention wait; scratch reset; hardware profiles use the qualified size instead of probing; memory re-checked after PCI and GPU setup | Cold starts from discharged power, warm reset, CPU+GPU stress, records per profile |

Tested in the emulator: the full emulator path, plus two deliberate failures (a missing GPU bridge, and a profile claiming 256 MiB on a 64 MiB machine, caught at the 64 MiB boundary).

## Memory map

| Address | Contents |
|---------|----------|
| `0x00000000`, `0x00001000` and every power of two up to the profile size | Pre-RAM test markers; cleared before handoff |
| `0x00010000–0x000FFFFF` | Permanently reserved low portion of the standard XBE range |
| `0x00810000–0x0088FFFF` | Firmware data, BSS and boot stack |
| `0x00890000` | Top of boot stack |
| `0x00100000` to the framebuffer reservation | Page tables and allocatable 4 KiB pages |
| top 4 MiB of RAM (`0x03C00000` with 64 MiB) | Reserved for the 640×480×4-byte framebuffer |
| `0xE0000000–0xFDFFFFFF` | PCI memory BARs (assigned in C) |
| `0xFD000000` | NV2A registers during the pre-RAM stage, if unassigned at reset; moved by PCI enumeration later |
| `0xFF000000–0xFFFFFFFF` | Flash, mirrored; a 256 KiB image ends at `0xFFFFFFFF` |
| `0xFFFC0000` | `.text`, `.rodata`, then the `.data` load image |
| `0xFFFFFE00` | 16-bit entry code and GDT |
| `0xFFFFFFF0` | Reset vector |

## Known limits

- **Real hardware: memory controller.** The pre-RAM stage and its checks are in place, but the retail profile's controller operations are still open, so the firmware can't yet start RAM on a real console. Closing them needs the bench work in `docs/specs/memory-bring-up.txt` section 4.
- **Real hardware: picture on a TV.** The display controller is programmed with standard VGA 640×480 timings, but the pixel clock (the GPU's video PLL) and the video encoder are not set up yet. The emulator shows the framebuffer without them; a real console needs both, and they have to be checked on real hardware. The CX25871's register set is in Conexant's public datasheet; the other two encoders still need sources.
- **Real hardware: framebuffer caching.** The CPU draws through its write-back cache and flushes with `WBINVD` after each line. The framebuffer still needs a write-combining mapping.
- **Real hardware: timer clock.** The PIT is programmed for the standard PC input clock (1,193,182 Hz). The real console's clock should be measured before relying on it.
- **Retail consoles** have no Super I/O chip, so there is no serial output there.
- **Interrupt routing.** Only IRQ0 (timer) is enabled. Device IRQs need the MCPX's PCI interrupt routing set up, which comes with the drivers.
- The RAM probe stops at 128 MiB.

## Clean-room rules

Everything in this folder must be written from public documentation or from behaviour observed on real hardware. **Never** work from:

- disassembly or dumps of Microsoft's BIOS, kernel, MCPX ROM or dashboard,
- leaked Microsoft SDK/XDK source or headers,
- code copied from projects that were built that way.

If someone reverse-engineers Microsoft code to learn how something works, they write a plain-language behaviour spec and hand that over. They don't write code here.

Existing emulator code in this repository (`hw/xbox/`) may be read to learn what the *emulated hardware* does, since that describes hardware, not Microsoft's software.

### Source log

Record the public source for each piece as it's written.

| File | What it does | Written from |
|------|--------------|--------------|
| `src/mem/preram.asm` | Pre-RAM stage: diagnostics, delay, PCI route, chip ID, PFB snapshot, controller table interpreter, RAM tests, handoff | `docs/specs/memory-bring-up.txt` (sections 2, 3, 5); Intel 8254 datasheet (channel 2, mode 0); PCI Local Bus and PCI-to-PCI Bridge specs; SMSC LPC47M15x and PC16550D datasheets; xboxdevwiki PCI page via the spec (`0xFD000000`); envytools nv10-pfb via the spec (PFB at `+0x100000`); `hw/xbox/nv2a/nv2a_regs.h` and `pfb.c` (PFB CFG0/CSTATUS offsets); `hw/audio/pcspk.c` (port `0x61` bit 5 = timer 2 output) |
| `src/mem/profiles/*.inc` | Memory profiles | Spec sections 1, 3, 4; Samsung K4D263238M-QC50 datasheet for timings (values still open) |
| `src/entry.asm` | Reset vector, real → protected mode, hand-off to pre-RAM stage, C runtime setup | Intel SDM Vol. 3, "Processor Management and Initialization"; segment descriptor format |
| `linker.ld` | Flash/RAM layout | x86 reset state (Intel SDM); flash mapping as emulated in `hw/xbox/xbox.c` |
| `src/console.c` | Super I/O COM1, 16550 UART, debug port, `kprintf` | SMSC LPC47M15x datasheet; National Semiconductor PC16550D datasheet; QEMU `isa-debugcon` docs |
| `src/cpu.c`, `src/cpu.h` | CPUID, FPU/SSE enable, MTRRs, caches, local APIC virtual-wire mode | Intel SDM Vol. 2 (CPUID, RDMSR/WRMSR, RDTSC); Vol. 3 "Memory Cache Control" (MTRR programming sequence), "System Programming for Instruction Set Extensions" and "Advanced Programmable Interrupt Controller"; Intel MultiProcessor Specification 1.4 §3.6.2 (virtual-wire mode) |
| `src/isr.asm`, `src/idt.c` | Exception/IRQ stubs, IDT, dispatch | Intel SDM Vol. 3, "Interrupt and Exception Handling" (gate format, error-code vectors, exception names) |
| `src/pic.c` | 8259 PIC setup, masks, EOI, spurious IRQs | Intel 8259A datasheet (ICW1–4, OCW1–3) |
| `src/timer.c` | PIT tick, sleep, CPU clock measurement, RTC | Intel 8254 datasheet; Motorola MC146818 datasheet |
| `src/pci.c` | Config access, bus numbering, BAR assignment, bridge windows | PCI Local Bus Spec 2.x; PCI-to-PCI Bridge Architecture Spec 1.1; PCI Code and ID Assignment Spec |
| `src/gpu.c` | NV2A detection | PCI ID database (10de:02a0); emulated hardware in `hw/xbox/nv2a/` (BAR layout, chip ID register) |
| `src/smbus.c` | SMBus host controller, byte-data reads and writes | AMD-756 Peripheral Bus Controller datasheet (SMBus registers); SMBus Specification 2.0; emulated controller in `hw/xbox/amd_smbus.c`, its BAR in `hw/xbox/xbox_pci.c`, device addresses in `hw/xbox/xbox.c` |
| `src/video.c` | Display controller setup (640×480×32), board/encoder detection | IBM VGA Technical Reference / FreeVGA (standard 640×480 timings, CR11 protect bit, attribute flip-flop); nouveau driver register names, MIT licence (extended CRTC lock 0x1F/0x57, 0x19, 0x25, 0x28); emulated hardware in `hw/xbox/nv2a/` (register block offsets, `PCRTC_START`, how pitch and depth are read); system controller registers in `hw/xbox/smbus_xbox_smc.c` |
| `src/fb.c` | Drawing, text console, cache flush | Original |
| `src/font_spleen.c` | 8×16 font, ASCII 0x20–0x7E | Generated by `tools/psf2c.py` from the Spleen font (BSD-2-Clause, see *Third-party code*) |
| `tools/psf2c.py` | PSF1/PSF2 font → C converter | PSF format as documented by the Linux kbd project |
| `src/string.c` | `memcpy`, `memmove`, `memset` | Original |
| `src/main.c` | Boot sequence, RAM probe, boot screen | Original |
| `src/mm.c` | Identity paging and physical page allocation | Intel SDM Vol. 3A, Paging; project link layout, PCI BAR allocator and XboxDevWiki memory map |
| `src/sched.c`, `src/isr.asm` | Task state and interrupt-driven context switches | Intel SDM Vol. 2 (IRET, FXSAVE/FXRSTOR, FNSAVE/FRSTOR); Vol. 3, Interrupt and Exception Handling |
| `src/kapi.c`, `src/title.c` | Native timing, events, mutexes, semaphores; linked test title | Original (general operating-systems practice; not modelled on any Microsoft API) |
| `src/kheap.c` | Kernel heap (size-class slabs plus page runs) | Original |
| `src/ktest.c` | Kernel self-tests | Original |
| `src/io.h` | Port I/O helpers | Intel SDM Vol. 2 (IN/OUT) |
| `src/ata.c` | Primary ATA drive identification and PIO reads | [T13 ATA/ATAPI-6](https://pdos.csail.mit.edu/6.828/2005/readings/hardware/ATA-d1410r3a.pdf), ATA8-ACS, PCI IDE Controller Specification and the emulated MCPX IDE in `hw/ide/piix.c` |
| `src/pad.c` | Polled MCPX OHCI host and one Xbox XID controller | OHCI 1.0a, USB 2.0 chapters 9 and 11, [XboxDevWiki USB](https://xboxdevwiki.net/USB) and [Xbox input devices](https://xboxdevwiki.net/Xbox_Input_Devices) |
| `src/homebrew.c`, `homebrew/game.c` | Private game ABI and Flux Rail | Original. Uses the existing NV2A framebuffer and Xbox controller reports |
| `src/fatx.c`, `src/storage.c` | Read-only FATX and stock system partition layout | [XboxDevWiki FATX](https://xboxdevwiki.net/FATX), [Hard Drive](https://xboxdevwiki.net/Hard_Drive), [FATX field observations](https://aerosoul94.github.io/blog/2020/02/25/fatx-reading-and-recovery.html) and [Free60 FATX geometry](https://free60.org/System-Software/Systems/FATX/) |
| `src/xbe.c`, `tools/make-storage-fixture.py` | Load a fixed-base homebrew title and generate the test disk | [XboxDevWiki XBE](https://xboxdevwiki.net/XBE), [kernel export ordinals](https://xboxdevwiki.net/Kernel), FATX sources above and original test code |

The fork's emulator was read to confirm which standard parts it emulates and how the display path works (`hw/display/vga.c` for which VGA registers drive scan-out): 8259 PICs and 8254 PIT (`hw/xbox/xbox.c`), the PCI-to-PCI bridge for the GPU (`hw/xbox/xbox_pci.c`) and the GPU's BARs (`hw/xbox/nv2a/nv2a.c`).

## Third-party code

`src/font_spleen.c` is generated from the 8×16 Spleen font, Copyright (c) 2018-2024 Frederic Cambus, under the BSD 2-Clause licence. The full notice is at the top of that file and must stay there. To regenerate it:

```sh
python3 tools/psf2c.py /path/to/spleen-8x16.psfu.gz src/font_spleen.c "<licence text>"
```

Spleen is at https://github.com/fcambus/spleen; on Debian and Ubuntu the `fonts-spleen` package installs `spleen-8x16.psfu.gz` under `/usr/share/consolefonts/`.

## Roadmap

1. ~~Boot stub: reset → C, serial output~~ ✔
2. ~~Core hardware: CPU setup, interrupts, timers, PCI, GPU detection~~ ✔ (emulator)
   - Pre-RAM memory stage ✔ (emulator path tested; retail controller operations open pending bench evidence)
3. ~~Video: framebuffer, boot screen, text console~~ ✔ (emulator; pixel clock and encoder for real TVs still open)
4. ~~Kernel core: paging, memory manager, threads and scheduler, synchronisation~~ ✔
5. Drivers: read-only IDE hard drive and FATX ✔. DVD, USB controllers and interrupt routing are still open.
6. XBE loader: fixed-base homebrew launch, the standard load address and the kernel exports exercised by the D-pad demo ✔. Additional Xbox kernel exports remain open.
7. A minimal dashboard
