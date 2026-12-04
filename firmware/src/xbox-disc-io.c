/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Xbox NT file ABI from XboxDev/nxdk's xboxkrnl.h. */
#include "xbox-disc-io.h"
#include "xbox-directory.h"
#include "xbox-thread.h"
#include "xbox-sync.h"
#include "xbox-hdd-io.h"
#include "xdvdfs.h"
#include "ata.h"
#include "kapi.h"
#include "kheap.h"
#include "sched.h"
#include "mm.h"
#include "console.h"
#include "cpu.h"
#include "timer.h"
#include <stddef.h>

#define STDCALL __attribute__((stdcall))
#define STATUS_NOT_SUPPORTED 0xc00000bbu
#define STATUS_INVALID_PARAMETER 0xc000000du
#define STATUS_INVALID_HANDLE 0xc0000008u
#define STATUS_OBJECT_NAME_NOT_FOUND 0xc0000034u
#define STATUS_OBJECT_PATH_NOT_FOUND 0xc000003au
#define STATUS_NO_MEDIA_IN_DEVICE 0xc0000013u
#define STATUS_IO_DEVICE_ERROR 0xc0000185u
#define STATUS_FILE_CORRUPT_ERROR 0xc0000102u
#define STATUS_UNRECOGNIZED_VOLUME 0xc000014fu
#define STATUS_INSUFFICIENT_RESOURCES 0xc000009au
#define STATUS_END_OF_FILE 0xc0000011u
#define STATUS_TOO_MANY_OPENED_FILES 0xc000011fu
#define STATUS_NO_MORE_FILES 0x80000006u
#define STATUS_BUFFER_TOO_SMALL 0xc0000023u
#define STATUS_FILE_IS_A_DIRECTORY 0xc00000bau
#define STATUS_NOT_A_DIRECTORY 0xc0000103u
#define STATUS_ACCESS_DENIED 0xc0000022u
#define STATUS_INVALID_INFO_CLASS 0xc0000003u
#define STATUS_MEDIA_WRITE_PROTECTED 0xc00000a2u
#define STATUS_OBJECT_NAME_COLLISION 0xc0000035u
#define STATUS_SHARING_VIOLATION 0xc0000043u
#define READ_ACCESS 0x801200a9u
/* Directory or non-directory, synchronous I/O, sequential, no intermediate
 * buffering and open-for-backup: all fine for read-only disc files. */
/* FILE_OPEN_FOR_FREE_SPACE_QUERY permits opening the optical root for volume queries. */
#define DISC_OPEN_OPTIONS 0x80407Fu
#define LINK_HANDLE_BASE 0x44440000u
#define HANDLE_BASE 0x43000000u
#define DISC_HANDLE_SLOT_BITS 8
#define DISC_HANDLE_SLOTS (1u << DISC_HANDLE_SLOT_BITS)

struct object_attributes {
    uint32_t root;
    const struct ansi_string *name;
    uint32_t flags;
};

struct io_status {
    uint32_t result, bytes;
};

static uint32_t disc_blocks;
static struct kapi_mutex disc_handles_lock;
struct disc_handle {
    uint32_t handle, access, share, options;
    uint64_t position;
    bool directory;
    uint32_t entries_seen;
    unsigned pending;
    struct ansi_string *pattern;
    uint16_t nodes[64];
    struct xdvdfs_file file;
    uint8_t ops_logged;   /* first operations on each file (io trace) */
};
static struct disc_handle *files;
static uint16_t next_handle;
static bool drive_link;
static uint32_t link_handles[8];
static const char disc_target[] = "\\Device\\CdRom0";

struct disc_read {
    uint64_t offset;
    uint32_t handle, requested, transferred, status;
};
static struct read_activity {
    uint64_t bytes;
    uint32_t calls;
    struct disc_read last, incomplete;
} reads;

/* There is no guest verdict in READ DVD STRUCTURE. Remember back-to-back
 * security reads only until normal disc I/O resumes or the title changes. */
static unsigned security_reads;
static uint64_t last_security_read_ms;
enum { SECURITY_RETRY_WINDOW_MS = 5000 };

void xbox_disc_note_packet(const uint8_t packet[12])
{
    if (packet[0] != 0xad || packet[1] != 0 || packet[2] != 0xff ||
        packet[3] != 0x02 || packet[4] != 0xfd || packet[5] != 0xff ||
        packet[6] != 0xfe || packet[7] != 0) {
        security_reads = 0;
        return;
    }
    uint64_t now = timer_ticks64();
    bool retry = security_reads && now - last_security_read_ms <= SECURITY_RETRY_WINDOW_MS;
    security_reads = retry ? 2 : 1;
    last_security_read_ms = now;
}

bool xbox_disc_security_retried(void)
{
    return security_reads == 2 &&
           timer_ticks64() - last_security_read_ms <= SECURITY_RETRY_WINDOW_MS;
}

void xbox_disc_set_media(uint32_t blocks)
{
    security_reads = 0;
    reads = (struct read_activity){0};
    ata_set_cache_pages(0);
    xbox_hdd_reset();
    disc_blocks = blocks;
    drive_link = blocks != 0;
    for (unsigned i = 0; i < sizeof(link_handles) / sizeof(link_handles[0]); i++) {
        link_handles[i] = 0;
    }
    for (unsigned i = 0; files && i < DISC_HANDLE_SLOTS; i++) {
        kfree(files[i].pattern);
    }
    kfree(files);
    files = NULL;
}

static unsigned prefix(const struct ansi_string *name, const char *start)
{
    unsigned i = 0;
    for (; start[i]; i++) {
        if (i == name->length) {
            return 0;
        }
        unsigned ch = (uint8_t)name->buffer[i];
        if (ch >= 'A' && ch <= 'Z') {
            ch += 'a' - 'A';
        }
        if (ch != (unsigned)start[i]) {
            return 0;
        }
    }
    return i;
}

static bool valid_name(const struct ansi_string *name)
{
    return name && name->buffer && name->length <= name->capacity;
}

/* A device prefix must end at the name or at a path separator. */
static unsigned device_prefix(const struct ansi_string *name, const char *device)
{
    unsigned count = prefix(name, device);
    if (count && count < name->length &&
        name->buffer[count] != '\\' && name->buffer[count] != '/') {
        return 0;
    }
    return count;
}

static unsigned drive_prefix(const struct ansi_string *name)
{
    unsigned count = device_prefix(name, "\\??\\d:");
    if (!count) {
        count = device_prefix(name, "\\dosdevices\\d:");
    }
    return count ? count : device_prefix(name, "d:");
}

static struct disc_handle *get_file(uint32_t handle);

bool xbox_disc_is_handle(uint32_t handle)
{
    return get_file(handle) != NULL;
}

static struct disc_handle *get_file(uint32_t handle)
{
    if (!files || !handle) {
        return NULL;
    }
    struct disc_handle *file = &files[handle & (DISC_HANDLE_SLOTS - 1)];
    return file->handle == handle ? file : NULL;
}

/* DVD drive timing. A synchronous NtReadFile on the console waits while
 * the drive seeks and transfers, and the other threads run meanwhile
 * (Microsoft, "Synchronous and Asynchronous I/O"). Games were only ever
 * run with those waits: 007: Everything or Nothing opens its text
 * archive twice at a level start and relies on the first copy being
 * released while the drive seeks to the level data; with reads that
 * finish at once its archive pool overflows and the loader crashes.
 * The figures are public: the drive reads at 2X on the inner tracks to
 * 5X on the outer ones, 1X = 1250 KB/s, mostly 4-5X for game data
 * (AnandTech, "Also a DVD player", 2001); the Samsung drive's PC
 * counterpart (SD-616) lists 115 ms typical DVD access and its SD-604
 * 100 ms for a 1/3-stroke access. Reads that continue where the last one
 * ended, or re-read its sectors, need no seek. The drive serves one
 * request at a time. */
#define DVD_BYTES_PER_MS 5000u       /* about 4X */
#define DVD_SEEK_MIN_MS 20u
#define DVD_SEEK_SPAN_MS 130u        /* full stroke: 150 ms */
#define DVD_READ_AHEAD_BLOCKS 64u    /* part of the drive's 512 KB buffer */
static uint32_t drive_head, drive_last_start;
static uint64_t drive_free_at;
static struct { uint32_t reads, seeks; uint64_t ms; } drive_stats;

static uint32_t isqrt(uint32_t v)
{
    uint32_t r = 0;
    for (uint32_t bit = 1u << 30; bit; bit >>= 2) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
    }
    return r;
}

/* Milliseconds the drive needs for blocks [first, first + count). */
static uint32_t drive_time(uint32_t first, uint32_t count)
{
    uint32_t ms = 0;
    if (first < drive_last_start || first > drive_head + DVD_READ_AHEAD_BLOCKS) {
        uint32_t distance = first > drive_head ? first - drive_head : drive_head - first;
        uint32_t span = disc_blocks ? disc_blocks : 1;
        if (distance > span) {
            distance = span;
        }
        /* sqrt(distance / span) in thousandths, in 32-bit arithmetic */
        uint32_t ratio = (distance >> 4) * 1000u / ((span >> 4) | 1u);
        uint32_t fraction = isqrt((ratio > 1000u ? 1000u : ratio) * 1000u);
        ms = DVD_SEEK_MIN_MS + DVD_SEEK_SPAN_MS * fraction / 1000u;
        drive_stats.seeks++;
    }
    ms += (count * ATAPI_BLOCK_SIZE + DVD_BYTES_PER_MS - 1) / DVD_BYTES_PER_MS;
    drive_last_start = first;
    drive_head = first + count;
    drive_stats.reads++;
    drive_stats.ms += ms;
    return ms;
}

/* The first few reads, seeks and queries on each disc file, so a title's
 * own loader can be followed in the log: archive headers, then the reads
 * that use them. Offsets and sizes only, never file contents. */
#define IO_TRACE_PER_FILE 8u
static unsigned io_trace_lines;

static bool io_trace(struct disc_handle *file)
{
    if (file->ops_logged >= IO_TRACE_PER_FILE || io_trace_lines >= 1200) {
        return false;
    }
    if (!file->ops_logged) {
        kprintf("  [io] %08x: file size %u\n", file->handle, file->file.size);
    }
    file->ops_logged++;
    io_trace_lines++;
    return true;
}

static uint32_t finish_io(struct io_status *io, uint32_t code, uint32_t bytes)
{
    if (io) {
        io->result = code;
        io->bytes = bytes;
    }
    return code;
}

/* A path whose folder is missing: name the first folder that isn't on the
 * disc, once per folder, so a log tells a title probing for optional
 * files apart from a lookup the firmware gets wrong. */
static void report_missing_folder(const char *path, unsigned length)
{
    static unsigned reports;
    static uint32_t reported[24];
    if (reports >= sizeof(reported) / sizeof(reported[0])) {
        return;
    }
    for (unsigned end = 0; end < length; end++) {
        if (path[end] != '\\' && path[end] != '/') {
            continue;
        }
        struct xdvdfs_file found;
        bool directory;
        if (!end || xdvdfs_lookup(disc_blocks, path, end, &found, &directory) == XDVDFS_OK) {
            continue;
        }
        uint32_t hash = 2166136261u;  /* FNV-1a of the missing prefix */
        for (unsigned i = 0; i < end; i++) {
            char c = path[i];
            hash = (hash ^ (uint8_t)(c >= 'a' && c <= 'z' ? c - 32 : c)) * 16777619u;
        }
        for (unsigned i = 0; i < reports; i++) {
            if (reported[i] == hash) {
                return;
            }
        }
        reported[reports++] = hash;
        char folder[128], asked[256];
        unsigned f = end < sizeof(folder) - 1 ? end : sizeof(folder) - 1;
        unsigned a = length < sizeof(asked) - 1 ? length : sizeof(asked) - 1;
        __builtin_memcpy(folder, path, f);
        __builtin_memcpy(asked, path, a);
        folder[f] = asked[a] = 0;
        kprintf("  [kernel] disc has no folder \"%s\" (asked for \"%s\")\n", folder, asked);
        return;
    }
}

