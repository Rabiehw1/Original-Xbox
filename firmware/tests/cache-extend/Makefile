# Cache file extension test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# Boot cache-extend.iso with a formatted hard disk; firmware.log ends with
#   CACHE-TEST extend=256MiB close=<ms> zeros=ok
#   CACHE-TEST disc reads during fills: <n>, bad 0
XBE_TITLE = cache-extend
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile

# 64 MiB of fixed pseudo-random bytes for the disc reader.
$(GEN_XISO): $(OUTPUT_DIR)/data.bin
$(OUTPUT_DIR)/data.bin:
	@mkdir -p $(OUTPUT_DIR)
	python3 -c "import random,sys; r=random.Random(7); sys.stdout.buffer.write(r.randbytes(64<<20))" > $@
