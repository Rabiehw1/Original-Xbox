# Original-Xbox clean-room firmware

A from-scratch replacement for the original Xbox flash BIOS. The long-term goal is a BIOS and kernel that can boot games with no Microsoft code, so users don't need to dump anything from their own console.

## Status: milestone 1 — boot stub

The current image proves our own code can take over from reset with **no MCPX boot ROM**. It:

1. starts at the x86 reset vector (`0xFFFFFFF0`, the last 16 bytes of flash),
2. switches from 16-bit real mode to 32-bit protected mode with a flat GDT,
3. sets up a stack, copies `.data` to RAM and clears `.bss`,
4. enables COM1 on the Super I/O chip and prints a banner,
5. probes how much RAM responds and lists PCI devices on buses 0–1,
6. halts.

It does **not** load a kernel or run games yet.

## Building

Needs `clang`, `nasm`, GNU `ld` and `objcopy`.

```sh
cd firmware
make            # -> build/bios.bin (256 KiB)
```

## Running

In this fork's emulator (after building it with `./build.sh` at the repo root):

```sh
make run
```

That boots with an empty `bootrom` setting, so the MCPX ROM is skipped, and adds the `lpc47m157` Super I/O device so COM1 output appears in your terminal.

You can also load `build/bios.bin` as the BIOS in the emulator's settings and leave the MCPX boot ROM path empty. Serial output is only visible when the emulator is started with `-device lpc47m157 -serial stdio`.

For a quick check of the reset path on a generic PC model:

```sh
make run-qemu   # stock qemu-system-i386, output via debug port 0xE9
```

## Layout

| Address               | Contents                                        |
|-----------------------|-------------------------------------------------|
| `0xFFFC0000`          | `.text` + `.rodata` (32-bit code), then `.data` load image |
| `0xFFFFFE00`          | 16-bit entry code and GDT                       |
| `0xFFFFFFF0`          | Reset vector (`jmp entry16`)                    |
| `0x00010000` (RAM)    | `.data` and `.bss`                              |
| `0x00090000` (RAM)    | Top of stack                                    |

The flash is mirrored across `0xFF000000–0xFFFFFFFF`, so a 256 KiB image ends at `0xFFFFFFFF`.

## Known limits

- **Real hardware:** this does not yet initialise the memory controller, so it will only work in the emulator, where RAM is usable from reset. Hardware init is a later milestone.
- **Retail consoles** have no Super I/O chip, so there is no serial output there.
- The RAM probe stops at 128 MiB.
- The GPU (NV2A) sits on bus 1 behind the AGP bridge at `00:1e.0`. It won't show in the PCI list until the firmware programs the bridge's bus numbers (milestone 2).

## Tested output (fork's emulator, no MCPX ROM, 64 MiB)

```
Original-Xbox firmware 0.1.0
Hello from clean-room code: reset vector -> protected mode -> C

RAM: 64 MiB responding

PCI devices:
  00:00.0  10de:02a5  class 0600 (bridge)
  00:00.3  1b36:0005  class 00ff (other)
  00:01.0  10de:01b2  class 0601 (bridge)
  00:01.1  10de:01b4  class 0c05 (serial bus)
  00:02.0  10de:01c2  class 0c03 (serial bus)
  00:03.0  10de:01c2  class 0c03 (serial bus)
  00:04.0  10de:01c3  class 0200 (network)
  00:05.0  10de:01b0  class 0401 (multimedia)
  00:06.0  10de:01b1  class 0401 (multimedia)
  00:09.0  10de:01bc  class 0101 (storage)
  00:1e.0  10de:01b7  class 0604 (bridge)
11 device function(s) found

Boot stub finished. Halting.
```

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
| `src/entry.asm` | Reset vector, real → protected mode, C runtime setup | Intel SDM Vol. 3, "Processor Management and Initialization" (reset state, switching to protected mode); Intel SDM Vol. 3 segment descriptor format |
| `linker.ld` | Flash/RAM layout | x86 reset state (Intel SDM); flash mapping as emulated in `hw/xbox/xbox.c` |
| `src/console.c` | Super I/O COM1 setup, 16550 UART, debug port, `kprintf` | SMSC LPC47M15x datasheet (configuration ports, logical device 4); National Semiconductor PC16550D datasheet; QEMU `isa-debugcon` docs (port 0xE9) |
| `src/pci.c` | PCI config access and bus scan | PCI Local Bus Specification 2.x (configuration mechanism #1, header layout, class codes) |
| `src/main.c` | Banner, RAM probe, PCI listing | Original |
| `src/io.h` | Port I/O helpers | Intel SDM Vol. 2 (IN/OUT) |

## Roadmap

1. ~~Boot stub: reset → C, serial output~~ ✔
2. Hardware init: memory controller, CPU caches/MTRRs, interrupt controller, timer
3. Kernel core: memory manager, threads and scheduler, interrupts, synchronisation
4. Drivers: IDE (hard drive and DVD), FATX filesystem, SMBus/SMC, USB, video and audio setup
5. XBE loader and the kernel's exported functions
6. A minimal dashboard
