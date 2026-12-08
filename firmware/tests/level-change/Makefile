# Level-change test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# Boot level-change.iso; firmware.log should show
#   LEVEL-TEST after a new thread, 8 MiB again: ok
#   LEVEL-TEST zero-byte contiguous request: ok
XBE_TITLE = level-change
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile
