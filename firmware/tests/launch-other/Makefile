# Launch-other test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# The ISO holds default.xbe and a copy named second.xbe. Boot it;
# firmware.log should show
#   LAUNCH-TEST default.xbe: launching D:\second.xbe
#   LAUNCH-TEST second.xbe got the launch data: ok
XBE_TITLE = launch-other
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile

$(GEN_XISO): $(OUTPUT_DIR)/second.xbe
$(OUTPUT_DIR)/second.xbe: $(OUTPUT_DIR)/default.xbe
	cp $< $@
