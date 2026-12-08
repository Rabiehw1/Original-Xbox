# Thread-leftovers test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# Boot thread-leftovers.iso; firmware.log should show
#   LEFTOVERS-TEST record intact after 16 allocations
#   LEFTOVERS-TEST pressure: ... (ok)
XBE_TITLE = thread-leftovers
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile
