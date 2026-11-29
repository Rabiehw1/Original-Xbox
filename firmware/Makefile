# SPDX-License-Identifier: GPL-2.0-or-later
#
# Builds build/bios.bin, a 256 KiB flash image for the original Xbox.
#
#   make            build the image
#   make run        boot it in Coppermine (needs ../dist/coppermine or coppermine.exe)
#   make run-storage  boot the IDE/FATX/XBE demo with its own fixture disk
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

BUILD   := build
TARGET  := $(BUILD)/bios.bin
ELF     := $(BUILD)/bios.elf

CFLAGS   = -DMEMPROFILE_ID='"$(MEMPROFILE)"' \
           -DMEMPROFILE_EMULATOR=$(if $(filter emulator,$(MEMPROFILE)),1,0) \
           -DSTORAGE_DEMO=$(STORAGE_DEMO) \
           $(if $(filter emulator qemu-pc,$(MEMPROFILE)),-DMEM_ALLOW_RAM_PROBE=1,) \
           --target=i686-unknown-none-elf -march=pentium3 -m32 \
           -ffreestanding -fno-pic -fno-stack-protector -fno-builtin \
           -mgeneral-regs-only -mno-red-zone -Os -std=c11 \
           -Wall -Wextra -Werror
LDFLAGS := -m elf_i386 -nostdlib -T linker.ld

# Memory profile (src/mem/profiles/<name>.inc). See src/mem/preram.asm.
MEMPROFILE ?= emulator
STORAGE_DEMO ?= 0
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

.PHONY: all clean run run-qemu run-storage nxdk-kit nxdk-disc-kit flux-rail-kit FORCE

