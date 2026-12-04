# Disc timing test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# The ISO holds data.bin (4 MiB, made by the build). Boot disc-timing.iso;
# firmware.log should show
#   DISC-TEST random reads match: ok
#   DISC-TEST other thread ran during reads: ok
XBE_TITLE = disc-timing
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile

$(GEN_XISO): $(OUTPUT_DIR)/data.bin
$(OUTPUT_DIR)/data.bin:
	@mkdir -p $(OUTPUT_DIR)
	python3 -c "import random; r=random.Random(7); open('$@','wb').write(bytes(r.getrandbits(8) for _ in range(4<<20)))"
