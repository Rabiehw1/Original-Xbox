# Cache file extension test (nxdk). Build: make NXDK_DIR=/path/to/nxdk
# Boot cache-extend.iso with a formatted hard disk; firmware.log ends with
#   CACHE-TEST extend=256MiB close=<ms> zeros=ok
XBE_TITLE = cache-extend
GEN_XISO = $(XBE_TITLE).iso
SRCS = $(CURDIR)/main.c
NXDK_DIR ?= $(HOME)/nxdk
include $(NXDK_DIR)/Makefile
