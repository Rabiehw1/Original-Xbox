# SPDX-License-Identifier: GPL-2.0-or-later
#
# Builds build/bios.bin, a 256 KiB flash image for the original Xbox.
#
#   make            build the image
#   make run        boot it in the fork's emulator (needs ../dist/xemu or xemu.exe)
#   make run-qemu   boot it in stock QEMU as a quick smoke test
#   make clean

ifeq ($(origin CC),default)
CC      := clang
endif
NASM    ?= nasm
# LLVM's linker and objcopy handle ELF on every host, including Windows
# (MSYS2), where GNU ld only targets Windows executables.
LD      := ld.lld
OBJCOPY := llvm-objcopy

BUILD   := build
TARGET  := $(BUILD)/bios.bin
ELF     := $(BUILD)/bios.elf

CFLAGS  := --target=i686-unknown-none-elf -march=pentium3 -m32 \
           -ffreestanding -fno-pic -fno-stack-protector -fno-builtin \
           -mgeneral-regs-only -mno-red-zone -Os -std=c11 \
           -Wall -Wextra -Werror
LDFLAGS := -m elf_i386 -nostdlib -T linker.ld

C_SRCS  := $(wildcard src/*.c)
ASM_SRCS:= $(wildcard src/*.asm)
OBJS    := $(patsubst src/%.c,$(BUILD)/%.o,$(C_SRCS)) \
           $(patsubst src/%.asm,$(BUILD)/%.o,$(ASM_SRCS))

ifeq ($(OS),Windows_NT)
EMU     ?= ../dist/xemu.exe
# xemu.exe is a native Windows program: give it C:/... paths, not /c/...
hostpath = $(shell cygpath -m '$(abspath $(1))')
else
EMU     ?= ../dist/xemu
hostpath = $(abspath $(1))
endif

.PHONY: all clean run run-qemu

all: $(TARGET)

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/%.c src/*.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: src/%.asm | $(BUILD)
	$(NASM) -f elf32 $< -o $@

$(ELF): $(OBJS) linker.ld
	$(LD) $(LDFLAGS) $(OBJS) -o $@

$(TARGET): $(ELF)
	$(OBJCOPY) -O binary --gap-fill=0xFF \
		-j .text -j .data -j .entry16 -j .reset $< $@
	@size=$$(wc -c < $@ | tr -d ' '); \
	if [ $$size -ne 262144 ]; then \
		echo "error: $@ is $$size bytes, expected 262144"; rm -f $@; exit 1; \
	fi
	@echo "Built $@ (256 KiB)"

# Boot in the fork's emulator with no MCPX boot ROM. The emulator takes its
# BIOS path from a settings file, so we write a throwaway one into build/
# (your normal settings are left alone). The Super I/O chip is added so COM1
# output appears on this terminal.
$(BUILD)/xemu.toml: | $(BUILD)
	printf '%s\n' \
		'[general]' \
		'show_welcome = false' \
		'' \
		'[sys.files]' \
		"bootrom_path = ''" \
		"flashrom_path = '$(call hostpath,$(TARGET))'" \
		"eeprom_path = '$(call hostpath,$(BUILD))/eeprom.bin'" \
		> $@

run: $(TARGET) $(BUILD)/xemu.toml
	$(EMU) -config_path $(call hostpath,$(BUILD))/xemu.toml \
		-device lpc47m157 -serial stdio

# Generic PC smoke test: checks the reset path and the 0xE9 debug port only.
run-qemu: $(TARGET)
	qemu-system-i386 -bios $(TARGET) -debugcon stdio -display none \
		-no-reboot

clean:
	rm -rf $(BUILD)
