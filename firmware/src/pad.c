/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Poll one Xbox XID controller on the MCPX OHCI controllers.
 * Sources: OHCI 1.0a (registers, descriptor layout, control schedule);
 * USB 2.0 chapters 9 and 11 (device and hub enumeration); XboxDevWiki XID
 * hardware documentation and the emulated XID device in hw/xbox/.
 */
#include "pad.h"
#include "pci.h"
#include "sched.h"
#include "timer.h"

#ifdef PAD_XBE
uintptr_t pad_physical(const volatile void *address);
#else
static uintptr_t pad_physical(const volatile void *address)
{
    return (uintptr_t)address;
}
#endif

#define NVIDIA_VENDOR 0x10DE
#define MCPX_OHCI_DEVICE 0x01C2
#define MCPX_OHCI_FIRST 2
#define MCPX_OHCI_LAST 3

#define OHCI_REVISION 0x00
#define OHCI_CONTROL 0x04
#define OHCI_COMMAND 0x08
#define OHCI_IRQ_STATUS 0x0C
#define OHCI_IRQ_DISABLE 0x14
#define OHCI_HCCA 0x18
#define OHCI_CONTROL_HEAD 0x20
#define OHCI_CONTROL_CURRENT 0x24
#define OHCI_FRAME_INTERVAL 0x34
#define OHCI_PERIODIC_START 0x40
#define OHCI_ROOT_DESC 0x48
#define OHCI_ROOT_STATUS 0x50
#define OHCI_ROOT_PORT 0x54

#define OHCI_HC_RESET (1u << 0)
#define OHCI_CONTROL_FILLED (1u << 1)
#define OHCI_CONTROL_ENABLE (1u << 4)
#define OHCI_OPERATIONAL (2u << 6)
#define OHCI_SUSPEND (3u << 6)
#define OHCI_IRQ_ROUTING (1u << 8)
#define OHCI_IRQ_WRITEBACK (1u << 1)
#define OHCI_IRQ_UNRECOVERABLE (1u << 4)
#define OHCI_GLOBAL_POWER (1u << 16)
#define OHCI_PORT_RESET_CHANGE (1u << 20)
#define OHCI_NO_POWER_SWITCH (1u << 9)
#define OHCI_PER_PORT_POWER (1u << 8)
#define OHCI_FRAME_TOGGLE (1u << 31)

#define PORT_CONNECTED (1u << 0)
#define PORT_ENABLED (1u << 1)
#define PORT_RESET (1u << 4)
#define PORT_POWERED (1u << 8)
#define PORT_LOW_SPEED (1u << 9)

#define ED_LOW_SPEED (1u << 13)
#define ED_HALTED (1u << 0)
#define TD_NOT_ACCESSED (0xFu << 28)
#define TD_DATA0 (2u << 24)
#define TD_DATA1 (3u << 24)
#define TD_NO_INTERRUPT (7u << 21)
#define TD_IN (2u << 19)
#define TD_OUT (1u << 19)
#define TD_ALLOW_SHORT (1u << 18)

#define USB_GET_STATUS 0
#define USB_CLEAR_FEATURE 1
#define USB_SET_FEATURE 3
#define USB_SET_ADDRESS 5
#define USB_GET_DESCRIPTOR 6
#define USB_SET_CONFIGURATION 9
#define USB_DESC_DEVICE 1
#define USB_DESC_CONFIGURATION 2
#define USB_DESC_HUB 0x29
#define USB_DESC_XID 0x42
#define USB_CLASS_HUB 9
#define USB_PORT_ENABLE 1
#define USB_PORT_RESET 4
#define USB_PORT_POWER 8
#define USB_C_PORT_RESET 20

#define XID_GET_REPORT 1
#define XID_INPUT_LENGTH 20
#define XID_DIGITAL_THRESHOLD 32
#define MAX_HUB_PORTS 8
#define MAX_HUB_DEPTH 2
#define USB_TIMEOUT_MS 100

struct endpoint_desc {
    uint32_t control, tail, head, next;
};

struct transfer_desc {
    uint32_t control, buffer, next, end;
};

struct ohci_dma {
    uint32_t hcca[64];
    struct endpoint_desc ep;
    struct transfer_desc td[4]; /* setup, optional data, status, tail */
    uint8_t setup[8];
    uint8_t data[32];
};

struct usb_device {
    uint8_t address, packet_size;
    bool low_speed;
};

