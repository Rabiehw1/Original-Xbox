/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Display setup for the NV2A.
 *
 * The NV2A keeps VGA-compatible CRTC, sequencer, graphics and attribute
 * registers, reachable through its register block:
 *   PRMVIO (+0x0C0000): sequencer, graphics controller, misc output
 *   PRMCIO (+0x601000): CRTC, attribute controller, input status
 * plus NVIDIA extended CRTC registers and PCRTC_START (+0x600800), the
 * physical address the display scans out from.
 *
 * Written from:
 *   - IBM VGA Technical Reference / FreeVGA register documentation
 *     (standard 640x480 timings, register meanings, the CR11 write-protect
 *     bit and the attribute controller flip-flop),
 *   - the nouveau driver's public register names (MIT licence) for the
 *     extended CRTC registers: lock (0x1F, unlock value 0x57), repaint 0
 *     (0x19, pitch bits 10:8), extra bits (0x25, pitch bit 11) and pixel
 *     format (0x28, 3 = 32 bpp),
 *   - the emulated hardware in hw/xbox/nv2a/ (nv2a.c get_bpp/get_params,
 *     pcrtc.c, prmcio.c, prmvio.c, nv2a_regs.h), which confirms the block
 *     offsets and how the scan-out address and pitch are derived,
 *   - the system controller and encoder addresses wired up in
 *     hw/xbox/xbox.c and register numbers in hw/xbox/smbus_xbox_smc.c.
 *
 * Not done yet: pixel clock (PLL) programming and video encoder setup.
 * Both are needed for a picture on a real TV and must be validated on real
 * hardware; the emulator displays the framebuffer without them.
 */
#include <stdint.h>
#include <stddef.h>

#include "console.h"
#include "fb.h"
#include "gpu.h"
#include "mm.h"
#include "cpu.h"
#include "smbus.h"
#include "video.h"

#define NV_PRMVIO 0x0C0000
#define NV_PCRTC_START 0x600800
#define NV_PRMCIO 0x601000

#define VGA_ATT_W     0x3C0
#define VGA_MIS_W     0x3C2
#define VGA_SEQ_I     0x3C4
#define VGA_SEQ_D     0x3C5
#define VGA_GFX_I     0x3CE
#define VGA_GFX_D     0x3CF
#define VGA_CRT_I     0x3D4
#define VGA_CRT_D     0x3D5
#define VGA_IS1_R     0x3DA

#define CR_LOCK       0x1F
#define CR_LOCK_OPEN  0x57
#define CR_REPAINT0   0x19
#define CR_EXTRA      0x25
#define CR_INTERLACE     0x39
#define CR_INTERLACE_OFF 0xFF

#define CR_PIXEL      0x28
#define CR_PIXEL_32BPP 0x03

static volatile uint8_t *regs;

/* At boot the surface occupies the bottom of the top reservation. Once
 * the CRTC scans a title surface, keep only the GPU's instance pages.
 * A later firmware screen may need a different run at a different address. */
static bool boot_surface_released;
static void *allocated_boot_surface;
static uint32_t instance_bytes = VIDEO_INSTANCE_MIN_BYTES;
#define BOOT_PIXEL_BYTES (VIDEO_WIDTH * VIDEO_HEIGHT * 4u)
#define BOOT_PIXEL_PAGES ((BOOT_PIXEL_BYTES + MM_PAGE_SIZE - 1) / MM_PAGE_SIZE)

bool video_claim_instance(uint32_t bytes)
{
    if (bytes == UINT32_MAX) {
        return true;
    }
    if (bytes > VIDEO_FRAMEBUFFER_RESERVE_BYTES) {
        return false;
    }
    bytes = (bytes + MM_PAGE_SIZE - 1) & ~(MM_PAGE_SIZE - 1);
    if (bytes < VIDEO_INSTANCE_MIN_BYTES) {
        bytes = VIDEO_INSTANCE_MIN_BYTES;
    }
    uint32_t flags = cpu_irq_save();
    /* A claim can arrive before the title sets its display mode. Move the
     * visible boot pixels before granting a claim that overlaps them. */
    if (!boot_surface_released && !allocated_boot_surface &&
        bytes > VIDEO_FRAMEBUFFER_RESERVE_BYTES - BOOT_PIXEL_BYTES) {
        if (fb_title_active()) {
            cpu_irq_restore(flags);
            return false;
        }
        if (g_fb.pixels) {
            void *surface = mm_alloc_pages(BOOT_PIXEL_PAGES);
            if (!surface) {
                cpu_irq_restore(flags);
                return false;
            }
            __builtin_memcpy(surface, g_fb.pixels, BOOT_PIXEL_BYTES);
            fb_flush();
            video_set_scanout((uintptr_t)surface);
            g_fb.pixels = surface;
            allocated_boot_surface = surface;
        }
    }
    bool ok = (!boot_surface_released && !allocated_boot_surface) ||
              mm_resize_top_reserve(bytes);
    if (ok) {
        instance_bytes = bytes;
    }
    cpu_irq_restore(flags);
    return ok;
}

