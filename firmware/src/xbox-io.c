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
 * event. Unsupported device and file system control codes are logged.
 */
#include <stddef.h>
#include <stdint.h>

#include "ata.h"
#include "console.h"
#include "cpu.h"
#include "kheap.h"
#include "mm.h"
#include "disc-volume.h"
#include "host-options.h"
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
#define STATUS_NO_MEDIA_IN_DEVICE      0xC0000013u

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
#define SCSI_DATA_BYTES_OFFSET 12u
#define SCSI_CDB_OFFSET 28u

/* Keep the original CDB even if a response overlaps the caller's buffer. */
struct scsi_trace {
    uint8_t header[SCSI_DIRECT_HEADER_BYTES];
    bool readable, check;
    uint8_t sense[3];
    unsigned sequence, transferred;
    /* Retain short data-in replies only until IOCTL completion. */
    uint8_t expected[64];
    uint32_t destination;
    unsigned compared;
    bool immediate;
};

/* Force a fresh read of every guest byte, even after a mismatch. */
static bool scsi_copy_matches(const struct scsi_trace *t)
{
    const volatile uint8_t *guest = (const volatile uint8_t *)t->destination;
    unsigned diff = 0;
    for (unsigned i = 0; i < t->compared; i++) {
        diff |= guest[i] ^ t->expected[i];
    }
    return diff == 0;
}

static unsigned scsi_sequence = 1;

static void trace_scsi_direct(uint32_t file, const struct scsi_trace *t, uint32_t status)
{
    const uint8_t *header = t->header;
    const char *target = !xbox_disc_is_handle(file) ? "unknown" :
                         disc_volume_is_virtual() ? "virtual volume" : "ATAPI DVD";
    if (!t->readable) {
        kprintf("  [kernel] SCSI direct: seq=%u handle=%08x short or unreadable header "
                "status=%08x\n", t->sequence, file, status);
        return;
    }
    unsigned cdb_length = header[6];
    static const char hex[] = "0123456789abcdef";
    char cdb[(SCSI_DIRECT_HEADER_BYTES - SCSI_CDB_OFFSET) * 3];
    unsigned trace_length = cdb_length && cdb_length <= 16 ? cdb_length : 12;
    const uint8_t *cmd = header + SCSI_CDB_OFFSET;
    unsigned length = 0;
    const char *field = "allocation";
    switch (cmd[0]) {
    case 0x03: length = cmd[4]; break;
    case 0x12: length = cmd[3] << 8 | cmd[4]; break;
    case 0x55: field = "parameter-length"; length = cmd[7] << 8 | cmd[8]; break;
    case 0x43: case 0x46: case 0x4a: case 0x51: case 0x5a:
        length = cmd[7] << 8 | cmd[8];
        break;
    case 0xad: length = cmd[8] << 8 | cmd[9]; break;
    default: field = "allocation-na"; break;
    }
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
            "direction=%s requested=%u transferred=%u scsi=%02x status=%08x "
            "seq=%u %s=%u sense-valid=%u sense=%02x/%02x/%02x cdb-length=%u %s=%s\n",
            target, file, header[3], header[4], header[5], direction, bytes, t->transferred,
            status || t->check ? 2u : 0u, status, t->sequence, field, length,
            t->check, t->sense[0], t->sense[1], t->sense[2], cdb_length,
            cdb_length ? "cdb" : "raw-cdb", cdb);
}

/* Report the result in the caller's SCSI_PASS_THROUGH_DIRECT header the
 * way a Windows-style port driver does: ScsiStatus (offset 2) is 0 for
 * GOOD or 2 for CHECK CONDITION, and DataTransferLength (offset 12) is
 * the number of bytes actually transferred. */
static void complete_scsi_direct(uint32_t in, uint32_t in_len, bool ok, uint32_t bytes,
                                 const uint8_t *sense)
{
    uint32_t flags = cpu_irq_save();
    if (in_len >= SCSI_DIRECT_HEADER_BYTES && mm_ram_range_writable(in, SCSI_DIRECT_HEADER_BYTES)) {
        uint8_t *p = (uint8_t *)in;
        p[2] = ok ? 0x00 : 0x02;
        __builtin_memcpy(p + SCSI_DATA_BYTES_OFFSET, &bytes, 4);
        /* SenseInfoOffset is relative to the in-place pass-through header. */
        uint32_t offset;
        __builtin_memcpy(&offset, p + 24, 4);
        unsigned room = p[7] < 18 ? p[7] : 18;
        p[7] = 0;
        if (sense && room && offset >= SCSI_DIRECT_HEADER_BYTES &&
            offset <= in_len - room && offset <= UINT32_MAX - in &&
            mm_ram_range_writable(in + offset, room)) {
            uint8_t response[18] = {0x70, 0, sense[0], 0, 0, 0, 0, 10,
                                    0, 0, 0, 0, sense[1], sense[2]};
            __builtin_memcpy(p + offset, response, room);
            p[7] = room;
        }
    }
    cpu_irq_restore(flags);
}

static uint32_t dvd_scsi_direct(uint32_t in, uint32_t in_len, struct scsi_trace *trace)
{
    unsigned flags = cpu_irq_save();
    if (in_len < SCSI_DIRECT_HEADER_BYTES || !mm_ram_range_writable(in, SCSI_DIRECT_HEADER_BYTES)) {
        cpu_irq_restore(flags);
        return STATUS_INVALID_PARAMETER;
    }
    const uint8_t *p = trace->header;
    bool select = p[SCSI_CDB_OFFSET] == 0x55;
    if ((select && !host_options_present()) || !trace->readable || (p[0] | p[1] << 8) != SCSI_DIRECT_HEADER_BYTES ||
        p[3] || p[4] || p[5] || p[6] > 12 || (select ? p[8] != 0 : p[8] != 1) ||
        ((select || p[SCSI_CDB_OFFSET] == 0x5a) && p[6] && p[6] != 10 && p[6] != 12)) {
        cpu_irq_restore(flags);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    uint8_t packet[12] = {0};
    /* Some Xbox callers omit CdbLength but supply a full ATAPI packet. */
    for (unsigned i = 0; i < (p[6] ? p[6] : 12u); i++) {
        packet[i] = p[SCSI_CDB_OFFSET + i];
    }
    uint32_t bytes, destination;
    __builtin_memcpy(&bytes, p + 12, 4);
    __builtin_memcpy(&destination, p + 20, 4);
    trace->destination = destination;
    if (packet[0] == 0x5a) {
        unsigned allocation = packet[7] << 8 | packet[8];
        if (bytes > allocation) {
            bytes = allocation;
        }
        packet[7] = bytes >> 8;
        packet[8] = bytes;
    } else if (select) {
        unsigned list = packet[7] << 8 | packet[8];
        if (list > bytes) {
            cpu_irq_restore(flags);
            return STATUS_INVALID_PARAMETER;
        }
        bytes = list;
    }
    bool valid = !bytes || (bytes <= UINT32_MAX - 4095 && bytes - 1 <= UINT32_MAX - destination &&
                 (select ? mm_ram_range_present(destination, bytes) :
                           mm_ram_range_writable(destination, bytes)));
    cpu_irq_restore(flags);
    if (!valid) {
        return STATUS_INVALID_PARAMETER;
    }
    /* Presentation describes the filesystem, not the tray. Both XISO and
     * full images have an ATAPI backing drive. Let that drive report its
     * actual media and mode pages, including unavailable control data. */
    bool disk = disc_volume_is_virtual();
#if DISK_NO_MEDIA
    /* Explicit diagnostic build only. */
    if (disk) {
        return STATUS_NO_MEDIA_IN_DEVICE;
    }
#endif
    if (disk || host_options_xgd1()) {
        switch (packet[0]) {
        case 0x03: /* REQUEST SENSE */
        case 0x12: /* INQUIRY */
        case 0x25: /* READ CAPACITY */
        case 0x46: /* GET CONFIGURATION */
        case 0x55: /* MODE SELECT (10), standard read-only pages */
        case 0x5a: /* MODE SENSE (10) */
        case 0xad: /* READ DVD STRUCTURE */
            break;
        default:
            return STATUS_INVALID_DEVICE_REQUEST;
        }
    }
    unsigned pages = (bytes + 4095) >> 12;
    uint8_t *data = pages ? mm_alloc_pages(pages) : 0;
    if (pages && !data) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (select && bytes) {
        flags = cpu_irq_save();
        if (!mm_ram_range_present(destination, bytes)) {
            cpu_irq_restore(flags);
            mm_free_pages(data, pages);
            return STATUS_INVALID_PARAMETER;
        }
        __builtin_memcpy(data, (const void *)destination, bytes);
        cpu_irq_restore(flags);
        /* Only standard mode pages may reach the drive. */
        for (unsigned i = 8; i < bytes; ) {
            bool truncated = bytes - i < 2 || data[i + 1] > bytes - i - 2;
            if (truncated || (data[i] != 1 && data[i] != 0x0e && data[i] != 0x2a)) {
                trace->check = true;
                trace->sense[0] = 5;
                trace->sense[1] = truncated ? 0x1a : 0x26;
                complete_scsi_direct(in, in_len, false, 0, trace->sense);
                mm_free_pages(data, pages);
                return STATUS_SUCCESS;
            }
            i += 2 + data[i + 1];
        }
    }
    unsigned actual = 0;
    bool check = false;
    uint8_t *sense = trace->sense;
    /* The drive's reply goes back as it is: no authentication state or
     * security data is made up here. */
    enum ata_result result = atapi_pass_through(packet, data, bytes, &actual, &check, sense);
    uint32_t status = result == ATA_OK || check ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
    if (check || result != ATA_OK || actual > bytes) {
        if (!select || actual > bytes) {
            actual = 0;
        }
        if (check) {
            kprintf("  [kernel] DVD CHECK CONDITION op=%02x sense=%02x/%02x/%02x\n",
                    packet[0], sense[0], sense[1], sense[2]);
        } else {
            status = STATUS_IO_DEVICE_ERROR;
            actual = 0;
        }
    }
    trace->check = check;
    bool page = packet[0] == 0x5a && packet[2] == 0x3e && actual >= 14 &&
                data[8] == 0x3e;
    if (page) {
        kprintf("  [kernel] DVD status: partition=%u control-valid=%u authenticated=%u category=%02x\n",
                data[10], data[11], data[12], data[13]);
        /* Only trace the status page. Never print disc control data,
         * challenge material, or unrelated guest buffers. */
        if (actual == 28 && !data[11] && !data[12]) {
            static const char hex[] = "0123456789abcdef";
            char payload[57];
            unsigned n = 28;
            for (unsigned i = 14; i < 28; i++) {
                if (data[i]) {
                    n = 14;
                    break;
                }
            }
            for (unsigned i = 0; i < n; i++) {
                payload[2 * i] = hex[data[i] >> 4];
                payload[2 * i + 1] = hex[data[i] & 15];
            }
            payload[2 * n] = 0;
            kprintf("  [DVD] seq=%u payload=%s%s\n", trace->sequence,
                    payload, n < 28 ? " (tail omitted)" : "");
        }
    }
    flags = cpu_irq_save();
    if (!select && actual && mm_ram_range_writable(destination, actual)) {
        if (actual <= sizeof(trace->expected)) {
            trace->compared = actual;
            __builtin_memcpy(trace->expected, data, actual);
        }
        for (unsigned i = 0; i < actual; i++) {
            ((uint8_t *)destination)[i] = data[i];
        }
        if (trace->compared) {
            trace->immediate = scsi_copy_matches(trace);
        }
    } else if (!select && actual) {
        actual = 0;
        status = STATUS_INVALID_PARAMETER;
    }
    trace->transferred = actual;
    complete_scsi_direct(in, in_len, status == STATUS_SUCCESS && !check, actual,
                         check ? sense : NULL);
    xbox_disc_note_dvd_status(check, status != STATUS_SUCCESS, page && !data[11]);
    xbox_disc_note_packet(packet);
    cpu_irq_restore(flags);
    if (pages) {
        mm_free_pages(data, pages);
    }
    return status;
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
    struct scsi_trace trace;
    if (code == IOCTL_SCSI_PASS_THROUGH_DIRECT) {
        trace = (struct scsi_trace){0};
        uint32_t flags = cpu_irq_save();
        trace.sequence = scsi_sequence++;
        if (in_len >= SCSI_DIRECT_HEADER_BYTES && mm_ram_range_present(in, SCSI_DIRECT_HEADER_BYTES)) {
            trace.readable = true;
            __builtin_memcpy(trace.header, (const void *)in, sizeof(trace.header));
        }
        cpu_irq_restore(flags);
        if (!event && !apc && xbox_disc_is_handle(file)) {
            status = dvd_scsi_direct(in, in_len, &trace);
        }
        if (status != STATUS_SUCCESS) {
            complete_scsi_direct(in, in_len, false, 0, NULL);
        }
        trace_scsi_direct(file, &trace, status);
    }
    if (status == STATUS_INVALID_DEVICE_REQUEST) {
        log_once("device control code", code);
    }
    if (iosb) {
        iosb->status = status;
        iosb->information = 0;
    }
    if (code == IOCTL_SCSI_PASS_THROUGH_DIRECT) {
        kprintf("  [disc] completion seq=%u in=%08x/%u out=%08x/%u "
                "data=%08x iosb=%08x status=%08x information=%u event=%08x apc=%08x\n",
                trace.sequence, in, in_len, out, out_len, trace.destination,
                (uint32_t)iosb, status, iosb ? iosb->information : 0, event, apc);
    }
    if (code == IOCTL_SCSI_PASS_THROUGH_DIRECT && trace.compared) {
        /* The pass-through header or IOSB can overlap the guest reply. */
        uint32_t flags = cpu_irq_save();
        bool readable = mm_ram_range_present(trace.destination, trace.compared);
        bool match = readable && scsi_copy_matches(&trace);
        cpu_irq_restore(flags);
        kprintf("  [kernel] SCSI copy: seq=%u bytes=%u immediate=%s final=%s\n",
                trace.sequence, trace.compared, trace.immediate ? "match" : "mismatch",
                !readable ? "unreadable" : match ? "match" : "mismatch");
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
