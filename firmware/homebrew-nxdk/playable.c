/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "pad.h"
#include "pci.h"
#include "sched.h"
#include "timer.h"
#include <stddef.h>

#define XBOXAPI __declspec(dllimport)
#define WIDTH 640
#define HEIGHT 480
#define SQUARE 32
#define BACKGROUND 0xFF121D2B
#define FOREGROUND 0xFFFFBC58

XBOXAPI uint32_t DbgPrint(const char *format, ...);
XBOXAPI void *__stdcall MmAllocateContiguousMemory(uint32_t bytes);
XBOXAPI void __stdcall MmFreeContiguousMemory(void *address);
XBOXAPI uintptr_t __stdcall MmGetPhysicalAddress(const volatile void *address);
XBOXAPI void __stdcall HalReadWritePCISpace(uint32_t bus, uint32_t slot,
                                           uint32_t reg, void *buffer,
                                           uint32_t length, uint8_t write);
XBOXAPI uint32_t __stdcall KeDelayExecutionThread(int8_t mode, uint8_t alertable,
                                                 const int64_t *interval);
XBOXAPI extern volatile uint32_t KeTickCount;
XBOXAPI uint32_t __stdcall AvSetDisplayMode(void *registers, uint32_t step,
                                           uint32_t mode, uint32_t format,
                                           uint32_t pitch, uint32_t frame);

uintptr_t pad_physical(const volatile void *address)
{
    return MmGetPhysicalAddress(address);
}

void sched_sleep(uint32_t ms)
{
    int64_t relative = -(int64_t)ms * 10000;
    KeDelayExecutionThread(0, 0, &relative);
}

uint32_t timer_ticks(void)
{
    return KeTickCount;
}

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg)
{
    uint32_t value = UINT32_MAX;
    HalReadWritePCISpace(bus, dev | (fn << 5), reg, &value, sizeof(value), 0);
    return value;
}

uint32_t pci_bar_address(uint8_t bus, uint8_t dev, uint8_t fn, int bar)
{
    uint32_t value = pci_read32(bus, dev, fn, 0x10 + 4 * bar);
    return value == UINT32_MAX ? 0 : value & ~15u;
}

static void square(volatile uint32_t *pixels, int x, int y, uint32_t color)
{
    for (int row = y; row < y + SQUARE; row++) {
        for (int col = x; col < x + SQUARE; col++) {
            pixels[row * WIDTH + col] = color;
        }
    }
}

uint32_t nxdk_playable(void)
{
    uint32_t *pixels = MmAllocateContiguousMemory(WIDTH * HEIGHT * sizeof(*pixels));
    if (!pixels) {
        DbgPrint("NXDK PLAYABLE FAIL: framebuffer allocation\n");
        return 1;
    }
    volatile uint32_t *display = pixels;
    for (unsigned i = 0; i < WIDTH * HEIGHT; i++) {
        display[i] = BACKGROUND;
    }

    int x = (WIDTH - SQUARE) / 2;
    int y = (HEIGHT - SQUARE) / 2;
    square(display, x, y, FOREGROUND);
    uintptr_t gpu = pci_bar_address(1, 0, 0, 0);
    uint32_t step = 0;
    for (unsigned i = 0; i < 32; i++) {
        step = AvSetDisplayMode((void *)gpu, step, 0x88070701, 0x12,
                                WIDTH * sizeof(*pixels), MmGetPhysicalAddress(pixels));
        if (!step || step == UINT32_MAX) {
            break;
        }
    }
    if (step) {
        DbgPrint("NXDK PLAYABLE FAIL: display mode\n");
        MmFreeContiguousMemory(pixels);
        return 2;
    }

    bool moved = false;
    DbgPrint("NXDK PLAYABLE READY\n");
    for (;;) {
        struct pad_state pad;
        if (!pad_poll(&pad)) {
            if (pad_init() == 0) {
                DbgPrint("NXDK PLAYABLE CONTROLLER\n");
            } else {
                sched_sleep(300);
            }
            continue;
        }
        if (pad.buttons & (PAD_BACK | PAD_B)) {
            break;
        }
        int dx = 4 * (!!(pad.buttons & PAD_DPAD_RIGHT) - !!(pad.buttons & PAD_DPAD_LEFT));
        int dy = 4 * (!!(pad.buttons & PAD_DPAD_DOWN) - !!(pad.buttons & PAD_DPAD_UP));
        int next_x = x + dx;
        int next_y = y + dy;
        if (next_x < 0 || next_x > WIDTH - SQUARE) {
            next_x = x;
        }
        if (next_y < 0 || next_y > HEIGHT - SQUARE) {
            next_y = y;
        }
        if (next_x != x || next_y != y) {
            square(display, x, y, BACKGROUND);
            x = next_x;
            y = next_y;
            square(display, x, y, FOREGROUND);
            __asm__ volatile("wbinvd" ::: "memory");
            if (!moved) {
                DbgPrint("NXDK PLAYABLE INPUT\n");
                moved = true;
            }
        }
        sched_sleep(16);
    }
    pad_shutdown();
    MmFreeContiguousMemory(pixels);
    DbgPrint(moved ? "NXDK PLAYABLE PASS\n" : "NXDK PLAYABLE EXIT (no movement)\n");
    return 0;
}
