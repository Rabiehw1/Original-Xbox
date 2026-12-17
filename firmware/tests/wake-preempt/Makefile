# Wake preemption test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# Boot wake-preempt.iso; firmware.log ends with
#   WAKE-TEST resume ok=200/200 event ok=200/200
XBE_TITLE = wake-preempt
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile
