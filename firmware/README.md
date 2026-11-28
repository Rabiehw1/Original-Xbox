# Original-Xbox clean-room firmware

A from-scratch replacement for the original Xbox flash BIOS. The long-term goal is a BIOS and kernel that can boot games with no Microsoft code, so users don't need to dump anything from their own console.

## Status: milestone 3 — video

The image boots with **no MCPX boot ROM**, brings up the core hardware and draws its own boot screen:

![Boot screen in the fork's emulator](docs/boot-screen.png)

| Step | What it does |
|------|--------------|
| Boot | Reset vector at `0xFFFFFFF0` → 16-bit entry → flat GDT → 32-bit protected mode → C |
| Console | Enables COM1 on the Super I/O chip; mirrors output to debug port `0xE9`; keeps a log for the screen |
| RAM | Finds how much RAM responds (64 or 128 MiB) |
| CPU | Identifies the CPU; enables the x87 FPU and SSE; sets MTRRs (RAM write-back, flash write-protect, everything else uncached); turns on caches |
| Interrupts | Loads an IDT with handlers for all 32 CPU exceptions (prints registers and halts); remaps the two 8259 PICs to vectors `0x20–0x2F`; puts the CPU's local APIC (if present) in virtual-wire mode so PIC interrupts reach the CPU; runs a breakpoint self-test |
| Timers | 8254 PIT at 1 kHz on IRQ0 with `sleep_ms()`; measures the CPU clock from the timestamp counter; reads the date and time from the RTC |
| PCI | Numbers buses behind bridges; sizes and assigns every BAR (memory at `0xE0000000+`, I/O at `0xC000+`); programs the AGP bridge's windows; enables decoding |
| GPU | Finds the NV2A on bus 1 and checks its registers respond |
| Board | Talks to the SMBus controller; reads the system controller's version and which AV cable is plugged in; detects which video encoder is fitted |
| Display | Programs the GPU's display controller for 640×480, 32 bits per pixel, scanning out from a framebuffer in the top 4 MiB of RAM; draws a header, a colour test strip and a scrolling text console that replays the boot log; keeps a live uptime clock |

It does **not** load a kernel or run games yet.

## Building

Needs `clang`, LLVM's `ld.lld` and `llvm-objcopy`, `nasm` and `make`. LLVM's linker is used because it builds this ELF image on any host; on Windows, GNU `ld` only produces Windows executables.

```sh
cd firmware
make            # -> build/bios.bin (256 KiB)
```

- **Linux:** install `clang`, `lld`, `llvm`, `nasm` and `make` from your package manager.
- **Windows:** in the same MSYS2 environment you build the emulator in, install the clang, lld, LLVM tools, nasm and make packages for that environment. *The firmware build hasn't been tried on Windows yet.*

Python 3 is only needed to regenerate the font (see below).

## Running

In this fork's emulator, after building it with `./build.sh` at the repo root:

```sh
make run
```

That writes a throwaway settings file into `build/` (your normal settings are untouched) with the MCPX boot ROM left empty, and adds the `lpc47m157` Super I/O device so COM1 output appears in your terminal. It looks for `../dist/xemu.exe` on Windows and `../dist/xemu` elsewhere; override with `make run EMU=/path/to/xemu`.

You can also pick `build/bios.bin` as the BIOS in the emulator's settings and leave the MCPX boot ROM path empty. The boot screen appears in the emulator window either way.

For a quick check on a generic PC model (`make run-qemu`), only the boot, CPU, interrupt and timer steps are meaningful; the Xbox-specific steps report that their hardware is missing and are skipped. It's a useful second opinion: it caught a missing local-APIC setup that the Xbox emulator didn't.

## Tested output

Fork's emulator, no MCPX ROM, 64 MiB (serial log, abridged):

```
Original-Xbox firmware 0.3.0

[    0 ms] RAM
  64 MiB responding
[    0 ms] CPU
  GenuineIntel family 6 model 8 stepping 10
  FPU on, SSE on, MTRRs set (RAM write-back, flash write-protect), caches on
[    0 ms] Interrupts
  IDT loaded, PICs remapped to vectors 20-2f
  local APIC: virtual-wire mode
  #BP breakpoint at ... handled, resuming
[    0 ms] Timers
  PIT at 1000 Hz: slept 250 ms, counted 250 ticks
  ...
[  362 ms] GPU
  NV2A at 01:00.0, registers e1000000, framebuffer e4000000
  chip ID register = 02a000a3
[  364 ms] Board
  system controller: version P01
  AV cable: HDTV (component) (01)
  video encoder: Conexant CX25871 at SMBus 45
[  365 ms] Display
  640x480, 32 bpp, framebuffer at 03c00000

[  422 ms] Bring-up finished. Idling.
```

The CPU clock figure reflects the emulator and its host, not a real console.

## Memory map

| Address | Contents |
|---------|----------|
| `0x00010000` | `.data`, `.bss` (including the IDT and the 8 KiB boot log) |
| `0x00090000` | Top of stack |
| top 4 MiB of RAM (`0x03C00000` with 64 MiB) | Framebuffer, 640×480×4 bytes. Later stages must treat it as reserved |
| `0xE0000000–0xFDFFFFFF` | PCI memory BARs (assigned at boot) |
| `0xFF000000–0xFFFFFFFF` | Flash, mirrored; a 256 KiB image ends at `0xFFFFFFFF` |
| `0xFFFC0000` | `.text`, `.rodata`, then the `.data` load image |
| `0xFFFFFE00` | 16-bit entry code and GDT |
| `0xFFFFFFF0` | Reset vector |

## Known limits

- **Real hardware: memory controller.** The firmware doesn't initialise the NV2A's memory controller, so it only works where RAM is usable from reset, as in the emulator. NVIDIA never published documentation for it; the community descriptions come from reverse-engineering Microsoft's init tables. Under the clean-room rules below, that needs a spec written by someone else, or measurements from real hardware, before code can be written.
- **Real hardware: picture on a TV.** The display controller is programmed with standard VGA 640×480 timings, but the pixel clock (the GPU's video PLL) and the video encoder are not set up yet. The emulator shows the framebuffer without them; a real console needs both, and they have to be checked on real hardware. The CX25871's register set is in Conexant's public datasheet; the other two encoders still need sources.
- **Real hardware: framebuffer caching.** The CPU draws through its write-back cache and flushes with `WBINVD` after each line. A write-combining mapping would be faster; that comes with the memory manager.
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
| `src/entry.asm` | Reset vector, real → protected mode, C runtime setup | Intel SDM Vol. 3, "Processor Management and Initialization"; segment descriptor format |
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
| `src/io.h` | Port I/O helpers | Intel SDM Vol. 2 (IN/OUT) |

The fork's emulator was read to confirm which standard parts it emulates and how the display path works (`hw/display/vga.c` for which VGA registers drive scan-out): 8259 PICs and 8254 PIT (`hw/xbox/xbox.c`), the PCI-to-PCI bridge for the GPU (`hw/xbox/xbox_pci.c`) and the GPU's BARs (`hw/xbox/nv2a/nv2a.c`).

## Third-party code

`src/font_spleen.c` is generated from the 8×16 Spleen font, Copyright (c) 2018-2024 Frederic Cambus, under the BSD 2-Clause licence. The full notice is at the top of that file and must stay there. To regenerate it:

```sh
python3 tools/psf2c.py /path/to/spleen-8x16.psfu.gz src/font_spleen.c "<licence text>"
```

Spleen is at https://github.com/fcambus/spleen; on Debian and Ubuntu the `fonts-spleen` package installs `spleen-8x16.psfu.gz` under `/usr/share/consolefonts/`.

## Roadmap

1. ~~Boot stub: reset → C, serial output~~ ✔
2. ~~Core hardware: CPU setup, interrupts, timers, PCI, GPU detection~~ ✔ (emulator; real-hardware memory init still open)
3. ~~Video: framebuffer, boot screen, text console~~ ✔ (emulator; pixel clock and encoder for real TVs still open)
4. Kernel core: paging, memory manager, threads and scheduler, synchronisation
5. Drivers: IDE (hard drive and DVD), FATX filesystem, SMBus/SMC, USB controllers, interrupt routing
6. XBE loader and the kernel's exported functions
7. A minimal dashboard
