# Coppermine clean-room firmware

A from-scratch replacement for the original Xbox flash BIOS. The long-term goal is a BIOS and kernel that can boot games with no Microsoft code, so users don't need to dump anything from their own console.

## Status: boots retail discs (in progress)

The image boots with **no MCPX boot ROM**, qualifies RAM before using it, brings up the core hardware, initializes video and starts a small kernel.

![Boot screen in the fork's emulator](docs/boot-screen.png)

| Step | What it does |
|------|--------------|
| Boot | Reset vector at `0xFFFFFFF0` → 16-bit entry → flat GDT → 32-bit protected mode |
| Pre-RAM | Runs from ROM using only CPU registers, before any RAM use: diagnostics, a measured delay source, a minimal PCI route to the GPU, a chip ID check, a read-only snapshot of the memory controller, the memory profile's controller operations, then register-only RAM tests (walking 1/0, boundary markers, retention). Only then does it set up the stack and enter C with the qualified RAM size. See *Memory bring-up* below |
| Console | Enables COM1 on the Super I/O chip; mirrors output to debug port `0xE9`; keeps a log for the screen |
| RAM | Uses the size qualified by the pre-RAM stage. Emulator profiles may also probe for the emulator's 128 MiB option. After PCI and GPU setup, re-checks that memory still works |
| CPU | Identifies the CPU; enables the x87 FPU and SSE; sets MTRRs (RAM write-back, flash write-protect, everything else uncached); turns on caches |
| Interrupts | Loads an IDT with handlers for all 32 CPU exceptions (prints registers and halts); remaps the two 8259 PICs to vectors `0x20–0x2F`; puts the CPU's local APIC (if present) in virtual-wire mode so PIC interrupts reach the CPU; runs a breakpoint self-test |
| Timers | 8254 PIT at 1 kHz on IRQ0 with `sleep_ms()`; measures the CPU clock from the timestamp counter, whose rate then times every drive wait; reads the date and time from the RTC |
| PCI | Numbers buses behind bridges; sizes and assigns every BAR (memory at `0xE0000000+`, I/O at `0xC000+`); programs the AGP bridge's windows; enables decoding |
| GPU | Finds the NV2A on bus 1 and checks its registers respond |
| Board | Talks to the SMBus controller; reads the system controller's version and which AV cable is plugged in; detects which video encoder is fitted |
| Display | Displays the boot log and uptime on a 640×480, 32-bit framebuffer near the top of RAM. Returns its pages to the allocator once the title supplies a separate display surface. |
| Kernel memory | Allocates zeroed 4 KiB pages. GPU-shared contiguous allocations use the physical RAM alias at `0x80000000`. System allocations use a separate virtual window at `0xD0000000` and can span disjoint physical pages. Maps fixed device and flash ranges with 4 MiB pages on CPUs with PSE. Keeps the null page unmapped. |
| Kernel tasks | Runs the highest-priority ready task and rotates equal-priority tasks on a 10 ms time slice. Tasks have private stacks, floating-point context, timed sleep and blocking waits. Titles can create a suspended thread, reference it by handle, change its base priority, resume it and wait for exit. A kernel call that makes a higher-priority thread ready (resuming it, setting an event it waits on) switches to it before the call returns |
| Drives | The hard disk (master) and DVD drive (slave) share the primary IDE channel and one lock. Hard disk: reads and writes by bus-master DMA, and zero fills as 48-bit WRITE DMA EXT commands of up to 2 MiB from one zeroed page. DVD: reads by DMA, falling back to PIO. Every wait for a drive lasts up to 10 s of real time, timed with the timestamp counter. A read cache serves both drives |
| Kernel sync and heap | Events (manual- and auto-reset), recursive mutexes, counting semaphores, all with timeouts; a 16-byte-aligned heap for small and large blocks; boot-log printing that never interleaves between tasks |

The kernel runs as part of the flash image. After boot it looks for a game disc, reads `default.xbe` from it (XDVDFS) and starts it, with the hard disk available for saves (FATX, read/write).

## Contiguous memory under pressure

The firmware releases a title's initial stack when its launch thread exits, even when worker threads keep playing. Large anonymous virtual allocations can use separate 4 KiB frames. If no aligned physical run fits a contiguous request, the allocator finds the range with the fewest private pages to relocate. It keeps the original virtual addresses and protection flags. Looking up a physical address for DMA, a wait key or a title pins the frame until decommit.

If physical memory is short, the allocator can also reclaim private, cached, writable pages whose entire contents are zero. The page table retains their permissions. A later access restores zeroed backing, including before a physical address is handed to a device. This uses the console's existing RAM and has no disk swap. An exhausted working set with no reclaimable pages can still fail.

Run the host placement test from this directory with `cc -Isrc tests/memory/compact.c -o compact-test` and run the resulting executable. It covers the 45-page, 16 KiB-aligned request seen in NFL Fever 2004 and compares randomized layouts against an exhaustive search.

## Native task APIs

- `mm_alloc_pages(count)` returns a zeroed, page-aligned run or NULL. Pass the original pointer and count to `mm_free_pages()`. Addresses are both virtual and physical in the current identity mapping.
- `sched_create(entry, arg)` queues a kernel task. A task can call `sched_yield()` or `sched_sleep(ms)`. Returning from its entry point ends the task. Tasks share one supervisor address space.
- `kapi_ticks_ms()` returns a wrapping 32-bit monotonic millisecond count. Use unsigned subtraction for elapsed time. `kapi_delay_ms()` sleeps the current task.
- Every wait takes a timeout in milliseconds: `0` checks without waiting, `KAPI_WAIT_FOREVER` never times out. A waiting task is blocked in the scheduler. Don't wait from an interrupt handler.
- **Events:** a zero-initialized `struct kapi_event` is manual-reset: once signaled it releases every waiter until reset. `kapi_event_init(&e, true)` makes an auto-reset event that releases one waiter per signal. Signal and reset are safe from interrupt handlers.
- **Mutexes:** a zero-initialized `struct kapi_mutex` is unlocked. Locks are recursive; only the owner can unlock. Tasks only.
- **Semaphores:** `kapi_semaphore_init(&s, initial, max)`; wait takes one unit; release adds units and fails if that would pass the maximum. Release is safe from interrupt handlers.
- **Heap:** `kapi_alloc`, `kapi_alloc_zeroed` and `kapi_free` (16-byte aligned). Blocks up to 2 KiB come from shared slab pages; larger ones get their own pages.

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

You can also pick `build/bios.bin` as the BIOS in the emulator's settings and leave the MCPX boot ROM path empty. Normal disc boot keeps the framebuffer black until the game draws. Disc errors and game exit messages remain visible.

Coppermine tells the firmware about its own settings through I/O port `0xEA`, which nothing uses on the console. Reading it returns bits 7-6 = `01` when the port is there, bit 0 set when **Fast disc loading** is on, and bit 1 set when the inserted image is an Xbox game with no security data. The firmware reads bit 0 on every disc read, so a change applies at once, and bit 1 when it boots a disc. With bit 1 set the game partition keeps the name `\Device\CdRom0`, because retail titles link `D:` to that name and open it directly, but reports itself as a read-only disk (`FILE_DEVICE_DISK`, `FILE_READ_ONLY_DEVICE`), allows read-only DVD queries on both converted and full images (bit 2 identifies full XGD1), and is also reachable as `\Device\VirtualXdvdfs0`. Writing `0x80` plus a reason to the port tells Coppermine that the game asked for the dashboard; Coppermine pauses the console and asks what to do. Elsewhere (stock QEMU, a real console) the port reads as all ones: the firmware keeps the modelled DVD drive timing and the optical drive, and handles a dashboard request itself. See `src/host-options.h`.

For a quick check on a generic PC model, `make run-qemu` builds with the `qemu-pc` memory profile into `build-qemu/` and boots it in stock QEMU. It checks pre-RAM qualification, CPU setup, interrupts, the timer and the kernel core. Xbox-specific display hardware is unavailable in this test.

## Status lines

Besides the boot log, the firmware writes machine-readable status lines. Coppermine saves them in `logs/firmware.log` and copies the last one into `logs/last-session.json` (see the top-level README, "Logs"):

| Line | When |
|------|------|
| `[fw-status] ok: hardware and kernel started` | Bring-up finished; the scheduler is starting |
| `[fw-status] failed: <reason>` | Boot stopped, e.g. `failed: pre-RAM stage 0x00000017: RAM test failed` |
| `[fw-status] crashed: CPU exception <n> (<name>) at <address>` | The CPU hit a fault |

## Tests

Each folder under `tests/` checks one behaviour that a game depended on. The ones marked nxdk are small Xbox programs: build each with [nxdk](https://github.com/XboxDev/nxdk) (`make NXDK_DIR=/path/to/nxdk` in its folder), boot the `.iso` it makes in Coppermine with this firmware, and read `logs/firmware.log`. The host tests build and run on a PC with `cc`.

| Test | Kind | Checks | Passing output |
|------|------|--------|----------------|
| `thread-start` | nxdk | A new thread of no higher priority waits for its creator (007: Everything or Nothing) | `RACE-TEST rounds=300 ok=300 early=0` |
| `thread-leftovers` | nxdk | A finished thread's stack keeps its contents for a while, as on the console, and is still released when memory runs short (007) | `LEFTOVERS-TEST record intact after 16 allocations`, `LEFTOVERS-TEST pressure: ... (ok)` |
| `level-change` | nxdk | After a large block is freed and a thread started, a block of the same size fits again; zero-byte contiguous requests get memory (007) | `LEVEL-TEST after a new thread, 8 MiB again: ok`, `LEVEL-TEST zero-byte contiguous request: ok` |
| `disc-timing` | nxdk | Disc reads return the right data, and other threads run during them | `DISC-TEST random reads match: ok`, `DISC-TEST other thread ran during reads: ok` |
| `launch-other` | nxdk | A title launches another XBE on the same disc and passes it data | `LAUNCH-TEST second.xbe got the launch data: ok` |
| `dashboard-launch` | nxdk, needs a formatted hard disk; choose **Restart game** in Coppermine's window (press A in other emulators) | A request for the dashboard's network settings ends every thread of the title, doesn't start the `dashupdate.xbe` it names, and after A starts `default.xbe` again with no launch data (Conker: Live & Reloaded) | `DASH-TEST restarted after the dashboard request: ok`, `DASH-TEST no launch data after the restart: ok`, no `dashupdate.xbe ran` |
| `wake-preempt` | nxdk | Resuming or signalling a higher-priority thread runs it at once (Gladius) | `WAKE-TEST resume ok=200/200 event ok=200/200` |
| `cache-extend` | nxdk, needs a formatted hard disk | Closing a file grown by 256 MiB is quick and the new space reads as zeros; disc reads during the fills don't fail (Gladius) | `CACHE-TEST extend=256MiB close=<ms> zeros=ok`, `CACHE-TEST disc reads during fills: <n>, bad 0` |
| `memory/compact.c` | host | Placement of contiguous requests under fragmentation (NFL Fever 2004) | exits 0 (`cc -Isrc tests/memory/compact.c -o compact-test`) |
| `memory/alias.c` | test BIOS | Page tables and thread storage when only remapped frames remain (Shenmue II) | Run `make BUILD=build/alias-test run`. The test prints `ALIAS-TEST passed` and halts before disc access. |
| `dvd-status/direct.c` | i386 Linux | DVD query, missing metadata, XISO, CHECK CONDITION, sense bounds and transport failure | exit code zero |
| `disc-volume/names.c` | host | Which names reach the game partition with and without security data, the device type each reports, and which launch paths stay on the disc | prints `disc-volume: ok` (`cc -Isrc tests/disc-volume/names.c src/disc-volume.c -o names`) |
| `fatx/zero-range.c` | host | FATX zero fills, with and without the fast zero-write path | exits 0 (`cc tests/fatx/zero-range.c src/fatx.c -o zero-range`) |

To test with a slow disc drive, add `throttling.bps-read=65536` to the disc's `-drive` options: every read then takes about two seconds, and all reads must still complete.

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
[fw-status] ok: hardware and kernel started
  ATAPI DVD: ... blocks (read-only PIO)
  XDVDFS PASS: opened /default.xbe (... bytes)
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

## Kernel exports not implemented yet

Every export in `tools/xboxkrnl.exe.def` (the nxdk list of kernel ordinals, calling conventions and argument sizes, CC0) has a fallback, so a game that imports something the firmware does not implement yet still loads instead of stopping with "unresolved kernel imports". `tools/gen-kernel-stubs.py` generates the fallbacks (`src/xbox-kernel-stubs.asm`, `src/xbox-kernel-table.c`); rerun it with nxdk's `xboxkrnl.h` to refresh return types.

- A fallback function pops the right number of argument bytes for its calling convention and returns `STATUS_NOT_IMPLEMENTED` for `NTSTATUS` exports, zero for everything else. Exports that never return (`KeBugCheck`, `HalReturnToFirmware`) stop the calling thread instead.
- A fallback for data is 512 zeroed bytes.
- When a game loads, the firmware log lists each fallback it imports (`XBE: not implemented yet, using a fallback: #N Name`), and the first call to each one (then every power-of-two call) is logged with the caller's address. That list is the to-do list for the game.
- Only an ordinal no kernel has stops the load.

To implement an export, add its case to the matching `xbox_*_export()` switch; the fallback is then no longer used.

## Memory map

| Address | Contents |
|---------|----------|
| `0x00000000`, `0x00001000` and every power of two up to the profile size | Pre-RAM test markers; cleared before handoff |
| `0x00010000–0x000FFFFF` | Permanently reserved low portion of the standard XBE range |
| `0x03E40000` | Firmware data and BSS, followed by a page-aligned 64 KiB boot stack. The linker computes the stack top from the build |
| `0x00100000` to the GPU reservation | Page tables, firmware and allocatable 4 KiB pages. RAM permissions remain per page. MMIO and flash use 4 MiB pages on CPUs with PSE |
| `0x01000000` | Alternate XBE base. Only a title loaded here reserves its image pages, for the duration of its run |
| top `0x140000` bytes of RAM at boot (`0x03EC0000` with 64 MiB) | Boot display and GPU instance memory. When the title switches to its own scanout, the allocator can reuse the display pages. GPU instance memory stays reserved |
| `0x80000000` + RAM size | All RAM again, as on the console. Contiguous memory (`MmAllocateContiguousMemory[Ex]`, `MmClaimGpuInstanceMemory`) is handed out here, and every memory call accepts either address |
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
- **Interrupts.** The firmware's own drivers poll: the drives run with interrupts off (nIEN). Device interrupts reach a title when it connects them: the firmware then programs the MCPX routing (USB 1 and 9, network 4, APU 5, AC97 6, IDE 14, GPU 3 via PIRQ C) and calls the title's handler.
- The RAM probe stops at 128 MiB.

## Clean-room rules

Everything in this folder must be written from public documentation or from behaviour observed on real hardware. **Never** work from:

- disassembly or dumps of Microsoft's BIOS, kernel, MCPX ROM or dashboard,
- leaked Microsoft SDK/XDK source or headers,
- code copied from projects that were built that way.

If someone reverse-engineers Microsoft code to learn how something works, they write a plain-language behaviour spec and hand that over. They don't write code here.

Existing emulator code in this repository (`hw/xbox/`) may be read to learn what the *emulated hardware* does, since that describes hardware, not Microsoft's software.

### Cxbx-Reloaded (GPL v2)

Cxbx-Reloaded's kernel was built by reverse engineering, and its provenance can't be checked, so it is a pointer, never a source:

- **Allowed:** numeric constants and structure layouts (with attribution), and using it to find *which* behaviour a kernel function needs, for example a status code, an edge case or the memory layout a game expects.
- **Required:** every behaviour taken from such a pointer is written from a public source that confirms it (Microsoft's public WDK/NT documentation, nxdk headers, xboxdevwiki, ReactOS, or behaviour observed in this emulator), and the source log names that public source.
- **Never:** copying or paraphrasing its code, or using its library signature databases (OOVPA). Those are byte patterns taken from Microsoft's libraries.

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
| `src/kernel-image.c`, `src/mm.c` | Guest kernel PE at `0x80010000`, its live data and ordinal exports, and separate backing for the low XBE | [XboxDevWiki kernel image](https://xboxdevwiki.net/Kernel), [PE/COFF format](https://learn.microsoft.com/en-us/windows/win32/debug/pe-format) and [nxdk export definitions](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.exe.def) |
| `src/sched.c`, `src/isr.asm` | Task state and interrupt-driven context switches | Intel SDM Vol. 2 (IRET, FXSAVE/FXRSTOR, FNSAVE/FRSTOR); Vol. 3, Interrupt and Exception Handling |
| `src/sched.c`, `src/xbox-calltrace.c` | A kernel call that readies a thread of higher priority than its caller (a resumed thread, a set event) switches to it before returning to the title, unless the caller has preemption off; equal priorities keep round-robin order | [Scheduling priorities](https://learn.microsoft.com/en-us/windows/win32/procthread/scheduling-priorities) and [Context switches](https://learn.microsoft.com/en-us/windows/win32/procthread/context-switches) (a thread that becomes ready at a higher priority preempts the running one); behaviour observed in Gladius, whose low-priority thread resumes a high-priority worker and suspends it straight after (`tests/wake-preempt`) |
| `src/sched.c`, `src/xbox-thread.c` | A new title thread of no higher priority waits until its creator waits or uses up its quantum (round-robin among equal priorities; only a higher priority preempts) | [Scheduling priorities](https://learn.microsoft.com/en-us/windows/win32/procthread/scheduling-priorities); behaviour observed in 007: Everything or Nothing, whose new movie thread read its own handle before the creator stored it (`tests/thread-start`) |
| `src/sched.c`, `src/xbox-thread.c`, `src/xbox-calltrace.c` | Suspend and resume title threads with a count, allowing in-flight firmware calls to finish before parking | [nxdk kernel ABI](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.h) and [NTSTATUS values](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-erref/596a1078-e883-4972-9bbc-49e60bebca55) |
| `src/xbox-memory.c` | MmAllocateContiguousMemoryEx rounds requests up to whole pages, and a zero-byte request gets one page rather than NULL | [Allocating System-Space Memory](https://learn.microsoft.com/en-us/windows-hardware/drivers/kernel/allocating-system-space-memory) (rounded up to a full page); behaviour observed in 007: Everything or Nothing, whose movie player asks for 0 bytes for its menu movies and, refused, drains the game's own memory pool until loading its text fails |
| `src/xbox-system.c`, `src/storage.c` | XeImageFileName is the running executable's device path (`\Device\CdRom0\default.xbe`); a quick reboot may launch any executable on the same disc (`\Device\CdRom0;file.xbe` or `\??\D:;file.xbe`) with the launch page kept | [xboxdevwiki Kernel exports](https://xboxdevwiki.net/Kernel), nxdk `nxGetCurrentXbeNtPath` and `XLaunchXBEEx` (launch page path in directory;file form); behaviour observed in 007: Everything or Nothing, whose disc carries `driving.xbe` for its driving missions (`tests/launch-other`) |
| `src/xbox-system.c`, `src/storage.c`, `src/pad.c`, `src/main.c` | A quick reboot to the dashboard (launch type `LDT_LAUNCH_DASHBOARD`, its reason in the first LaunchData word) ends every thread of the title and starts nothing, whichever dashboard the title named. Coppermine has no dashboard; with no `xboxdash.xbe` on C:, Conker named its disc's `dashupdate.xbe`. The boot screen names the page asked for, and after a fresh press of A (released, then pressed) the disc's `default.xbe` starts again with no launch data, as after a cold boot. Routine 3 is the kernel-debugger reboot | [nxdk kernel ABI](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.h) (`LAUNCH_DATA_PAGE`, `LDT_LAUNCH_DASHBOARD`, `LDT_LAUNCH_DASHBOARD_REASON_*`, `FIRMWARE_REENTRY`), nxdk `XLaunchXBEEx` (dashboard launches with the reason in LaunchData); behaviour observed in Conker: Live & Reloaded choosing Xbox Live with no network connection (`tests/dashboard-launch`) |
| `src/disc-volume.c`, `src/host-options.c`, `src/xbox-disc-io.c`, `src/xbox-io.c` | An image without security data stays `\Device\CdRom0` (retail titles link `D:` to that name and open it at start-up), with `\Device\VirtualXdvdfs0` as an alias; `NtQueryVolumeInformationFile` class 4 reports `FILE_DEVICE_DISK` (7) and `FILE_READ_ONLY_DEVICE` (2), and both converted and full images forward read-only drive queries to ATAPI. No authentication state or security data is made up; a drive reply passes through unchanged | [FILE_FS_DEVICE_INFORMATION](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntddk/ns-ntddk-_file_fs_device_information) and device types (Microsoft public documentation); [nxdk kernel ABI](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.h) (`XeImageFileName`, `IoCreateSymbolicLink`); [XboxDevWiki XDVDFS](https://xboxdevwiki.net/XDVDFS) |
| `src/xbox-disc-io.c` | Synchronous disc reads wait for a modelled DVD drive (seek of 20-150 ms by head distance, about 5 MB/s transfer, one request at a time) and other threads run meanwhile; overlapped reads return at once. With Coppermine's Fast disc loading setting (on by default, reported at emulator-only I/O port `0xEA`: bits 7-6 = 01, bit 0 = fast) every read costs 1 ms instead, still sleeping so other threads run; an empty port keeps the modelled timing | [Synchronous and Asynchronous I/O](https://learn.microsoft.com/en-us/windows/win32/fileio/synchronous-and-asynchronous-i-o) (a synchronous caller waits for the device); [AnandTech, Xbox DVD drive](https://www.anandtech.com/show/853/9) (2X inner to 5X outer, 1X = 1250 KB/s); [Tom's Hardware](https://www.tomshardware.com/reviews/xbox,421-9.html) (5X CAV); Samsung SD-616 and SD-604 specifications (100-115 ms DVD access); behaviour observed in 007: Everything or Nothing, which opens its text archive twice at a level start and needs the first copy released during the drive's seek (`tests/disc-timing`) |
| `src/mm.c` | The firmware's own pages take the smallest free gap that fits (above 16 MiB first), so they don't split the large runs titles ask for | Best fit, a standard allocator policy; behaviour observed in 007: Everything or Nothing, which frees its level, starts a thread and asks for 12.8 MiB contiguous (`tests/level-change`) |
| `src/mm.c`, `src/xbox-thread.c`, `src/xbe-tls.c` | Stacks and TLS of exited title threads are held back before reuse (up to 2 MiB, oldest released first, all released when an allocation needs them) | Behaviour observed in 007: Everything or Nothing, which follows a record on its first movie thread's stack when it starts the next one (`tests/thread-leftovers`) |
| `src/xbe-tls.c`, `src/xbox-ke.c` | KTHREAD.TlsData dword directly before the 16-byte-aligned TLS data; KeGetCurrentThread (FS:[0x28]) and KeGetCurrentIrql (FS:[0x24]) | [nxdk kernel ABI](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.h) (KPCR, KPRCB, KTHREAD) and [nxdk WinapiThreadStartup](https://github.com/XboxDev/nxdk/blob/master/lib/winapi/thread.c) |
| `src/xbox-system.c` | ExQueryNonVolatileSetting XC_MAX_OS (0xFF) returns the 96-byte user section at 0x60. XC_MAX_ALL (0xFFFF) returns the whole EEPROM | [nxdk kernel ABI](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.h) (`XC_MAX_ALL`) and [nxdk rand_s](https://github.com/XboxDev/nxdk/blob/master/lib/xboxrt/libc_extensions/stdlib_ext_.c) |
| `src/kapi.c` | Native timing, events, mutexes, semaphores | Original (general operating-systems practice; not modelled on any Microsoft API) |
| `src/xbox-sync.c`, `src/xbox-thread.c` | Semaphore creation, release, query, handle lifetime and single or multiple waits | [nxdk kernel ABI](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.h), [nxdk status codes](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/ntstatus.h) and [dispatcher waits](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-kewaitformultipleobjects) |
| `src/kheap.c` | Kernel heap (size-class slabs plus page runs) | Original |
| `src/io.h` | Port I/O helpers | Intel SDM Vol. 2 (IN/OUT) |
| `src/ata.c` | Primary ATA drive identification and PIO reads | [T13 ATA/ATAPI-6](https://pdos.csail.mit.edu/6.828/2005/readings/hardware/ATA-d1410r3a.pdf), ATA8-ACS, PCI IDE Controller Specification and the emulated MCPX IDE in `hw/ide/piix.c` |
| `src/ata.c`, `src/fatx.c`, `src/xbox-hdd-io.c` | Zero fills (space a resize added, written when the last handle closes) go out as WRITE DMA EXT commands of up to 2 MiB whose descriptors all point at one zeroed page, when IDENTIFY DEVICE words 83 and 86 report the 48-bit address feature set supported and enabled; otherwise as before. FATX runs them across adjacent clusters | [T13 ATA/ATAPI-6](https://pdos.csail.mit.edu/6.828/2005/readings/hardware/ATA-d1410r3a.pdf) (WRITE DMA EXT, 48-bit register order, IDENTIFY words 83/86), PCI IDE Bus Master (descriptor table); found with Gladius, which recreates a cache file on Z: hundreds of MiB long at every launch (`tests/cache-extend`) |
| `src/ata.c`, `src/timer.c` | Every wait for the drives (status, DMA, packet) lasts up to 10 s of real time, measured with the time-stamp counter at the rate `timer_measure_cpu_mhz` finds against the PIT at boot, so it is the same on any host speed and with interrupts off; the timer's ticks if there is no TSC. A DVD DMA failure logs how long it waited | Intel SDM (RDTSC); behaviour observed in the emulator: on a fast Windows host 8 million status polls passed in under a second, so a disc read that the host took about a second to serve failed ("ATA timeout, status 41"), and Gladius showed its dirty-disc screen. Reproduced with a read-throttled drive (`throttling.bps-read`): 2 s reads failed before, all pass after |
| `src/pad.c` | Polled MCPX OHCI host and one Xbox XID controller | OHCI 1.0a, USB 2.0 chapters 9 and 11, [XboxDevWiki USB](https://xboxdevwiki.net/USB) and [Xbox input devices](https://xboxdevwiki.net/Xbox_Input_Devices) |
| `src/fatx.c`, `src/storage.c` | Read-only FATX and stock system partition layout | [XboxDevWiki FATX](https://xboxdevwiki.net/FATX), [Hard Drive](https://xboxdevwiki.net/Hard_Drive), [FATX field observations](https://aerosoul94.github.io/blog/2020/02/25/fatx-reading-and-recovery.html) and [Free60 FATX geometry](https://free60.org/System-Software/Systems/FATX/) |
| `src/xbe.c` | Load and start an XBE | [XboxDevWiki XBE](https://xboxdevwiki.net/XBE), [kernel export ordinals](https://xboxdevwiki.net/Kernel) and the FATX sources above |
| `src/xdvdfs.c`, `src/xbox-disc-io.c`, `src/xbox-system.c` | Disc directory lookup and file errors returned to titles | [XDVDFS directory entries](https://multimedia.cx/xdvdfs.html), [nxdk kernel ABI](https://github.com/XboxDev/nxdk/blob/master/lib/xboxkrnl/xboxkrnl.h), [NTSTATUS values](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-erref/596a1078-e883-4972-9bbc-49e60bebca55) and [Win32 error conversion](https://learn.microsoft.com/en-us/windows/win32/api/winternl/nf-winternl-rtlntstatustodoserror) |
| `src/xbox-disc-io.c` | Treat an empty directory search mask as an unfiltered scan on DVD and hard disk | [FindFirstFile wildcard searches](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-findfirstfilea) and the zero-length mask observed in KOTOR on Coppermine |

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
5. Drivers: IDE hard drive (read/write, DMA) and FATX ✔; DVD drive (DMA) and XDVDFS ✔; device interrupts routed to titles' own drivers (USB, audio, network, GPU) ✔. The firmware's own drivers still poll.
6. XBE loader: the standard load address, retail TLS and the kernel exports retail titles use ✔. Additional Xbox kernel exports remain open.
7. A minimal dashboard

### Optional XGD1 optical presentation test

Start Coppermine with the environment variable `COPPERMINE_XGD1_DVD=1`
for this process only. On Windows, put `scripts/Test-XGD1-DVD.cmd` beside
`coppermine.exe` and launch the script. Close Coppermine first. Open the
full image and restart the emulated console. Look for `presentation=optical`
in firmware.log. Launch the executable normally to compare with
`presentation=disk`.

This affects only full XGD1 images without an SS companion. The firmware
reports a removable read-only CD-ROM device instead of a read-only disk.
Both expose the same game partition, 2048-byte sectors, and read-only
drive queries. Authentication status is unchanged. XISOs and images with
security data retain their usual presentation.

### Disk-mode no-media test

Build with `make DISK_NO_MEDIA=1` in firmware/ to create
`build-disk-no-media/bios.bin`. This diagnostic firmware gives virtual
disk volumes a forced no-media response to direct SCSI requests. Normal
filesystem reads and optical mode are unchanged. Use the normal
Coppermine executable without the optical launcher. The startup log
identifies the disk-mode test. Build without the option for standard
firmware.

### Standard optical mode pages and tracing

Normal firmware supports MODE SENSE (10) for read-error recovery,
audio control, capabilities, and the aggregate of these standard pages.
The optical device uses the default loaded medium code, 70h for an
empty closed tray, and 71h for an open tray. No block descriptors are
returned. The mode data length describes the untruncated response.

MODE SELECT (10) supports a single PIO parameter list with PF set,
SP clear, no block descriptors and unchanged standard pages. It does
not save settings, change partitions, or accept vendor pages. The
optional DISK_NO_MEDIA build retains its no-passthrough behavior.

In firmware.log each readable direct request records a sequence number,
original CDB (12 packet bytes if the length is omitted), direction,
caller buffer length, allocation or parameter length where applicable,
actual transfer, SCSI and kernel status, and sense key/ASC/ASCQ.
A short or inaccessible header is identified without reading its CDB.

Supplied PFI takes precedence. For DVD-sized images above DVD-5 capacity
through 4,173,824 blocks, the fallback models two opposite-track layers
using the full file size and a balanced, ECC-aligned layer break. This
is an estimate. Logical reads and capacity remain partition-relative.

Run tests/dvd-status/pages.c and tests/dvd-status/direct.c per their
file headers. Repeat the direct test with -DDISK_NO_MEDIA=1.

### Diagnosing an early dashboard request

Check the host's `[DVD-STATE]` line for the partition offset, media
presence and companion availability. In firmware.log follow the volume
handle from `[disc] volume open` to close. Match the ATAPI result with
the SCSI sequence, IOCTL completion and both guest-copy checks. For a
28-byte status page without control data the log includes the response
header and status fields. A nonzero tail is omitted.

The quick reboot trace records the return address saved on entry to
HalReturnToFirmware, launch page, dashboard reason and recent kernel
calls. The last disc detail identifies an observation. It does not
identify which condition made the title exit. Successful transport and
copy checks alone cannot establish that the title accepted the medium.

For a known call site and return address, the emulator's optional
`-d cpu,nochain` with a narrow `-dfilter` and a separate `-D` file can
record the guest registers at translation block boundaries. Use
`-accel tcg,one-insn-per-tb=on` for exact instruction boundaries.
This is slow and can change timing. Compare EAX on return at the same
stack depth, keeping it separate from the kernel's IOCTL status.