static uint32_t xdvdfs_status(enum xdvdfs_result result)
{
    switch (result) {
    case XDVDFS_OK:                  return 0;
    case XDVDFS_NO_TITLE:            return STATUS_OBJECT_NAME_NOT_FOUND;
    case XDVDFS_PATH_NOT_FOUND:      return STATUS_OBJECT_PATH_NOT_FOUND;
    case XDVDFS_FORMAT:              return STATUS_FILE_CORRUPT_ERROR;
    case XDVDFS_UNRECOGNIZED_VOLUME: return STATUS_UNRECOGNIZED_VOLUME;
    case XDVDFS_IO:                  return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_NOT_SUPPORTED;
}

static uint32_t open_file_locked(uint32_t *handle, uint32_t access,
                                  const struct object_attributes *object,
                                  struct io_status *io, uint32_t share,
                                  uint32_t options)
{
    if (!handle || !io || !object || !valid_name(object->name) ||
        (share & ~7u) || (options & 0x41u) == 0x41u) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    /* Read attributes/data, read control, synchronize and generic read. */
    if (access & (0x500d0116u)) {
        return finish_io(io, STATUS_MEDIA_WRITE_PROTECTED, 0);
    }
    if ((access & ~READ_ACCESS) || (options & ~DISC_OPEN_OPTIONS)) {
        return finish_io(io, STATUS_NOT_SUPPORTED, 0);
    }
    if (!disc_blocks) {
        return finish_io(io, STATUS_NO_MEDIA_IN_DEVICE, 0);
    }
    const struct ansi_string *name = object->name;
    unsigned skip = 0;
    struct disc_handle *root = NULL;
    if (object->root) {
        root = get_file(object->root);
        if (!root) {
            return finish_io(io, STATUS_INVALID_HANDLE, 0);
        }
        if (!root->directory) {
            return finish_io(io, STATUS_NOT_A_DIRECTORY, 0);
        }
        if (!name->length || name->buffer[0] == '\\' || name->buffer[0] == '/') {
            return finish_io(io, STATUS_INVALID_PARAMETER, 0);
        }
    } else {
        skip = device_prefix(name, "\\device\\cdrom0");
        if (!skip && drive_link) {
            skip = drive_prefix(name);
        }
        if (!skip) {
            return finish_io(io, STATUS_OBJECT_NAME_NOT_FOUND, 0);
        }
    }

    if (!files) {
        files = kzalloc(DISC_HANDLE_SLOTS * sizeof(*files));
        if (!files) {
            return finish_io(io, STATUS_INSUFFICIENT_RESOURCES, 0);
        }
    }
    unsigned i = 0;
    while (i < DISC_HANDLE_SLOTS && files[i].handle) {
        i++;
    }
    if (i == DISC_HANDLE_SLOTS) {
        return finish_io(io, STATUS_TOO_MANY_OPENED_FILES, 0);
    }
    struct disc_handle *file = &files[i];
    enum xdvdfs_result result =
        root ? xdvdfs_lookup_at(disc_blocks, &root->file, name->buffer, name->length,
                                &file->file, &file->directory) :
               xdvdfs_lookup(disc_blocks, name->buffer + skip, name->length - skip,
                             &file->file, &file->directory);
    if (result != XDVDFS_OK) {
        if (result == XDVDFS_PATH_NOT_FOUND && !root) {
            report_missing_folder(name->buffer + skip, name->length - skip);
        }
        return finish_io(io, xdvdfs_status(result), 0);
    }
    if ((options & 1) && !file->directory) {
        return finish_io(io, STATUS_NOT_A_DIRECTORY, 0);
    }
    if ((options & 0x40) && file->directory) {
        return finish_io(io, STATUS_FILE_IS_A_DIRECTORY, 0);
    }
    file->pending = file->directory && file->file.size ? 1 : 0;
    file->entries_seen = 0;
    file->nodes[0] = 0;
    /* Extent identity is sufficient for nonempty read-only files. Empty
     * files can share an extent, so avoid conflating their share modes. */
    for (unsigned j = 0; file->file.size && j < DISC_HANDLE_SLOTS; j++) {
        const struct disc_handle *other = &files[j];
        if (other->handle && other->directory == file->directory &&
            file->file.lba == other->file.lba && file->file.size == other->file.size &&
            (((access & 0x80000021u) && !(other->share & 1)) ||
             ((other->access & 0x80000021u) && !(share & 1)))) {
            return finish_io(io, STATUS_SHARING_VIOLATION, 0);
        }
    }
    file->position = 0;
    file->access = access;
    file->share = share;
    file->options = options;
    file->ops_logged = 0;
    files[i].handle = HANDLE_BASE | ((uint32_t)++next_handle << DISC_HANDLE_SLOT_BITS) | i;
    *handle = files[i].handle;
    return finish_io(io, 0, 1); /* FILE_OPENED */
}

static uint32_t close_file_locked(uint32_t handle)
{
    uint32_t status;
    if (xbox_thread_close(handle, &status) || xbox_sync_close(handle, &status)) {
        return status;
    }
    if ((handle & 0xffff0000u) == LINK_HANDLE_BASE) {
        uint32_t *link = &link_handles[handle & 7];
        if (*link != handle) {
            return STATUS_INVALID_HANDLE;
        }
        *link = 0;
        return 0;
    }
    struct disc_handle *file = get_file(handle);
    if (!file) {
        return STATUS_INVALID_HANDLE;
    }
    if (file->ops_logged && io_trace_lines < 1200) {
        io_trace_lines++;
        kprintf("  [io] %08x: closed at %u ms, task %u\n", handle, timer_ticks(),
                sched_current_id());
    }
    kfree(file->pattern);
    file->pattern = NULL;
    file->handle = 0;
    return 0;
}

static uint32_t read_disc(struct disc_handle *file, struct disc_read *read,
                          struct io_status *io, void *out, const int64_t *offset)
{
    if (!io || (read->requested && !out) ||
        (offset && (*offset < -2 || *offset == -1))) {
        return STATUS_INVALID_PARAMETER;
    }
    read->offset = offset && *offset != -2 ? (uint64_t)*offset : file->position;
    if (file->directory) {
        return STATUS_FILE_IS_A_DIRECTORY;
    }
    if (!(file->access & 0x80000001u)) {
        return STATUS_ACCESS_DENIED;
    }
    if (!read->requested) {
        return 0;
    }
    if (read->offset >= file->file.size) {
        return STATUS_END_OF_FILE;
    }
    uint32_t left = file->file.size - read->offset;
    uint32_t count = read->requested < left ? read->requested : left;
    enum xbe_read_result result = xdvdfs_read(&file->file, read->offset, out, count);
    if (result != XBE_READ_OK) {
        return result == XBE_READ_IO ? STATUS_IO_DEVICE_ERROR : STATUS_FILE_CORRUPT_ERROR;
    }
    file->position = read->offset + count;
    read->transferred = count;
    return 0;
}

static uint32_t read_file_locked(uint32_t handle, struct io_status *io, void *out,
                                 uint32_t size, const int64_t *offset,
                                 bool overlapped, uint64_t *done_at)
{
    struct disc_handle *file = get_file(handle);
    if (!file) {
        return finish_io(io, STATUS_INVALID_HANDLE, 0);
    }
    struct disc_read read = { .handle = handle, .requested = size };
    read.status = read_disc(file, &read, io, out, offset);
    /* Check large reads against a second, sector-by-sector read (the
     * slow PIO path): a wrong directory read would stay invisible until a
     * lookup misses. Diagnostics, first 24 large reads only. */
    static unsigned verified;
    if (read.transferred >= 32768 && verified < 24) {
        verified++;
        static uint8_t *sector;
        if (!sector) {
            sector = kmalloc(ATAPI_BLOCK_SIZE);
        }
        uint32_t base = file->file.volume_start + file->file.lba;
        uint32_t bad_at = UINT32_MAX, sum = 0;
        for (uint32_t done = 0; sector && done < read.transferred && bad_at == UINT32_MAX;) {
            uint64_t pos = read.offset + done;
            uint32_t skip = (uint32_t)(pos % ATAPI_BLOCK_SIZE);
            uint32_t n = ATAPI_BLOCK_SIZE - skip;
            if (n > read.transferred - done) {
                n = read.transferred - done;
            }
            if (atapi_read_block(base + (uint32_t)(pos / ATAPI_BLOCK_SIZE), sector) != ATA_OK) {
                bad_at = done;
                break;
            }
            for (uint32_t k = 0; k < n; k++) {
                uint8_t v = ((const uint8_t *)out)[done + k];
                sum = sum * 31 + v;
                if (v != sector[skip + k]) {
                    bad_at = done + k;
                    break;
                }
            }
            done += n;
        }
        if (bad_at == UINT32_MAX) {
            kprintf("  [io] %08x: verify %u bytes at %u: ok (hash %08x)\n", handle,
                    read.transferred, (uint32_t)read.offset, sum);
        } else {
            kprintf("  [io] %08x: verify %u bytes at %u: MISMATCH at +%u\n", handle,
                    read.transferred, (uint32_t)read.offset, bad_at);
        }
    }
    uint32_t drive_ms = 0;
    if (read.transferred) {
        uint32_t base = file->file.volume_start + file->file.lba;
        uint32_t first = base + (uint32_t)(read.offset / ATAPI_BLOCK_SIZE);
        uint32_t last = base + (uint32_t)((read.offset + read.transferred - 1) /
                                          ATAPI_BLOCK_SIZE);
        drive_ms = drive_time(first, last - first + 1);
        uint64_t now = timer_ticks64();
        uint64_t start = drive_free_at > now ? drive_free_at : now;
        drive_free_at = start + drive_ms;
        *done_at = drive_free_at;
    }
    if (io_trace(file)) {
        kprintf("  [io] %08x: read %u at %u -> %u, status %08x, buffer %08x, "
                "%u ms, task %u, drive %u ms%s\n", handle, size, (uint32_t)read.offset,
                read.transferred, read.status, (uint32_t)(uintptr_t)out,
                timer_ticks(), sched_current_id(), drive_ms,
                overlapped ? " (overlapped)" : "");
        /* Small records (a level's descriptor, a table) name the files a
         * loader goes on to open: print their readable runs. Data files
         * only; an executable is never read through here. */
        if (read.transferred && read.transferred <= 4096 && read.offset >= 16) {
            const uint8_t *d = out;
            char run[72];
            unsigned n = 0, printed = 0;
            for (uint32_t i = 0; i <= read.transferred && printed < 24; i++) {
                uint8_t ch = i < read.transferred ? d[i] : 0;
                if (ch >= 0x20 && ch < 0x7f && n < sizeof(run) - 1) {
                    run[n++] = (char)ch;
                    continue;
                }
                if (n >= 4) {
                    run[n] = 0;
                    kprintf("  [io]   +%04x \"%s\"\n", i - n, run);
                    printed++;
                }
                n = 0;
            }
        }
    }
    uint32_t flags = cpu_irq_save();
    reads.calls++;
    reads.bytes += read.transferred;
    if (read.transferred) {
        security_reads = 0;
    }
    reads.last = read;
    if (read.status || read.transferred < read.requested) {
        reads.incomplete = read;
    }
    cpu_irq_restore(flags);
    return finish_io(io, read.status, read.transferred);
}

static void print_read(const char *label, const struct disc_read *read)
{
    kprintf("  [kernel]   %s handle=%08x offset=%08x%08x requested=%u "
            "transferred=%u status=%08x\n", label, read->handle,
            (uint32_t)(read->offset >> 32), (uint32_t)read->offset, read->requested,
            read->transferred, read->status);
}

void xbox_disc_report_reads(void)
{
    uint32_t flags = cpu_irq_save();
    struct read_activity snapshot = reads;
    reads = (struct read_activity){0};
    cpu_irq_restore(flags);
    kprintf("  [kernel] DVD reads completed: %u (%u KiB + %u bytes)\n",
            snapshot.calls, (uint32_t)(snapshot.bytes >> 10), (uint32_t)snapshot.bytes & 1023u);
    kprintf("  [kernel] DVD drive model: %u reads, %u seeks, %u ms in total\n",
            drive_stats.reads, drive_stats.seeks, (uint32_t)drive_stats.ms);
    if (snapshot.calls) {
        print_read("last read", &snapshot.last);
        if (snapshot.incomplete.handle && !snapshot.last.status &&
            snapshot.last.transferred == snapshot.last.requested) {
            print_read("last short or failed read", &snapshot.incomplete);
        }
    }
}

struct directory_information {
    uint32_t next, index;
    uint64_t timestamps[4], size, allocation;
    uint32_t attributes, name_length;
    char name[];
};

_Static_assert(offsetof(struct directory_information, name) == 64,
               "Xbox FILE_DIRECTORY_INFORMATION ABI");

static unsigned fold(unsigned ch)
{
    return ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch;
}

static bool match_name(const struct ansi_string *pattern, const struct xdvdfs_entry *entry)
{
    if (!pattern || (pattern->length == 1 && pattern->buffer[0] == '*') ||
        (pattern->length == 3 && pattern->buffer[0] == '*' &&
         pattern->buffer[1] == '.' && pattern->buffer[2] == '*')) {
        return true;
    }
    unsigned p = 0, n = 0, star = UINT32_MAX, retry = 0;
    while (n < entry->length) {
        unsigned ch = p < pattern->length ? (uint8_t)pattern->buffer[p] : 0;
        if (ch == '*') {
            star = ++p;
            retry = n;
        } else if (ch == '?' || (ch && fold(ch) == fold((uint8_t)entry->name[n]))) {
            p++;
            n++;
        } else if (star != UINT32_MAX) {
            p = star;
            n = ++retry;
        } else {
            return false;
        }
    }
    while (p < pattern->length && pattern->buffer[p] == '*') {
        p++;
    }
    return p == pattern->length;
}

uint32_t xbox_directory_pattern(struct ansi_string **saved, const struct ansi_string *first)
{
    if (*saved) {
        return 0;
    }
    if (first && (!mm_ram_range_present((uintptr_t)first, sizeof(*first)) ||
        first->length > first->capacity || first->length > 255 ||
        (first->length && !mm_ram_range_present((uintptr_t)first->buffer, first->length)))) {
        return STATUS_INVALID_PARAMETER;
    }
    unsigned length = first ? first->length : 1;
    struct ansi_string *copy = kmalloc(sizeof(*copy) + length);
    if (!copy) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    char *text = (char *)(copy + 1);
    if (length) {
        __builtin_memcpy(text, first ? first->buffer : "*", length);
    }
    *copy = (struct ansi_string){length, length, text};
    *saved = copy;
    return 0;
}

static uint32_t query_directory_locked(uint32_t handle, uint32_t event, void *apc,
                                        void *context, struct io_status *io,
                                        struct directory_information *out,
                                        uint32_t size, uint32_t information_class,
                                        const struct ansi_string *pattern,
                                        uint8_t restart)
{
    (void)context;
    struct disc_handle *file = get_file(handle);
    if (!file) {
        return finish_io(io, STATUS_INVALID_HANDLE, 0);
    }
    if (!file->directory) {
        return finish_io(io, STATUS_NOT_A_DIRECTORY, 0);
    }
    if (event || apc || information_class != 1) {
        return finish_io(io, STATUS_NOT_SUPPORTED, 0);
    }
    if (!io || !out) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    uint32_t status = xbox_directory_pattern(&file->pattern, pattern);
    if (status) {
        return finish_io(io, status, 0);
    }
    if (restart) {
        file->entries_seen = 0;
        file->pending = file->file.size ? 1 : 0;
        file->nodes[0] = 0;
    }
    while (file->pending) {
        struct xdvdfs_entry entry;
        uint16_t index = file->nodes[file->pending - 1];
        if (file->entries_seen >= 65536) {
            return finish_io(io, STATUS_FILE_CORRUPT_ERROR, 0);
        }
        enum xdvdfs_result result = xdvdfs_read_entry(disc_blocks, &file->file,
                                                      index, &entry);
        if (result != XDVDFS_OK) {
            return finish_io(io, xdvdfs_status(result), 0);
        }
        bool match = match_name(file->pattern, &entry);
        uint32_t bytes = offsetof(struct directory_information, name) + entry.length;
        if (match && size < bytes) {
            return finish_io(io, STATUS_BUFFER_TOO_SMALL, 0);
        }
        unsigned children = (entry.children[0] != 0) + (entry.children[1] != 0);
        if (file->pending - 1 + children > sizeof(file->nodes) / sizeof(file->nodes[0])) {
            return finish_io(io, STATUS_INSUFFICIENT_RESOURCES, 0);
        }
        file->pending--;
        file->entries_seen++;
        for (int child = 1; child >= 0; child--) {
            if (entry.children[child]) {
                file->nodes[file->pending++] = entry.children[child];
            }
        }
        if (match) {
            *out = (struct directory_information){
                .index = index,
                .size = entry.attributes & 0x10 ? 0 : entry.file.size,
                .allocation = entry.attributes & 0x10 ? 0 :
                              ((uint64_t)entry.file.size + 2047u) & ~2047ull,
                .attributes = entry.attributes,
                .name_length = entry.length,
            };
            for (unsigned n = 0; n < entry.length; n++) {
                out->name[n] = entry.name[n];
            }
            return finish_io(io, 0, bytes);
        }
    }
    return finish_io(io, STATUS_NO_MORE_FILES, 0);
}

/* Names relative to (HANDLE)-3, the \?? object directory that
 * ObDosDevicesDirectory() returns, are rewritten as absolute \?? names. */
#define DOS_DEVICES_ROOT 0xFFFFFFFDu

struct dos_name {
    struct object_attributes object;
    struct ansi_string name;
    char buffer[4 + 260];
};

static const struct object_attributes *dos_devices(
    const struct object_attributes *object, struct dos_name *out)
{
    if (!object || object->root != DOS_DEVICES_ROOT || !valid_name(object->name) ||
        object->name->length > sizeof(out->buffer) - 4) {
        return object;
    }
    const char *prefix = "\\??\\";
    unsigned n = 0;
    for (; prefix[n]; n++) {
        out->buffer[n] = prefix[n];
    }
    unsigned skip = object->name->length && (object->name->buffer[0] == '\\' ||
                                             object->name->buffer[0] == '/');
    for (unsigned i = skip; i < object->name->length; i++) {
        out->buffer[n++] = object->name->buffer[i];
    }
    out->name = (struct ansi_string){(uint16_t)n, (uint16_t)sizeof(out->buffer),
                                     out->buffer};
    out->object = (struct object_attributes){0, &out->name, object->flags};
    return &out->object;
}

static uint32_t STDCALL open_file(uint32_t *handle, uint32_t access,
    const struct object_attributes *object, struct io_status *io,
    uint32_t share, uint32_t options)
{
    struct dos_name dos;
    object = dos_devices(object, &dos);
    if (object && xbox_hdd_claims_name(object->root, object->name)) {
        return xbox_hdd_create(handle, access, object, io, share, 1, options);
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = open_file_locked(handle, access, object, io, share, options);
    kapi_mutex_unlock(&disc_handles_lock);
    return result;
}

static uint32_t STDCALL close_file(uint32_t handle)
{
    if (xbox_hdd_is_handle(handle)) {
        return xbox_hdd_close(handle);
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = close_file_locked(handle);
    kapi_mutex_unlock(&disc_handles_lock);
    return result;
}

static uint32_t STDCALL read_file(uint32_t handle, uint32_t event, void *apc,
    void *context, struct io_status *io, void *out, uint32_t size,
    const int64_t *offset)
{
    uint32_t result;
    if (xbox_hdd_is_handle(handle)) {
        result = xbox_hdd_read(handle, io, out, size, offset);
    } else {
        uint64_t done_at = 0;
        kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
        result = read_file_locked(handle, io, out, size, offset, event || apc,
                                  &done_at);
        kapi_mutex_unlock(&disc_handles_lock);
        if (done_at && !event && !apc) {
            /* A synchronous read waits for the drive, as on the console.
             * An overlapped read returns at once (the title goes on while
             * the drive works) but still keeps the drive busy for the
             * next request. */
            for (;;) {
                uint64_t now = timer_ticks64();
                if (now >= done_at) {
                    break;
                }
                sched_sleep((uint32_t)(done_at - now));
            }
        }
        if (done_at) {
            sched_disk_read_completed();
        }
    }
    /* Overlapped reads complete here, synchronously. */
    if (result != STATUS_INVALID_HANDLE && (event || apc)) {
        xbox_io_completed(event, (uint32_t)apc, (uint32_t)context, io);
    }
    return result;
}

static uint32_t STDCALL query_directory(uint32_t handle, uint32_t event, void *apc,
    void *context, struct io_status *io, struct directory_information *out,
    uint32_t size, uint32_t information_class, const struct ansi_string *pattern,
    uint8_t restart)
{
    if (xbox_hdd_is_handle(handle)) {
        if (event || apc) {
            return finish_io(io, STATUS_NOT_SUPPORTED, 0);
        }
        return xbox_hdd_query_directory(handle, io, out, size,
                                        information_class, pattern, restart);
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t result = query_directory_locked(handle, event, apc, context, io, out, size, information_class,
                                     pattern, restart);
    kapi_mutex_unlock(&disc_handles_lock);
    return result;
}

static uint32_t STDCALL create_file(uint32_t *handle, uint32_t access,
    const struct object_attributes *object, struct io_status *io,
    const int64_t *allocation, uint32_t attributes, uint32_t share,
    uint32_t disposition, uint32_t options)
{
    (void)attributes;
    struct dos_name dos;
    object = dos_devices(object, &dos);
    if (object && xbox_hdd_claims_name(object->root, object->name)) {
        return xbox_hdd_create(handle, access, object, io, share, disposition,
                               options);
    }
    if (disposition > 5 || (allocation && *allocation < 0)) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    if ((disposition != 1 && disposition != 3) || (options & 0x1000u)) {
        return finish_io(io, STATUS_MEDIA_WRITE_PROTECTED, 0);
    }
    uint32_t status = open_file(handle, access, object, io, share, options);
    return status == STATUS_OBJECT_NAME_NOT_FOUND && disposition == 3 ?
           finish_io(io, STATUS_MEDIA_WRITE_PROTECTED, 0) : status;
}

struct file_standard {
    uint64_t allocated, eof;
    uint32_t links;
    uint8_t delete_pending, directory, padding[2];
};

struct file_basic {
    uint64_t times[4];
    uint32_t attributes, padding;
};

_Static_assert(sizeof(struct file_standard) == 24, "Xbox FILE_STANDARD_INFORMATION");
_Static_assert(sizeof(struct file_basic) == 40, "Xbox FILE_BASIC_INFORMATION");

static uint32_t copy_information(struct io_status *io, void *out, uint32_t room,
                                  const void *value, uint32_t bytes)
{
    if (room < bytes) {
        return finish_io(io, STATUS_BUFFER_TOO_SMALL, 0);
    }
    if (!out || !io) {
        return finish_io(io, STATUS_INVALID_PARAMETER, 0);
    }
    for (uint32_t i = 0; i < bytes; i++) {
        ((uint8_t *)out)[i] = ((const uint8_t *)value)[i];
    }
    return finish_io(io, 0, bytes);
}

static uint32_t STDCALL query_information(uint32_t handle, struct io_status *io,
                                          void *out, uint32_t room, uint32_t kind)
{
    if (xbox_hdd_is_handle(handle)) {
        return xbox_hdd_query_information(handle, io, out, room, kind);
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    struct disc_handle *file = get_file(handle);
    uint32_t status;
    if (!file) {
        status = finish_io(io, STATUS_INVALID_HANDLE, 0);
    } else {
        if (io_trace(file)) {
            kprintf("  [io] %08x: query class %u (room %u), position %u, %u ms, "
                    "task %u\n", handle, kind, room, (uint32_t)file->position,
                    timer_ticks(), sched_current_id());
        }
        switch (kind) {
        case 4: { /* FileBasicInformation */
            struct file_basic basic = {.attributes = file->directory ? 0x11 : 0x21};
            status = copy_information(io, out, room, &basic, sizeof(basic));
            break;
        }
        case 5: { /* FileStandardInformation */
            uint64_t size = file->directory ? 0 : file->file.size;
            struct file_standard standard = {
                .allocated = (size + ATAPI_BLOCK_SIZE - 1) & ~(uint64_t)(ATAPI_BLOCK_SIZE - 1),
                .eof = size, .links = 1, .directory = file->directory,
            };
            status = copy_information(io, out, room, &standard, sizeof(standard));
            break;
        }
        case 8: /* FileAccessInformation */
            status = copy_information(io, out, room, &file->access, sizeof(file->access));
            break;
        case 14: /* FilePositionInformation */
            status = copy_information(io, out, room, &file->position, sizeof(file->position));
            break;
        case 16: { /* FileModeInformation */
            uint32_t mode = file->options & 0x36;
            status = copy_information(io, out, room, &mode, sizeof(mode));
            break;
        }
        case 17: { /* FileAlignmentInformation; PIO supports byte offsets. */
            uint32_t alignment = 0;
            status = copy_information(io, out, room, &alignment, sizeof(alignment));
            break;
        }
        case 34: { /* FileNetworkOpenInformation */
            uint64_t size = file->directory ? 0 : file->file.size;
            struct {
                uint64_t times[4], allocated, eof;
                uint32_t attributes, padding;
            } network = {
                .allocated = (size + ATAPI_BLOCK_SIZE - 1) & ~(uint64_t)(ATAPI_BLOCK_SIZE - 1),
                .eof = size, .attributes = file->directory ? 0x11 : 0x21,
            };
            _Static_assert(sizeof(network) == 56, "FILE_NETWORK_OPEN_INFORMATION");
            status = copy_information(io, out, room, &network, sizeof(network));
            break;
        }
        default:
            kprintf("  [kernel] disc query class %u not supported\n", kind);
            status = finish_io(io, STATUS_INVALID_INFO_CLASS, 0);
            break;
        }
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

/* XboxDev/nxdk NtQueryFullAttributesFile returns network-open information.
 * An attribute-only open avoids imposing data-sharing requirements. */
static uint32_t STDCALL query_full_attributes(const struct object_attributes *object,
                                              void *out)
{
    enum { FILE_READ_ATTRIBUTES = 0x80, SHARE_ALL = 7,
           FILE_NETWORK_OPEN_INFORMATION = 34, NETWORK_INFORMATION_SIZE = 56 };
    if (!mm_ram_range_present((uintptr_t)object, sizeof(*object)) ||
        !mm_ram_range_present((uintptr_t)object->name, sizeof(*object->name)) ||
        (object->name->length && !mm_ram_range_present((uintptr_t)object->name->buffer,
                                                     object->name->length)) ||
        !mm_ram_range_writable((uintptr_t)out, NETWORK_INFORMATION_SIZE)) {
        return STATUS_INVALID_PARAMETER;
    }

    uint32_t handle;
    struct io_status io;
    uint32_t status = open_file(&handle, FILE_READ_ATTRIBUTES, object, &io, SHARE_ALL, 0);
    if (!status) {
        if (mm_ram_range_writable((uintptr_t)out, NETWORK_INFORMATION_SIZE)) {
            status = query_information(handle, &io, out, NETWORK_INFORMATION_SIZE,
                                       FILE_NETWORK_OPEN_INFORMATION);
        } else {
            status = STATUS_INVALID_PARAMETER;
        }
        close_file(handle);
    }
    return status;
}

static uint32_t STDCALL set_information(uint32_t handle, struct io_status *io,
                                        const void *in, uint32_t bytes, uint32_t kind)
{
    if (xbox_hdd_is_handle(handle)) {
        return xbox_hdd_set_information(handle, io, in, bytes, kind);
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    struct disc_handle *file = get_file(handle);
    uint32_t status;
    if (!file) {
        status = STATUS_INVALID_HANDLE;
    } else if (kind == 10 || kind == 13 || kind == 19 || kind == 20 || kind == 4) {
        status = STATUS_MEDIA_WRITE_PROTECTED;
    } else if (kind != 14) {
        status = STATUS_INVALID_INFO_CLASS;
    } else if (file->directory) {
        status = STATUS_FILE_IS_A_DIRECTORY;
    } else if (!io || !in || bytes < sizeof(int64_t) || *(const int64_t *)in < 0) {
        status = STATUS_INVALID_PARAMETER;
    } else {
        file->position = *(const int64_t *)in;
        status = 0;
    }
    if (file && io_trace(file)) {
        kprintf("  [io] %08x: set class %u (%u bytes) -> %08x, position %u, "
                "%u ms, task %u\n", handle, kind, bytes, status,
                (uint32_t)file->position, timer_ticks(), sched_current_id());
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return finish_io(io, status, 0);
}

static uint32_t STDCALL query_volume(uint32_t handle, struct io_status *io,
                                     void *out, uint32_t room, uint32_t kind)
{
    if (xbox_hdd_is_handle(handle)) {
        return xbox_hdd_query_volume(handle, io, out, room, kind);
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status;
    if (!get_file(handle)) {
        status = finish_io(io, STATUS_INVALID_HANDLE, 0);
    } else {
        switch (kind) {
        case 1: { /* FileFsVolumeInformation, with an empty label. */
            const uint8_t volume[17] = {0};
            status = copy_information(io, out, room, volume, sizeof(volume));
            break;
        }
        case 3: { /* FileFsSizeInformation */
            const struct {
                uint64_t total, free;
                uint32_t sectors, bytes;
            } size = {disc_blocks, 0, 1, ATAPI_BLOCK_SIZE};
            status = copy_information(io, out, room, &size, sizeof(size));
            break;
        }
        case 4: { /* FileFsDeviceInformation: CD-ROM, removable and read-only. */
            const uint32_t device[] = {2, 3};
            status = copy_information(io, out, room, device, sizeof(device));
            break;
        }
        case 5: { /* FileFsAttributeInformation */
            const struct {
                uint32_t flags, max_component, name_length;
                char name[sizeof("XDVDFS")];
            } fs = {0x80002, 255, sizeof("XDVDFS") - 1, "XDVDFS"};
            status = copy_information(io, out, room, &fs,
                                      3 * sizeof(uint32_t) + fs.name_length);
            break;
        }
        case 7: { /* FileFsFullSizeInformation */
            const struct {
                uint64_t total, available, free;
                uint32_t sectors, bytes;
            } full = {disc_blocks, 0, 0, 1, ATAPI_BLOCK_SIZE};
            status = copy_information(io, out, room, &full, sizeof(full));
            break;
        }
        default:
            status = finish_io(io, STATUS_INVALID_INFO_CLASS, 0);
            break;
        }
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

static uint32_t STDCALL create_link(const struct ansi_string *name,
                                    const struct ansi_string *target)
{
    if (!valid_name(name) || !valid_name(target)) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t hdd_status;
    if (xbox_hdd_create_link(name, target, &hdd_status)) {
        return hdd_status;
    }
    if (drive_prefix(name) != name->length || !name->length ||
        device_prefix(target, "\\device\\cdrom0") != target->length ||
        !target->length) {
        return STATUS_NOT_SUPPORTED;
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = drive_link ? STATUS_OBJECT_NAME_COLLISION : 0;
    drive_link = true;
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

static uint32_t STDCALL delete_link(const struct ansi_string *name)
{
    if (!valid_name(name)) {
        return STATUS_INVALID_PARAMETER;
    }
    uint32_t hdd_status;
    if (xbox_hdd_delete_link(name, &hdd_status)) {
        return hdd_status;
    }
    if (drive_prefix(name) != name->length || !name->length) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = drive_link ? 0 : STATUS_OBJECT_NAME_NOT_FOUND;
    drive_link = false;
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

static uint32_t STDCALL open_link(uint32_t *handle, const struct object_attributes *object)
{
    if (!handle || !object || !valid_name(object->name)) {
        return STATUS_INVALID_PARAMETER;
    }
    if (object->root || !object->name->length ||
        drive_prefix(object->name) != object->name->length) {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = STATUS_OBJECT_NAME_NOT_FOUND;
    if (drive_link) {
        status = STATUS_TOO_MANY_OPENED_FILES;
        for (unsigned i = 0; i < sizeof(link_handles) / sizeof(link_handles[0]); i++) {
            if (!link_handles[i]) {
                *handle = link_handles[i] =
                    LINK_HANDLE_BASE | ((uint32_t)++next_handle << 6 & 0xffffu) | i;
                status = 0;
                break;
            }
        }
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

struct string_output {
    uint16_t length, capacity;
    char *buffer;
};

static uint32_t STDCALL query_link(uint32_t handle, struct string_output *target,
                                    uint32_t *length)
{
    kapi_mutex_lock(&disc_handles_lock, KAPI_WAIT_FOREVER);
    uint32_t status = STATUS_INVALID_HANDLE;
    if (handle && link_handles[handle & 7] == handle) {
        if (length) {
            *length = sizeof(disc_target) - 1;
        }
        if (!target || !target->buffer) {
            status = STATUS_INVALID_PARAMETER;
        } else if (target->capacity < sizeof(disc_target) - 1) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            target->length = sizeof(disc_target) - 1;
            for (unsigned i = 0; i < target->length; i++) {
                target->buffer[i] = disc_target[i];
            }
            if (target->capacity > target->length) {
                target->buffer[target->length] = 0;
            }
            status = 0;
        }
    }
    kapi_mutex_unlock(&disc_handles_lock);
    return status;
}

/* ---- trace ---------------------------------------------------------------
 * Every open, link and query that reaches this file is logged with its
 * path or handle and the status returned, so a log shows which paths a
 * title asks for and which call fails before it gives up. */

static void trace_name(char *out, unsigned room, const struct ansi_string *name)
{
    if (!valid_name(name)) {
        const char *bad = "(invalid name)";
        unsigned i = 0;
        for (; bad[i] && i + 1 < room; i++) {
            out[i] = bad[i];
        }
        out[i] = 0;
        return;
    }
    unsigned n = name->length < room - 1 ? name->length : room - 1;
    for (unsigned i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)name->buffer[i];
        out[i] = ch >= 32 && ch < 127 ? (char)ch : '?';
    }
    out[n] = 0;
}

static void trace_object(const char *call, const struct object_attributes *object,
                         uint32_t status, uint32_t handle, uint32_t extra)
{
    char path[160];
    trace_name(path, sizeof(path), object ? object->name : NULL);
    kprintf("  [kernel] %s path=\"%s\" root=%08x extra=%08x -> status=%08x "
            "handle=%08x\n", call, path, object ? object->root : 0, extra,
            status, handle);
}

static uint32_t STDCALL trace_open_file(uint32_t *handle, uint32_t access,
    const struct object_attributes *object, struct io_status *io,
    uint32_t share, uint32_t options)
{
    uint32_t status = open_file(handle, access, object, io, share, options);
    trace_object("NtOpenFile", object, status,
                 status == 0 && handle ? *handle : 0, options);
    return status;
}

static uint32_t STDCALL trace_create_file(uint32_t *handle, uint32_t access,
    const struct object_attributes *object, struct io_status *io,
    const int64_t *allocation, uint32_t attributes, uint32_t share,
    uint32_t disposition, uint32_t options)
{
    uint32_t status = create_file(handle, access, object, io, allocation,
                                  attributes, share, disposition, options);
    trace_object("NtCreateFile", object, status,
                 status == 0 && handle ? *handle : 0,
                 disposition << 24 | (options & 0xFFFFFFu));
    return status;
}

static uint32_t STDCALL trace_open_link(uint32_t *handle,
                                        const struct object_attributes *object)
{
    uint32_t status = open_link(handle, object);
    trace_object("NtOpenSymbolicLinkObject", object, status,
                 status == 0 && handle ? *handle : 0, 0);
    return status;
}

static uint32_t STDCALL trace_create_link(const struct ansi_string *name,
                                          const struct ansi_string *target)
{
    char a[160], b[160];
    uint32_t status = create_link(name, target);
    trace_name(a, sizeof(a), name);
    trace_name(b, sizeof(b), target);
    kprintf("  [kernel] IoCreateSymbolicLink \"%s\" -> \"%s\" status=%08x\n",
            a, b, status);
    return status;
}

static uint32_t STDCALL trace_delete_link(const struct ansi_string *name)
{
    char a[160];
    uint32_t status = delete_link(name);
    trace_name(a, sizeof(a), name);
    kprintf("  [kernel] IoDeleteSymbolicLink \"%s\" status=%08x\n", a, status);
    return status;
}

static uint32_t STDCALL trace_query_volume(uint32_t handle, struct io_status *io,
                                           void *out, uint32_t room, uint32_t kind)
{
    uint32_t status = query_volume(handle, io, out, room, kind);
    kprintf("  [kernel] NtQueryVolumeInformationFile handle=%08x class=%u "
            "room=%u -> status=%08x\n", handle, kind, room, status);
    return status;
}

static uint32_t STDCALL trace_query_information(uint32_t handle,
                                                struct io_status *io,
                                                void *out, uint32_t room,
                                                uint32_t kind)
{
    uint32_t status = query_information(handle, io, out, room, kind);
    if (status != 0) {
        kprintf("  [kernel] NtQueryInformationFile handle=%08x class=%u "
                "room=%u -> status=%08x\n", handle, kind, room, status);
    }
    return status;
}

static uint32_t STDCALL set_cache_size(uint32_t pages)
{
    return ata_set_cache_pages(pages) ? 0 : 0xc000009au; /* insufficient resources */
}

uint32_t xbox_disc_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 35: return (uintptr_t)ata_cache_pages;
    case 36: return (uintptr_t)ata_invalidate_cache;
    case 37: return (uintptr_t)set_cache_size;
    case 67: return (uintptr_t)trace_create_link;
    case 69: return (uintptr_t)trace_delete_link;
    case 187: return (uintptr_t)close_file;
    case 190: return (uintptr_t)trace_create_file;
    case 202: return (uintptr_t)trace_open_file;
    case 203: return (uintptr_t)trace_open_link;
    case 207: return (uintptr_t)query_directory;
    case 210: return (uintptr_t)query_full_attributes;
    case 211: return (uintptr_t)trace_query_information;
    case 215: return (uintptr_t)query_link;
    case 218: return (uintptr_t)trace_query_volume;
    case 219: return (uintptr_t)read_file;
    case 226: return (uintptr_t)set_information;
    default: return 0;
    }
}