all: $(TARGET)

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/%.c src/*.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: src/%.asm | $(BUILD)
	$(NASM) $(NASMFLAGS) $< -o $@

# Rebuild the boot path when the memory profile or storage demo flag changes.
$(BUILD)/profile.stamp: FORCE | $(BUILD)
	@echo '$(MEMPROFILE) $(STORAGE_DEMO)' | cmp -s - $@ || echo '$(MEMPROFILE) $(STORAGE_DEMO)' > $@

$(BUILD)/preram.o: src/mem/preram.asm src/mem/profiles/*.inc $(BUILD)/profile.stamp | $(BUILD)
	$(NASM) $(NASMFLAGS) $< -o $@

$(BUILD)/main.o: $(BUILD)/profile.stamp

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

ifeq ($(STORAGE_DEMO),1)
STORAGE_FIXTURE := $(BUILD)/storage-fixture.img
comma := ,
STORAGE_DRIVE = -drive "index=0,media=disk,format=raw,snapshot=on,file=$(subst $(comma),$(comma)$(comma),$(call hostpath,$(STORAGE_FIXTURE)))"

$(STORAGE_FIXTURE): | $(BUILD)
	$(PYTHON) tools/make-storage-fixture.py "$@"
endif

run: $(TARGET) $(BUILD)/coppermine.toml $(STORAGE_FIXTURE)
	"$(EMU)" -config_path "$(call hostpath,$(BUILD))/coppermine.toml" \
		-device lpc47m157 -serial stdio $(STORAGE_DRIVE)

run-storage:
	$(MAKE) MEMPROFILE=emulator STORAGE_DEMO=1 BUILD=build-storage run

# Package an independently built XBE without changing the default fixture.
nxdk-kit:
	@test -f "$(NXDK_XBE)" || { echo 'Set NXDK_XBE to the built default.xbe'; exit 1; }
	$(MAKE) MEMPROFILE=emulator STORAGE_DEMO=1 BUILD=build-nxdk
	@set -eu; \
	stage=$$(mktemp -d build-nxdk/kit.XXXXXX); \
	trap 'rm -rf "$$stage"' EXIT; \
	cp "$(NXDK_XBE)" "$$stage/default.xbe"; \
	cp build-nxdk/bios.bin "$$stage/nxdk-test-bios.bin"; \
	$(PYTHON) tools/make-storage-fixture.py "$$stage/disk.raw" --input-xbe "$$stage/default.xbe"; \
	$(QEMU_IMG) convert -f raw -O qcow2 -c "$$stage/disk.raw" "$$stage/nxdk-test.qcow2"; \
	$(PYTHON) -m zipfile -c "$$stage/Standard-XBE-Test.zip" \
		"$$stage/default.xbe" "$$stage/nxdk-test-bios.bin" "$$stage/nxdk-test.qcow2" \
		homebrew-nxdk/Run-NXDK-Test.cmd homebrew-nxdk/Run-NXDK-Test.ps1 \
		homebrew-nxdk/README.md; \
	mv "$$stage/Standard-XBE-Test.zip" build-nxdk/Standard-XBE-Test.zip

nxdk-disc-kit:
	@test -f "$(NXDK_XBE)" || { echo 'Set NXDK_XBE to the built default.xbe'; exit 1; }
	$(MAKE) MEMPROFILE=emulator STORAGE_DEMO=1 BUILD=build-nxdk
	@set -eu; \
	stage=$$(mktemp -d build-nxdk/disc.XXXXXX); \
	trap 'rm -rf "$$stage"' EXIT; \
	cp build-nxdk/bios.bin "$$stage/nxdk-test-bios.bin"; \
	$(PYTHON) tools/make-xdvdfs-image.py "$(NXDK_XBE)" "$$stage/nxdk-dpad.iso"; \
	$(PYTHON) -m zipfile -c "$$stage/NXDK-Disc-Test.zip" \
		"$$stage/nxdk-test-bios.bin" "$$stage/nxdk-dpad.iso" \
		homebrew-nxdk/Run-NXDK-Disc.cmd homebrew-nxdk/Run-NXDK-Test.ps1 \
		homebrew-nxdk/README.md; \
	mv "$$stage/nxdk-dpad.iso" "$$stage/NXDK-Disc-Test.zip" build-nxdk/

flux-rail-kit:
	$(MAKE) MEMPROFILE=emulator STORAGE_DEMO=1 BUILD=build-flux-rail build-flux-rail/Flux-Rail.zip

$(BUILD)/flux-rail.o: homebrew/game.c src/homebrew-api.h | $(BUILD)
	$(CC) $(CFLAGS) -Isrc -c $< -o $@

$(BUILD)/flux-rail.elf: $(BUILD)/flux-rail.o homebrew/game.ld
	$(LD) -m elf_i386 -nostdlib -T homebrew/game.ld $< -o $@

$(BUILD)/flux-rail.text: $(BUILD)/flux-rail.elf
	$(OBJCOPY) -O binary -j .text $< $@

$(BUILD)/Flux-Rail.zip: $(TARGET) $(BUILD)/flux-rail.text tools/make-storage-fixture.py \
                        homebrew/Play-Flux-Rail.cmd homebrew/Play-Flux-Rail.ps1 \
                        homebrew/README.txt
	@set -eu; \
	stage=$$(mktemp -d "$(BUILD)/flux-rail.XXXXXX"); \
	trap 'rm -rf "$$stage"' EXIT; \
	$(PYTHON) tools/make-storage-fixture.py "$$stage/disk.raw" \
		--game-text "$(BUILD)/flux-rail.text" --xbe "$$stage/default.xbe"; \
	$(QEMU_IMG) convert -f raw -O qcow2 -c "$$stage/disk.raw" "$$stage/flux-rail.qcow2"; \
	cp "$(TARGET)" "$$stage/flux-rail-bios.bin"; \
	$(PYTHON) -m zipfile -c "$$stage/Flux-Rail.zip" \
		"$$stage/default.xbe" "$$stage/flux-rail-bios.bin" "$$stage/flux-rail.qcow2" \
		homebrew/Play-Flux-Rail.cmd homebrew/Play-Flux-Rail.ps1 homebrew/README.txt; \
	mv "$$stage/Flux-Rail.zip" "$@"

# Host regression test for FATX directory creation and persistence.
HOST_CC ?= cc
.PHONY: test-fatx-directory
test-fatx-directory:
	mkdir -p "$(BUILD)"
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -Isrc \
		tools/test-fatx-directory.c src/fatx.c -o "$(BUILD)/test-fatx-directory"
	"$(BUILD)/test-fatx-directory"

# Generic PC smoke test: boots the kernel and logs the native title result.
# Uses the qemu-pc memory profile (no Xbox GPU there).
run-qemu:
	$(MAKE) MEMPROFILE=qemu-pc BUILD=build-qemu build-qemu/bios.bin
	qemu-system-i386 -bios build-qemu/bios.bin -debugcon stdio -display none \
		-no-reboot

clean:
	rm -rf build build-qemu build-storage build-nxdk build-flux-rail
