/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef FW_VIDEO_H
#define FW_VIDEO_H

#include <stdint.h>
#include <stdbool.h>

#define VIDEO_WIDTH  640
#define VIDEO_HEIGHT 480
/* The firmware framebuffer (640x480x4 = 1.2 MB) at the top of RAM, plus
 * 64 KiB above it for the GPU instance memory titles claim. Kept small:
 * titles size their main pool to the free RAM. Page-aligned. */
#define VIDEO_FRAMEBUFFER_RESERVE_BYTES 0x140000u
#define VIDEO_INSTANCE_MIN_BYTES 0x10000u
void video_release_boot_surface(uint32_t scanout, uint32_t bytes);
void *video_acquire_boot_surface(void);
bool video_claim_instance(uint32_t bytes);
_Static_assert(VIDEO_WIDTH * VIDEO_HEIGHT * 4 + 0x10000 <= VIDEO_FRAMEBUFFER_RESERVE_BYTES,
               "framebuffer reserve");

/* Program the GPU's display controller for 640x480, 32 bits per pixel,
 * scanning out from fb_phys (a physical RAM address). Requires gpu_init().
 * Fills in g_fb. Returns 0 on success. */
int video_init(uint32_t fb_phys);

/* Switch the NV2A display to a completed frame in shared RAM. */
void video_set_scanout(uint32_t fb_phys);
void video_blank_freed_scanout(void);
uint32_t video_get_scanout(void);

/* Read board details over SMBus: system controller version, connected AV
 * cable and which video encoder is fitted. Prints what it finds. */
void video_detect_outputs(void);

/* Set the CRTC line pitch for a title's frame; returns the old one. */
uint32_t video_set_title_pitch(uint32_t pitch);
void video_report_crtc(void);

#endif