/* Identity mapping and coherent PCI DMA on x86 let the controller use
 * these pointers as addresses. The HCCA begins on a 256-byte boundary. */
static _Alignas(256) volatile struct ohci_dma dma;
static volatile uint32_t *ohci;
static uint8_t next_address;
static bool stalled;
static struct usb_device controller;

static uint32_t reg(unsigned offset)
{
    return ohci[offset / sizeof(uint32_t)];
}

static void wr(unsigned offset, uint32_t value)
{
    ohci[offset / sizeof(uint32_t)] = value;
}

static uint16_t le16(const volatile uint8_t *p)
{
    return p[0] | ((uint16_t)p[1] << 8);
}

static void td_set(unsigned index, uint32_t flags, const volatile uint8_t *buf,
                   uint8_t len)
{
    dma.td[index].control = TD_NOT_ACCESSED | flags;
    dma.td[index].buffer = len ? pad_physical(buf) : 0;
    dma.td[index].next = pad_physical(&dma.td[index + 1]);
    dma.td[index].end = len ? pad_physical(buf + len - 1) : 0;
}

/* Length zero for an OUT request, otherwise the returned byte count. */
static int control(struct usb_device dev, uint8_t type, uint8_t request,
                   uint16_t value, uint16_t index, uint8_t length)
{
    if (stalled || length > sizeof(dma.data)) {
        return -1;
    }

    dma.setup[0] = type;
    dma.setup[1] = request;
    dma.setup[2] = value;
    dma.setup[3] = value >> 8;
    dma.setup[4] = index;
    dma.setup[5] = index >> 8;
    dma.setup[6] = length;
    dma.setup[7] = 0;

    td_set(0, TD_DATA0 | TD_NO_INTERRUPT, dma.setup, sizeof(dma.setup));
    if (length) {
        td_set(1, TD_DATA1 | TD_IN | TD_ALLOW_SHORT | TD_NO_INTERRUPT,
               dma.data, length);
    }
    unsigned status_td = length ? 2 : 1;
    td_set(status_td, TD_DATA1 | (type & 0x80 ? TD_OUT : TD_IN), 0, 0);
    dma.ep.control = dev.address | ((uint32_t)dev.packet_size << 16) |
                     (dev.low_speed ? ED_LOW_SPEED : 0);
    dma.ep.tail = pad_physical(&dma.td[status_td + 1]);
    dma.ep.head = pad_physical(&dma.td[0]);
    dma.ep.next = 0;

    wr(OHCI_IRQ_STATUS, OHCI_IRQ_WRITEBACK);
    wr(OHCI_CONTROL_HEAD, pad_physical(&dma.ep));
    wr(OHCI_CONTROL_CURRENT, 0);
    wr(OHCI_CONTROL, OHCI_OPERATIONAL | OHCI_CONTROL_ENABLE);
    wr(OHCI_COMMAND, OHCI_CONTROL_FILLED);

    uint32_t start = timer_ticks();
    while (timer_ticks() - start < USB_TIMEOUT_MS) {
        uint32_t irq = reg(OHCI_IRQ_STATUS);
        if (irq & OHCI_IRQ_UNRECOVERABLE) {
            break;
        }
        if (irq & OHCI_IRQ_WRITEBACK) {
            wr(OHCI_CONTROL, OHCI_OPERATIONAL);
            if ((dma.ep.head & ED_HALTED) ||
                (dma.td[status_td].control >> 28) != 0) {
                return -1;
            }
            if (!length || dma.td[1].buffer == 0) {
                return length;
            }
            uintptr_t next = dma.td[1].buffer;
            uintptr_t first = pad_physical(dma.data);
            return next >= first && next - first < length ? (int)(next - first) : -1;
        }
        sched_sleep(1);
    }

    /* Failed transfers may still have DMA in progress. Reclaim the
     * descriptors after a controller reset, when the caller retries. */
    wr(OHCI_CONTROL, OHCI_SUSPEND);
    stalled = true;
    return -1;
}

static int descriptor(struct usb_device dev, uint8_t kind, uint8_t length)
{
    return control(dev, 0x80, USB_GET_DESCRIPTOR, (uint16_t)kind << 8, 0, length);
}

static bool scan_device(bool low_speed, unsigned depth);

