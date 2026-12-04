# Thread-start ordering test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# Boot thread-start.iso; firmware.log ends with
#   RACE-TEST rounds=300 ok=300 early=0
XBE_TITLE = thread-start
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile
