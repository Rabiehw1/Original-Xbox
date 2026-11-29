/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Device objects and I/O request packets for titles that bring their own
 * drivers (typically USB/HID helpers linked into the XBE).
 *
 * Sources: DEVICE_OBJECT, DRIVER_OBJECT, IRP, KDEVICE_QUEUE and the
 * function signatures from XboxDev/nxdk's xboxkrnl.h; IRP queueing and
 * completion semantics from Microsoft's public WDK documentation.
 * Original code.
 *
 * nxdk does not describe IO_STACK_LOCATION, so completion routines are
 * not run: completion fills the caller's IO_STATUS_BLOCK and signals its
 * event. Device-control and file-system-control codes are not
 * implemented yet; each distinct code is logged so the next log shows
 * what a title needs.
 */
#include <stddef.h>
#include <stdint.h>

#include "ata.h"
#include "console.h"
#include "cpu.h"
#include "kheap.h"
#include "mm.h"
#include "xbox-disc-io.h"
#include "xbox-hdd-io.h"
#include "xbox-kernel.h"

#define STDCALL  __attribute__((stdcall))
#define FASTCALL __attribute__((fastcall))

#define STATUS_SUCCESS                 0x00000000u
#define STATUS_PENDING                 0x00000103u
#define STATUS_NOT_IMPLEMENTED         0xC0000002u
#define STATUS_INVALID_DEVICE_REQUEST  0xC0000010u
#define STATUS_INSUFFICIENT_RESOURCES  0xC000009Au
#define STATUS_INVALID_PARAMETER       0xC000000Du
#define STATUS_IO_DEVICE_ERROR          0xC0000185u

struct list_entry { uint32_t flink, blink; };

struct kdevice_queue {
    int16_t type;
    uint8_t size, busy;
    struct list_entry head;
};

/* nxdk DEVICE_OBJECT. */
struct device_object {
    int16_t type;
    uint16_t size;
    int32_t reference_count;
    struct driver_object *driver;
    struct device_object *mounted_or_self;
    struct irp *current_irp;
    uint32_t flags;
    void *extension;
    uint8_t device_type, start_io_flags;
    int8_t stack_size;
    uint8_t deleted_pending;
    uint32_t sector_size, alignment_requirement;
    struct kdevice_queue queue;
    uint8_t device_lock[16];   /* KEVENT */
    uint32_t start_io_key;
};

struct driver_object {
    uint32_t start_io, delete_device, dismount_volume;
    uint32_t major_function[0xE];
};

struct io_status_block { uint32_t status, information; };

/* The fields of nxdk's IRP this file touches. */
struct irp {
    int16_t type;
    uint16_t size;
    uint32_t flags;
    struct list_entry thread_list;
    struct io_status_block io_status;
    int8_t stack_count, current_location;
    uint8_t pending_returned, cancel;
    struct io_status_block *user_iosb;
    void *user_event;
    uint32_t align_overlay;     /* Overlay holds a LARGE_INTEGER */
    uint32_t overlay[2];
    uint32_t user_buffer;
    uint32_t segment_array;
    uint32_t locked_buffer_length;
    /* Tail.Overlay: DeviceQueueEntry starts the union. */
    struct list_entry queue_entry;
    uint32_t sort_key;
    uint8_t inserted;
};

_Static_assert(offsetof(struct device_object, queue) == 0x28, "DEVICE_OBJECT");
_Static_assert(offsetof(struct irp, queue_entry) == 0x3C, "IRP");

#define IRP_MUST_COMPLETE 0x80000000u   /* firmware-private flag */

/* Per-device FIFO of pending IRPs, outside the title's structures. */
#define MAX_DEVICES 32
#define MAX_PENDING 64
static struct {
    struct device_object *device;
    struct irp *pending[MAX_PENDING];
    uint32_t count;
} queues[MAX_DEVICES];

static uint32_t logged_codes[32];
static uint32_t logged_count;
static unsigned scsi_trace_count;

static void log_once(const char *what, uint32_t code)
{
    for (uint32_t i = 0; i < logged_count; i++) {
        if (logged_codes[i] == code) {
            return;
        }
    }
    if (logged_count < 32) {
        logged_codes[logged_count++] = code;
    }
    kprintf("  [kernel] unsupported %s 0x%08x\n", what, code);
}

static int queue_index(struct device_object *dev, bool create)
{
    int free = -1;
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (queues[i].device == dev) {
            return i;
        }
        if (!queues[i].device && free < 0) {
            free = i;
        }
    }
    if (create && free >= 0) {
        queues[free].device = dev;
        queues[free].count = 0;
    }
    return create ? free : -1;
}

static uint32_t STDCALL io_create_device(struct driver_object *driver,
                                         uint32_t extension_size,
                                         const void *name, uint32_t type,
                                         uint8_t exclusive,
                                         struct device_object **out)
{
    (void)name;
    (void)exclusive;
    if (!out) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t bytes = (sizeof(struct device_object) + 15u) & ~15u;
    struct device_object *dev = kmalloc(bytes + extension_size);
    if (!dev) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    uint8_t *p = (uint8_t *)dev;
    for (uint32_t i = 0; i < bytes + extension_size; i++) {
        p[i] = 0;
    }
    dev->type = 3;      /* IO_TYPE_DEVICE */
    dev->size = (uint16_t)sizeof(*dev);
    dev->reference_count = 1;
    dev->driver = driver;
    dev->mounted_or_self = dev;
    dev->extension = extension_size ? p + bytes : NULL;
    dev->device_type = (uint8_t)type;
    dev->stack_size = 1;
    dev->sector_size = 512;
    dev->queue.type = 20;   /* DeviceQueueObject */
    dev->queue.size = sizeof(dev->queue);
    dev->queue.head.flink = dev->queue.head.blink = (uint32_t)&dev->queue.head;
    *out = dev;
    return STATUS_SUCCESS;
}

static void STDCALL io_delete_device(struct device_object *dev)
{
    uint32_t flags = cpu_irq_save();
    int q = queue_index(dev, false);
    if (q >= 0) {
        queues[q].device = NULL;
    }
    cpu_irq_restore(flags);
    kfree(dev);
}

static void start_io(struct device_object *dev, struct irp *irp)
{
    dev->current_irp = irp;
    if (dev->driver && dev->driver->start_io) {
        uint32_t args[2] = { (uint32_t)dev, (uint32_t)irp };
        xbox_call_title(xbox_title_fs(), dev->driver->start_io, 2, args);
    }
}

static void STDCALL io_start_packet(struct device_object *dev, struct irp *irp,
                                    uint32_t *key)
{
    uint32_t flags = cpu_irq_save();
    if (key) {
        irp->sort_key = *key;
    }
    if (!dev->queue.busy) {
        dev->queue.busy = 1;
        cpu_irq_restore(flags);
        start_io(dev, irp);
        return;
    }
    int q = queue_index(dev, true);
    if (q < 0 || queues[q].count >= MAX_PENDING) {
        cpu_irq_restore(flags);
        kprintf("  [kernel] device queue full\n");
        irp->io_status.status = STATUS_INSUFFICIENT_RESOURCES;
        return;
    }
    queues[q].pending[queues[q].count++] = irp;
    irp->inserted = 1;
    cpu_irq_restore(flags);
}

static void STDCALL io_start_next_packet(struct device_object *dev)
{
    uint32_t flags = cpu_irq_save();
    int q = queue_index(dev, false);
    struct irp *next = NULL;
    if (q >= 0 && queues[q].count) {
        next = queues[q].pending[0];
        for (uint32_t i = 1; i < queues[q].count; i++) {
            queues[q].pending[i - 1] = queues[q].pending[i];
        }
        queues[q].count--;
        next->inserted = 0;
    }
    if (!next) {
        dev->queue.busy = 0;
        dev->current_irp = NULL;
    }
    cpu_irq_restore(flags);
    if (next) {
        start_io(dev, next);
    }
}

static void FASTCALL iof_complete_request(struct irp *irp, int8_t boost)
{
    (void)boost;
    if (irp->user_iosb) {
        *irp->user_iosb = irp->io_status;
    }
    if (irp->user_event) {
        uint32_t flags = cpu_irq_save();
        xbox_ke_signal_object(irp->user_event);
        cpu_irq_restore(flags);
    }
}

static uint32_t STDCALL io_invalid_device_request(struct device_object *dev,
                                                  struct irp *irp)
{
    (void)dev;
    irp->io_status.status = STATUS_INVALID_DEVICE_REQUEST;
    irp->io_status.information = 0;
    iof_complete_request(irp, 0);
    return STATUS_INVALID_DEVICE_REQUEST;
}

static void STDCALL io_mark_irp_must_complete(struct irp *irp)
{
    irp->flags |= IRP_MUST_COMPLETE;
}

/* 32-bit SCSI_PASS_THROUGH_DIRECT layout from Microsoft's ntddscsi.h.
 * The trace reads the fixed header only. The command's data and sense
 * buffers are not needed to identify the request. */
#define IOCTL_SCSI_PASS_THROUGH_DIRECT 0x0004d014u
#define SCSI_DIRECT_HEADER_BYTES 44u
#define SCSI_TRACE_LIMIT 12u
#define SCSI_DATA_BYTES_OFFSET 12u
#define SCSI_CDB_OFFSET 28u

static void trace_scsi_direct(uint32_t file, uint32_t in, uint32_t in_len,
                              uint32_t out_len)
{
    uint8_t header[SCSI_DIRECT_HEADER_BYTES];
    uint32_t flags = cpu_irq_save();
    unsigned sequence = scsi_trace_count;
    if (sequence <= SCSI_TRACE_LIMIT) {
        scsi_trace_count++;
    }
    bool readable = sequence < SCSI_TRACE_LIMIT && in_len >= sizeof(header) &&
                    mm_ram_range_present(in, sizeof(header));
    const char *target = xbox_disc_is_handle(file) ? "ATAPI DVD" : "unknown";
    if (readable) {
        const uint8_t *input = (const uint8_t *)in;
        for (unsigned i = 0; i < sizeof(header); i++) {
            header[i] = input[i];
        }
    }
    cpu_irq_restore(flags);
    if (sequence >= SCSI_TRACE_LIMIT) {
        if (sequence == SCSI_TRACE_LIMIT) {
            kprintf("  [kernel] SCSI direct trace limit reached\n");
        }
        return;
    }

    if (!readable) {
        kprintf("  [kernel] SCSI direct: device=%s handle=%08x "
                "unreadable or short header in=%u out=%u\n",
                target, file, in_len, out_len);
        return;
    }
    unsigned length = header[0] | (unsigned)header[1] << 8;
    unsigned cdb_length = header[6];
    if (length != sizeof(header) ||
        cdb_length > sizeof(header) - SCSI_CDB_OFFSET) {
        kprintf("  [kernel] SCSI direct: device=%s handle=%08x "
                "invalid header=%u cdb-length=%u in=%u out=%u\n",
                target, file, length, cdb_length, in_len, out_len);
        return;
    }

    static const char hex[] = "0123456789abcdef";
    char cdb[(SCSI_DIRECT_HEADER_BYTES - SCSI_CDB_OFFSET) * 3];
    /* Zero leaves the command length unknown. Dump only the fixed
     * command field from the header already copied from guest RAM. */
    unsigned trace_length = cdb_length ? cdb_length : sizeof(header) - SCSI_CDB_OFFSET;
    for (unsigned i = 0; i < trace_length; i++) {
        uint8_t byte = header[SCSI_CDB_OFFSET + i];
        cdb[3 * i] = hex[byte >> 4];
        cdb[3 * i + 1] = hex[byte & 15];
        cdb[3 * i + 2] = ' ';
    }
    cdb[3 * trace_length - 1] = 0;
    const uint8_t *data_bytes = header + SCSI_DATA_BYTES_OFFSET;
    uint32_t bytes = (uint32_t)data_bytes[0] | (uint32_t)data_bytes[1] << 8 |
                     (uint32_t)data_bytes[2] << 16 | (uint32_t)data_bytes[3] << 24;
    const char *direction = header[8] == 0 ? "out" :
                            header[8] == 1 ? "in" :
                            header[8] == 2 ? "unspecified" : "unknown";
    kprintf("  [kernel] SCSI direct: device=%s handle=%08x path=%u target=%u lun=%u "
            "direction=%s bytes=%u cdb-length=%u %s=%s\n",
            target, file, header[3], header[4], header[5], direction, bytes,
            cdb_length, cdb_length ? "cdb" : "raw-cdb", cdb);
}