static bool scan_hub(struct usb_device hub, unsigned depth)
{
    if (depth == MAX_HUB_DEPTH ||
        control(hub, 0xA0, USB_GET_DESCRIPTOR, USB_DESC_HUB << 8, 0, 7) != 7 ||
        dma.data[1] != USB_DESC_HUB) {
        return false;
    }
    unsigned ports = dma.data[2];
    bool switches_power = (le16(dma.data + 3) & 3) < 2;
    unsigned power_ms = 2u * dma.data[5];
    if (ports > MAX_HUB_PORTS) {
        ports = MAX_HUB_PORTS;
    }
    for (unsigned port = 1; switches_power && port <= ports; port++) {
        if (control(hub, 0x23, USB_SET_FEATURE, USB_PORT_POWER, port, 0) < 0) {
            return false;
        }
    }
    sched_sleep(power_ms + 100); /* USB hub port debounce */

    for (unsigned port = 1; port <= ports && !stalled; port++) {
        if (control(hub, 0xA3, USB_GET_STATUS, 0, port, 4) != 4 ||
            !(le16(dma.data) & PORT_CONNECTED) ||
            control(hub, 0x23, USB_SET_FEATURE, USB_PORT_RESET, port, 0) < 0) {
            continue;
        }
        uint32_t start = timer_ticks();
        do {
            if (control(hub, 0xA3, USB_GET_STATUS, 0, port, 4) != 4) {
                break;
            }
            uint16_t status = le16(dma.data);
            if ((status & (PORT_RESET | PORT_ENABLED | PORT_CONNECTED)) ==
                (PORT_ENABLED | PORT_CONNECTED)) {
                control(hub, 0x23, USB_CLEAR_FEATURE, USB_C_PORT_RESET, port, 0);
                sched_sleep(10); /* reset recovery */
                if (scan_device(status & PORT_LOW_SPEED, depth + 1)) {
                    return true;
                }
                break;
            }
            sched_sleep(1);
        } while (timer_ticks() - start < USB_TIMEOUT_MS);
        control(hub, 0x23, USB_CLEAR_FEATURE, USB_PORT_ENABLE, port, 0);
    }
    return false;
}

static bool scan_device(bool low_speed, unsigned depth)
{
    struct usb_device dev = { .packet_size = 8, .low_speed = low_speed };
    if (next_address > 127 || descriptor(dev, USB_DESC_DEVICE, 8) != 8 ||
        dma.data[1] != USB_DESC_DEVICE) {
        return false;
    }
    uint8_t device_class = dma.data[4];
    uint8_t packet_size = dma.data[7];
    if (packet_size != 8 && packet_size != 16 &&
        packet_size != 32 && packet_size != 64) {
        return false;
    }
    dev.packet_size = packet_size;
    if (control(dev, 0, USB_SET_ADDRESS, next_address, 0, 0) < 0) {
        return false;
    }
    dev.address = next_address++;
    sched_sleep(2); /* SET_ADDRESS recovery */
    if (descriptor(dev, USB_DESC_CONFIGURATION, 9) != 9 ||
        dma.data[1] != USB_DESC_CONFIGURATION || !dma.data[5] ||
        control(dev, 0, USB_SET_CONFIGURATION, dma.data[5], 0, 0) < 0) {
        return false;
    }
    if (device_class == USB_CLASS_HUB) {
        return scan_hub(dev, depth);
    }

    if (control(dev, 0xC1, USB_GET_DESCRIPTOR, USB_DESC_XID << 8, 0, 16) != 16 ||
        dma.data[1] != USB_DESC_XID || dma.data[4] != 1 ||
        dma.data[6] != XID_INPUT_LENGTH) {
        return false;
    }
    controller = dev;
    return true;
}

