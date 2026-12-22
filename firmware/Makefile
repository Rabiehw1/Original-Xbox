# SPDX-License-Identifier: GPL-2.0-or-later
#
# Builds build/bios.bin, a 256 KiB flash image for the original Xbox.
#
#   make            build the image
#   make run        boot it in Coppermine (needs ../dist/coppermine or coppermine.exe)
#   make run-qemu   boot it in stock QEMU as a quick smoke test
#   make clean

ifeq ($(origin CC),default)
CC      := clang
endif
NASM    ?= nasm
PYTHON  ?= python3
QEMU_IMG ?= qemu-img
# LLVM's linker and objcopy handle ELF on every host, including Windows
# (MSYS2), where GNU ld only targets Windows executables.
LD      := ld.lld
OBJCOPY := llvm-objcopy

# Isolate diagnostic binaries from the normal firmware build.
ifeq ($(DISK_NO_MEDIA),1)
BUILD   := build-disk-no-media
else
BUILD   := build
endif
TARGET  := $(BUILD)/bios.bin
ELF     := $(BUILD)/bios.elf

CFLAGS   = -DMEMPROFILE_ID='"$(MEMPROFILE)"' \
           -DMEMPROFILE_EMULATOR=$(if $(filter emulator,$(MEMPROFILE)),1,0) \
           $(if $(filter emulator qemu-pc,$(MEMPROFILE)),-DMEM_ALLOW_RAM_PROBE=1,) \
           --target=i686-unknown-none-elf -march=pentium3 -m32 \
           -ffreestanding -fno-pic -fno-stack-protector -fno-builtin \
           -mgeneral-regs-only -mno-red-zone -Os -std=c11 \
           -Wall -Wextra -Werror
LDFLAGS := -m elf_i386 -nostdlib -T linker.ld

# Memory profile (src/mem/profiles/<name>.inc). See src/mem/preram.asm.
MEMPROFILE ?= emulator
FW_VERSION ?= dev
PROFILE_INC := src/mem/profiles/$(MEMPROFILE).inc
ifeq ($(wildcard $(PROFILE_INC)),)
$(error unknown MEMPROFILE '$(MEMPROFILE)': no $(PROFILE_INC))
endif
NASMFLAGS := -f elf32 -DMEMPROFILE_FILE='"$(PROFILE_INC)"'

C_SRCS  := $(wildcard src/*.c)
ASM_SRCS:= $(wildcard src/*.asm)
OBJS    := $(patsubst src/%.c,$(BUILD)/%.o,$(C_SRCS)) \
           $(patsubst src/%.asm,$(BUILD)/%.o,$(ASM_SRCS)) \
           $(BUILD)/preram.o

ifeq ($(OS),Windows_NT)
EMU     ?= ../dist/coppermine.exe
# coppermine.exe is a native Windows program: give it C:/... paths, not /c/...
hostpath = $(shell cygpath -m '$(abspath $(1))')
else
EMU     ?= ../dist/coppermine
hostpath = $(abspath $(1))
endif

.PHONY: all clean run run-qemu FORCE

all: $(TARGET)

ifeq ($(BUILD),build/alias-test)
LDFLAGS += --wrap=mm_init
OBJS += $(BUILD)/alias-test.o
$(BUILD)/alias-test.o: tests/memory/alias.c src/*.h $(BUILD)/profile.stamp | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -c $< -o $@
endif

$(BUILD):
	mkdir -p $@

# Inline the small scheduler, thread-owner and lock checks on traced imports.
# Keep the remaining firmware objects outside link-time optimisation.
$(addprefix $(BUILD)/,sched.o xbox-thread.o xbox-sync.o xbox-calltrace.o): CFLAGS += -flto

$(BUILD)/%.o: src/%.c src/*.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: src/%.asm | $(BUILD)
	$(NASM) $(NASMFLAGS) $< -o $@

# Rebuild the boot path when the memory profile changes.
$(BUILD)/profile.stamp: FORCE | $(BUILD)
	@echo '$(MEMPROFILE)' | cmp -s - $@ || echo '$(MEMPROFILE)' > $@

$(BUILD)/version.stamp: FORCE | $(BUILD)
	@echo '$(FW_VERSION)' | cmp -s - $@ || echo '$(FW_VERSION)' > $@

$(BUILD)/disk-mode.stamp: FORCE | $(BUILD)
	@echo '$(DISK_NO_MEDIA)' | cmp -s - $@ || echo '$(DISK_NO_MEDIA)' > $@

$(BUILD)/xbox-io.o $(BUILD)/storage.o: $(BUILD)/disk-mode.stamp
ifeq ($(DISK_NO_MEDIA),1)
$(BUILD)/xbox-io.o $(BUILD)/storage.o: CFLAGS += -DDISK_NO_MEDIA=1
endif

$(BUILD)/main.o: $(BUILD)/version.stamp
$(BUILD)/main.o: CFLAGS += -DFW_VERSION='"$(FW_VERSION)"'

$(BUILD)/preram.o: src/mem/preram.asm src/mem/profiles/*.inc $(BUILD)/profile.stamp | $(BUILD)
	$(NASM) $(NASMFLAGS) $< -o $@

$(patsubst src/%.c,$(BUILD)/%.o,$(C_SRCS)): $(BUILD)/profile.stamp

FORCE:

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
$(BUILD)/coppermine.toml: | $(BUILD)
	printf '%s\n' \
		'[general]' \
		'show_welcome = false' \
		'' \
		'[sys.files]' \
		"bootrom_path = ''" \
		"flashrom_path = '$(call hostpath,$(TARGET))'" \
		"eeprom_path = '$(call hostpath,$(BUILD))/eeprom.bin'" \
		> $@

run: $(TARGET) $(BUILD)/coppermine.toml
	"$(EMU)" -config_path "$(call hostpath,$(BUILD))/coppermine.toml" \
		-device lpc47m157 -serial stdio

# Generic PC smoke test: boots the kernel and logs the native title result.
# Uses the qemu-pc memory profile (no Xbox GPU there).
run-qemu:
	$(MAKE) MEMPROFILE=qemu-pc BUILD=build-qemu build-qemu/bios.bin
	qemu-system-i386 -bios build-qemu/bios.bin -debugcon stdio -display none \
		-no-reboot

clean:
	rm -rf build build-qemu