static bool dvd_auth_request(uint32_t in, uint32_t in_len, uint32_t file,
                             uint32_t *destination)
{
    static const uint8_t expected_cdb[] = {0x5A, 0, 0x3E, 0, 0, 0, 0, 0,
                                           ATAPI_DVD_AUTH_BYTES, 0};
    uint32_t flags = cpu_irq_save();
    bool matches = false;
    if (in_len >= SCSI_DIRECT_HEADER_BYTES &&
        mm_ram_range_present(in, SCSI_DIRECT_HEADER_BYTES) &&
        xbox_disc_is_handle(file)) {
        const uint8_t *p = (const uint8_t *)in;
        unsigned i = 0;
        while (i < sizeof(expected_cdb) && p[SCSI_CDB_OFFSET + i] == expected_cdb[i]) {
            i++;
        }
        matches = i == sizeof(expected_cdb) &&
                  (p[0] | (unsigned)p[1] << 8) == SCSI_DIRECT_HEADER_BYTES &&
                  !p[3] && !p[4] && !p[5] &&
                  (!p[6] || p[6] == sizeof(expected_cdb)) && p[8] == 1;
        if (matches) {
            uint32_t bytes = (uint32_t)p[12] | (uint32_t)p[13] << 8 |
                             (uint32_t)p[14] << 16 | (uint32_t)p[15] << 24;
            *destination = bytes >= ATAPI_DVD_AUTH_BYTES ?
                           (uint32_t)p[20] | (uint32_t)p[21] << 8 |
                           (uint32_t)p[22] << 16 | (uint32_t)p[23] << 24 : 0;
        }
    }
    cpu_irq_restore(flags);
    return matches;
}

/* MODE PARAMETER HEADER(10) and Xbox DVDX2_AUTHENTICATION_PAGE.
 * The virtual game partition is already selected on a mounted XDVDFS
 * image. Expose that media state using the compatibility fields
 * documented by Cxbx-Reloaded's public DVDX2 ABI. */
static void emulated_dvd_auth_page(uint8_t page[ATAPI_DVD_AUTH_BYTES])
{
    enum { MODE_HEADER_BYTES = 8, PAGE_HEADER_BYTES = 2 };
    for (unsigned i = 0; i < ATAPI_DVD_AUTH_BYTES; i++) {
        page[i] = 0;
    }
    page[1] = ATAPI_DVD_AUTH_BYTES - 2;
    page[MODE_HEADER_BYTES] = 0x3e;
    page[MODE_HEADER_BYTES + 1] = ATAPI_DVD_AUTH_BYTES -
                                  MODE_HEADER_BYTES - PAGE_HEADER_BYTES;
    page[MODE_HEADER_BYTES + 2] = 1; /* Xbox game partition selected */
    page[MODE_HEADER_BYTES + 3] = 1; /* Control data valid in the virtual view */
    page[MODE_HEADER_BYTES + 4] = 1; /* Game partition accessible */
}

static uint32_t read_dvd_auth_page(uint32_t destination)
{
    uint32_t flags = cpu_irq_save();
    bool writable = mm_ram_range_writable(destination, ATAPI_DVD_AUTH_BYTES);
    cpu_irq_restore(flags);
    if (!writable) {
        return STATUS_INVALID_PARAMETER;
    }

    uint8_t page[ATAPI_DVD_AUTH_BYTES], sense[3];
    enum ata_result result = atapi_read_dvd_auth(page, sense);
    bool emulated = MEMPROFILE_EMULATOR && result == ATA_IO_ERROR &&
                    sense[0] == 0x05 && sense[1] == 0x24 && sense[2] == 0;
    if (emulated) {
        emulated_dvd_auth_page(page);
    } else if (result != ATA_OK) {
        kprintf("  [kernel] DVD page 3e unavailable: %s sense=%02x/%02x/%02x\n",
                ata_result_string(result), sense[0], sense[1], sense[2]);
        return STATUS_IO_DEVICE_ERROR;
    }
    unsigned offset = 8 + ((unsigned)page[6] << 8 | page[7]);
    if (offset > sizeof(page) - 2 || (page[offset] & 0x7f) != 0x3E ||
        page[offset + 1] < 1 || page[offset + 1] > sizeof(page) - offset - 2) {
        kprintf("  [kernel] DVD drive returned an invalid page 3e response\n");
        return STATUS_IO_DEVICE_ERROR;
    }

    flags = cpu_irq_save();
    writable = mm_ram_range_writable(destination, sizeof(page));
    if (writable) {
        uint8_t *output = (uint8_t *)destination;
        for (unsigned i = 0; i < sizeof(page); i++) {
            output[i] = page[i];
        }
    }
    cpu_irq_restore(flags);
    if (writable) {
        kprintf("  [kernel] DVD page 3e returned by %s\n",
                emulated ? "XDVDFS image compatibility path" : "ATAPI drive");
    }
    return writable ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

/* Report the result in the caller's SCSI_PASS_THROUGH_DIRECT header the
 * way a Windows-style port driver does: ScsiStatus (offset 2) is 0 for
 * GOOD or 2 for CHECK CONDITION, and DataTransferLength (offset 12) is
 * the number of bytes actually transferred. */
static void complete_scsi_direct(uint32_t in, bool ok, uint32_t bytes)
{
    uint32_t flags = cpu_irq_save();
    if (mm_ram_range_writable(in, SCSI_DIRECT_HEADER_BYTES)) {
        uint8_t *p = (uint8_t *)in;
        p[2] = ok ? 0x00 : 0x02;
        p[12] = (uint8_t)bytes;
        p[13] = (uint8_t)(bytes >> 8);
        p[14] = (uint8_t)(bytes >> 16);
        p[15] = (uint8_t)(bytes >> 24);
    }
    cpu_irq_restore(flags);
}

static uint32_t STDCALL nt_device_io_control_file(uint32_t file, uint32_t event,
                                                  uint32_t apc, uint32_t apc_ctx,
                                                  struct io_status_block *iosb,
                                                  uint32_t code, uint32_t in,
                                                  uint32_t in_len, uint32_t out,
                                                  uint32_t out_len)
{
    (void)apc_ctx; (void)out;
    uint32_t status = STATUS_INVALID_DEVICE_REQUEST;
    uint32_t destination;
    uint32_t hdd_status, hdd_information;
    if (!event && !apc &&
        xbox_hdd_device_control(file, code, (void *)out, out_len, &hdd_status,
                                &hdd_information)) {
        if (iosb) {
            iosb->status = hdd_status;
            iosb->information = hdd_information;
        }
        return hdd_status;
    }
    if (code == IOCTL_SCSI_PASS_THROUGH_DIRECT) {
        trace_scsi_direct(file, in, in_len, out_len);
        if (!event && !apc && !out_len && dvd_auth_request(in, in_len, file, &destination)) {
            status = read_dvd_auth_page(destination);
            complete_scsi_direct(in, status == STATUS_SUCCESS,
                                 status == STATUS_SUCCESS ?
                                 ATAPI_DVD_AUTH_BYTES : 0);
            kprintf("  [kernel] SCSI direct completed: scsi-status=%02x "
                    "transferred=%u status=%08x\n",
                    status == STATUS_SUCCESS ? 0 : 2,
                    status == STATUS_SUCCESS ? ATAPI_DVD_AUTH_BYTES : 0, status);
        }
    }
    if (status == STATUS_INVALID_DEVICE_REQUEST) {
        log_once("device control code", code);
    }
    if (iosb) {
        iosb->status = status;
        iosb->information = 0;
    }
    return status;
}

static uint32_t STDCALL nt_fs_control_file(uint32_t file, uint32_t event,
                                           uint32_t apc, uint32_t apc_ctx,
                                           struct io_status_block *iosb,
                                           uint32_t code, uint32_t in,
                                           uint32_t in_len, uint32_t out,
                                           uint32_t out_len)
{
    (void)event; (void)apc; (void)apc_ctx;
    (void)in; (void)in_len; (void)out; (void)out_len;
    uint32_t hdd_status;
    if (xbox_hdd_fs_control(file, code, &hdd_status)) {
        if (iosb) {
            iosb->status = hdd_status;
            iosb->information = 0;
        }
        return hdd_status;
    }
    log_once("file system control code", code);
    if (iosb) {
        iosb->status = STATUS_INVALID_DEVICE_REQUEST;
        iosb->information = 0;
    }
    return STATUS_INVALID_DEVICE_REQUEST;
}

void xbox_io_finish(void)
{
    for (int i = 0; i < MAX_DEVICES; i++) {
        queues[i].device = NULL;
        queues[i].count = 0;
    }
    logged_count = 0;
    scsi_trace_count = 0;
}

uint32_t xbox_io_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 65:  return (uint32_t)io_create_device;
    case 68:  return (uint32_t)io_delete_device;
    case 74:  return (uint32_t)io_invalid_device_request;
    case 81:  return (uint32_t)io_start_next_packet;
    case 83:  return (uint32_t)io_start_packet;
    case 87:  return (uint32_t)iof_complete_request;
    case 196: return (uint32_t)nt_device_io_control_file;
    case 200: return (uint32_t)nt_fs_control_file;
    case 359: return (uint32_t)io_mark_irp_must_complete;
    default:  return 0;
    }
}