static bool host_start(void)
{
    uint32_t control_reg = reg(OHCI_CONTROL);
    if ((reg(OHCI_REVISION) & 0xFF) != 0x10 ||
        control_reg & OHCI_IRQ_ROUTING) {
        return false;
    }
    wr(OHCI_IRQ_DISABLE, UINT32_MAX);
    wr(OHCI_COMMAND, OHCI_HC_RESET);
    uint32_t start = timer_ticks();
    while (reg(OHCI_COMMAND) & OHCI_HC_RESET) {
        if (timer_ticks() - start >= USB_TIMEOUT_MS) {
            return false;
        }
        sched_sleep(1);
    }
    for (unsigned i = 0; i < sizeof(dma.hcca) / sizeof(dma.hcca[0]); i++) {
        dma.hcca[i] = 0;
    }
    stalled = false;
    next_address = 1;

    uint32_t interval = reg(OHCI_FRAME_INTERVAL);
    uint32_t fi = interval & 0x3FFF;
    if (fi <= 210) {
        return false;
    }
    uint32_t max_packet = (fi - 210) * 6 / 7;
    wr(OHCI_IRQ_DISABLE, UINT32_MAX);
    wr(OHCI_IRQ_STATUS, UINT32_MAX);
    wr(OHCI_HCCA, pad_physical(dma.hcca));
    wr(OHCI_FRAME_INTERVAL, ((interval ^ OHCI_FRAME_TOGGLE) & OHCI_FRAME_TOGGLE) |
                            (max_packet << 16) | fi);
    wr(OHCI_PERIODIC_START, fi * 9 / 10);
    wr(OHCI_CONTROL, OHCI_OPERATIONAL);
    return true;
}

static bool scan_root(void)
{
    uint32_t desc = reg(OHCI_ROOT_DESC);
    unsigned ports = desc & 0xFF;
    if (ports > MAX_HUB_PORTS) {
        ports = MAX_HUB_PORTS;
    }
    if (!(desc & OHCI_NO_POWER_SWITCH)) {
        if (desc & OHCI_PER_PORT_POWER) {
            for (unsigned port = 0; port < ports; port++) {
                wr(OHCI_ROOT_PORT + 4 * port, PORT_POWERED);
            }
        } else {
            wr(OHCI_ROOT_STATUS, OHCI_GLOBAL_POWER);
        }
    }
    sched_sleep((desc >> 24) * 2 + 100);

    for (unsigned port = 0; port < ports && !stalled; port++) {
        unsigned offset = OHCI_ROOT_PORT + 4 * port;
        if (!(reg(offset) & PORT_CONNECTED)) {
            continue;
        }
        wr(offset, OHCI_PORT_RESET_CHANGE);
        wr(offset, PORT_RESET);
        uint32_t start = timer_ticks();
        do {
            uint32_t status = reg(offset);
            uint32_t ready = OHCI_PORT_RESET_CHANGE | PORT_ENABLED | PORT_CONNECTED;
            if ((status & (PORT_RESET | ready)) == ready) {
                wr(offset, OHCI_PORT_RESET_CHANGE);
                sched_sleep(10);
                if (scan_device(status & PORT_LOW_SPEED, 0)) {
                    return true;
                }
                break;
            }
            sched_sleep(1);
        } while (timer_ticks() - start < USB_TIMEOUT_MS);
        wr(offset, PORT_CONNECTED); /* write alias clears PortEnable */
    }
    return false;
}

void pad_shutdown(void)
{
    controller.address = 0;
    if (ohci) {
        wr(OHCI_CONTROL, OHCI_SUSPEND);
        wr(OHCI_HCCA, 0);
        ohci = 0;
    }
}

int pad_init(void)
{
    pad_shutdown();
    for (unsigned dev = MCPX_OHCI_FIRST; dev <= MCPX_OHCI_LAST; dev++) {
        uint32_t id = pci_read32(0, dev, 0, PCI_VENDOR_ID);
        if (id != ((MCPX_OHCI_DEVICE << 16) | NVIDIA_VENDOR)) {
            continue;
        }
        uint32_t bar = pci_bar_address(0, dev, 0, 0);
        if (!bar) {
            continue;
        }
        ohci = (volatile uint32_t *)(uintptr_t)bar;
        if (host_start()) {
            if (scan_root()) {
                return 0;
            }
        }
        pad_shutdown();
    }
    return -1;
}

bool pad_poll(struct pad_state *state)
{
    *state = (struct pad_state){0};
    if (!controller.address ||
        control(controller, 0xA1, XID_GET_REPORT, 0x0100, 0, XID_INPUT_LENGTH)
            != XID_INPUT_LENGTH ||
        dma.data[0] != 0 || dma.data[1] != XID_INPUT_LENGTH) {
        controller.address = 0;
        return false;
    }

    state->connected = true;
    state->buttons = dma.data[2];
    for (unsigned i = 0; i < 8; i++) {
        if (dma.data[4 + i] >= XID_DIGITAL_THRESHOLD) {
            state->buttons |= 1u << (8 + i);
        }
    }
    state->left_x = (int16_t)le16(dma.data + 12);
    state->left_y = (int16_t)le16(dma.data + 14);
    return true;
}
