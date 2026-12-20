# Dashboard-launch test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# The ISO holds default.xbe and a copy named dashupdate.xbe. Boot it with a
# formatted hard disk, press A when the firmware asks; firmware.log should show
#   DASH-TEST asking for the dashboard (network settings)
#   [kernel] title asked for the Xbox dashboard (network settings, reason 6)...
#   DASH-TEST restarted after the dashboard request: ok
#   DASH-TEST no launch data after the restart: ok
# and never DASH-TEST dashupdate.xbe ran.
XBE_TITLE = dashboard-launch
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile

$(GEN_XISO): $(OUTPUT_DIR)/dashupdate.xbe
$(OUTPUT_DIR)/dashupdate.xbe: $(OUTPUT_DIR)/default.xbe
	cp $< $@