void video_release_boot_surface(uint32_t scanout, uint32_t bytes)
{
    if (boot_surface_released) {
        return;
    }
    uint32_t base = allocated_boot_surface ? (uintptr_t)allocated_boot_surface :
                    mm_ram_bytes() - VIDEO_FRAMEBUFFER_RESERVE_BYTES;
    if (scanout < base + BOOT_PIXEL_BYTES && base < scanout + bytes) {
        return;
    }
    uint32_t flags = cpu_irq_save();
    uint32_t before = mm_free_page_count();
    if (allocated_boot_surface) {
        mm_free_pages(allocated_boot_surface, BOOT_PIXEL_PAGES);
        allocated_boot_surface = NULL;
    }
    mm_resize_top_reserve(instance_bytes);
    boot_surface_released = true;
    uint32_t released = mm_free_page_count() - before;
    cpu_irq_restore(flags);
    kprintf("  [kernel] boot framebuffer handed off: %u pages released, GPU reserve %u KiB\n",
            released, instance_bytes / 1024);
}

void *video_acquire_boot_surface(void)
{
    if (allocated_boot_surface) {
        return allocated_boot_surface;
    }
    if (instance_bytes <= VIDEO_INSTANCE_MIN_BYTES &&
        mm_resize_top_reserve(VIDEO_FRAMEBUFFER_RESERVE_BYTES)) {
        boot_surface_released = false;
        return (void *)(mm_ram_bytes() - VIDEO_FRAMEBUFFER_RESERVE_BYTES);
    }
    allocated_boot_surface = mm_alloc_pages(BOOT_PIXEL_PAGES);
    if (allocated_boot_surface) {
        boot_surface_released = false;
    }
    return allocated_boot_surface;
}

/* Bit 5 of the sequencer clocking-mode register blanks VGA scanout. */
static bool firmware_blanked_scanout;

void video_blank_freed_scanout(void)
{
    volatile uint8_t *index = regs + NV_PRMVIO + VGA_SEQ_I;
    volatile uint8_t *data = regs + NV_PRMVIO + VGA_SEQ_D;
    uint8_t saved = *index;
    *index = 1;
    if (!(*data & 0x20)) {
        *data |= 0x20;
        firmware_blanked_scanout = true;
    }
    *index = saved;
}

void video_set_scanout(uint32_t fb_phys)
{
    *(volatile uint32_t *)(g_gpu.mmio + NV_PCRTC_START) = fb_phys;
    if (firmware_blanked_scanout) {
        volatile uint8_t *index = regs + NV_PRMVIO + VGA_SEQ_I;
        volatile uint8_t *data = regs + NV_PRMVIO + VGA_SEQ_D;
        uint8_t saved = *index;
        *index = 1;
        *data &= (uint8_t)~0x20;
        *index = saved;
        firmware_blanked_scanout = false;
    }
}

uint32_t video_get_scanout(void)
{
    return *(volatile uint32_t *)(g_gpu.mmio + NV_PCRTC_START);
}

static void vio_write(uint16_t port, uint8_t v) { regs[NV_PRMVIO + port] = v; }
static void cio_write(uint16_t port, uint8_t v) { regs[NV_PRMCIO + port] = v; }
static uint8_t cio_read(uint16_t port) { return regs[NV_PRMCIO + port]; }

static void seq_write(uint8_t i, uint8_t v)
{
    vio_write(VGA_SEQ_I, i);
    vio_write(VGA_SEQ_D, v);
}

static void gfx_write(uint8_t i, uint8_t v)
{
    vio_write(VGA_GFX_I, i);
    vio_write(VGA_GFX_D, v);
}

static void crt_write(uint8_t i, uint8_t v)
{
    cio_write(VGA_CRT_I, i);
    cio_write(VGA_CRT_D, v);
}

static uint8_t crt_read(uint8_t i)
{
    cio_write(VGA_CRT_I, i);
    return cio_read(VGA_CRT_D);
}

static void att_write(uint8_t i, uint8_t v)
{
    (void)cio_read(VGA_IS1_R);      /* reset the index/data flip-flop */
    cio_write(VGA_ATT_W, i);
    cio_write(VGA_ATT_W, v);
}

/* Standard VGA 640x480 timings (25.175 MHz dot clock, 60 Hz). */
static const uint8_t crtc_640x480[0x19] = {
    0x5F, /* 00 horizontal total */
    0x4F, /* 01 horizontal display end: 80 chars - 1 */
    0x50, /* 02 start horizontal blanking */
    0x82, /* 03 end horizontal blanking */
    0x54, /* 04 start horizontal retrace */
    0x80, /* 05 end horizontal retrace */
    0x0B, /* 06 vertical total (low 8 bits of 523) */
    0x3E, /* 07 overflow */
    0x00, /* 08 preset row scan */
    0x40, /* 09 max scan line (line compare bit 9) */
    0x00, /* 0A cursor start */
    0x00, /* 0B cursor end */
    0x00, /* 0C start address high (NV2A uses PCRTC_START) */
    0x00, /* 0D start address low */
    0x00, /* 0E cursor location high */
    0x00, /* 0F cursor location low */
    0xEA, /* 10 vertical retrace start */
    0x8C, /* 11 vertical retrace end (bit 7 = protect 00-07) */
    0xDF, /* 12 vertical display end (low 8 bits of 479) */
    0x00, /* 13 offset: pitch, filled in below */
    0x00, /* 14 underline location */
    0xE7, /* 15 start vertical blanking */
    0x04, /* 16 end vertical blanking */
    0xE3, /* 17 mode control */
    0xFF, /* 18 line compare */
};

int video_init(uint32_t fb_phys)
{
    if (!g_gpu.present) {
        return -1;
    }
    regs = (volatile uint8_t *)g_gpu.mmio;

    const uint32_t pitch = VIDEO_WIDTH * 4;
    const uint32_t pitch_units = pitch / 8;   /* CRTC offset counts 8 bytes */

    /* Misc output: colour I/O addresses, RAM enabled, 480-line sync. */
    vio_write(VGA_MIS_W, 0xE3);

    /* Unlock the extended CRTC registers. */
    crt_write(CR_LOCK, CR_LOCK_OPEN);

    /* Sequencer: hold in reset while programming, screen blanked. */
    seq_write(0x00, 0x01);
    seq_write(0x01, 0x21);  /* 8-dot clock, screen off */
    seq_write(0x02, 0x0F);  /* all planes */
    seq_write(0x03, 0x00);
    seq_write(0x04, 0x0E);  /* chain 4, extended memory */
    seq_write(0x00, 0x03);  /* out of reset */

    /* CRTC: clear the protect bit so 00-07 are writable, then load. */
    crt_write(0x11, crt_read(0x11) & 0x7F);
    for (uint8_t i = 0; i < sizeof(crtc_640x480); i++) {
        if (i == 0x11) {
            continue;
        }
        crt_write(i, crtc_640x480[i]);
    }
    crt_write(0x13, pitch_units & 0xFF);
    crt_write(CR_REPAINT0, (crt_read(CR_REPAINT0) & 0x1F) |
                               ((pitch_units >> 3) & 0xE0));
    crt_write(CR_EXTRA, (crt_read(CR_EXTRA) & ~0x20) |
                            ((pitch_units >> 6) & 0x20));
    crt_write(CR_PIXEL, (crt_read(CR_PIXEL) & ~0x03) | CR_PIXEL_32BPP);
    crt_write(0x11, crtc_640x480[0x11]);

    /* Graphics controller: packed-pixel graphics mode. */
    gfx_write(0x00, 0x00);
    gfx_write(0x01, 0x00);
    gfx_write(0x02, 0x00);
    gfx_write(0x03, 0x00);
    gfx_write(0x04, 0x00);
    gfx_write(0x05, 0x40);  /* 256-colour shift mode */
    gfx_write(0x06, 0x05);  /* graphics, A0000 64K map */
    gfx_write(0x07, 0x0F);
    gfx_write(0x08, 0xFF);

    /* Attribute controller: identity palette, graphics mode. */
    for (uint8_t i = 0; i < 16; i++) {
        att_write(i, i);
    }
    att_write(0x10, 0x41);
    att_write(0x11, 0x00);
    att_write(0x12, 0x0F);
    att_write(0x13, 0x00);
    att_write(0x14, 0x00);
    (void)cio_read(VGA_IS1_R);
    cio_write(VGA_ATT_W, 0x20); /* palette address source: enable video */

    /* Scan out from our framebuffer. */
    video_set_scanout(fb_phys);

    g_fb.pixels = (uint32_t *)fb_phys;
    g_fb.width = VIDEO_WIDTH;
    g_fb.height = VIDEO_HEIGHT;
    g_fb.pitch = pitch;

    fb_fill_rect(0, 0, VIDEO_WIDTH, VIDEO_HEIGHT, 0);
    fb_flush();

    crt_write(CR_INTERLACE, CR_INTERLACE_OFF); /* progressive scan */
    seq_write(0x01, 0x01);  /* screen on */
    return 0;
}

/* For titles: program the CRTC line pitch from the pitch a title passes to
 * AvSetDisplayMode (the offset registers count 8-byte units), keeping the
 * 640x480 timing set at boot. Returns the offset the CRTC held before, in
 * bytes, so the caller can report a change. */
uint32_t video_set_title_pitch(uint32_t pitch)
{
    if (!regs) {
        return 0;
    }
    crt_write(CR_LOCK, CR_LOCK_OPEN);
    uint32_t before = (crt_read(0x13) | ((crt_read(CR_REPAINT0) & 0xE0) << 3) |
                       ((crt_read(CR_EXTRA) & 0x20) << 6)) << 3;
    uint32_t units = pitch / 8;
    crt_write(0x13, units & 0xFF);
    crt_write(CR_REPAINT0, (crt_read(CR_REPAINT0) & 0x1F) | ((units >> 3) & 0xE0));
    crt_write(CR_EXTRA, (crt_read(CR_EXTRA) & ~0x20) | ((units >> 6) & 0x20));
    /* 640x480 is progressive: a non-0xFF interlace register makes the
     * display show each field twice, stacked. */
    crt_write(CR_INTERLACE, CR_INTERLACE_OFF);
    return before;
}

/* CRTC registers worth reporting when a title's picture looks wrong. */
void video_report_crtc(void)
{
    if (!regs) {
        return;
    }
    kprintf("  [kernel] CRTC 07=%02x 09=%02x 12=%02x 13=%02x 18=%02x 19=%02x "
            "25=%02x 28=%02x 39=%02x\n", crt_read(0x07), crt_read(0x09), crt_read(0x12),
            crt_read(0x13), crt_read(0x18), crt_read(CR_REPAINT0),
            crt_read(CR_EXTRA), crt_read(CR_PIXEL), crt_read(CR_INTERLACE));
}

/* ---- board details over SMBus ------------------------------------------- */

#define SMC_REG_VER    0x01
#define SMC_REG_AVPACK 0x04

static const char *avpack_name(uint8_t v)
{
    switch (v) {
    case 0x00: return "SCART";
    case 0x01: return "HDTV (component)";
    case 0x02: return "VGA";
    case 0x03: return "RF";
    case 0x04: return "S-Video";
    case 0x06: return "composite";
    case 0x07: return "none";
    default:   return "unknown";
    }
}

void video_detect_outputs(void)
{
    if (smbus_init() != 0) {
        kprintf("  SMBus controller not found\n");
        return;
    }

    /* System controller version: three characters, read one at a time
     * after resetting the index. */
    char ver[4] = { 0 };
    if (smbus_write_byte(SMBUS_ADDR_SMC, SMC_REG_VER, 0) == 0) {
        for (int i = 0; i < 3; i++) {
            uint8_t c;
            if (smbus_read_byte(SMBUS_ADDR_SMC, SMC_REG_VER, &c) != 0) {
                break;
            }
            ver[i] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
        }
        kprintf("  system controller: version %s\n", ver[0] ? ver : "?");
    } else {
        kprintf("  system controller: not responding\n");
    }

    uint8_t av;
    if (smbus_read_byte(SMBUS_ADDR_SMC, SMC_REG_AVPACK, &av) == 0) {
        kprintf("  AV cable: %s (%02x)\n", avpack_name(av), av);
    }

    static const struct {
        uint8_t addr;
        const char *name;
    } encoders[] = {
        { SMBUS_ADDR_CONEXANT, "Conexant CX25871" },
        { SMBUS_ADDR_FOCUS, "Focus FS454" },
        { SMBUS_ADDR_XCALIBUR, "Xcalibur" },
    };
    int found = 0;
    for (unsigned i = 0; i < sizeof(encoders) / sizeof(encoders[0]); i++) {
        uint8_t v;
        if (smbus_read_byte(encoders[i].addr, 0x00, &v) == 0) {
            kprintf("  video encoder: %s at SMBus %02x\n", encoders[i].name,
                    encoders[i].addr);
            found = 1;
        }
    }
    if (!found) {
        kprintf("  video encoder: none answered\n");
    }
}
