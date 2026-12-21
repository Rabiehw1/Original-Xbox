/* SPDX-License-Identifier: GPL-2.0-or-later */
/* From firmware: cc -Isrc tests/disc-timing/model.c src/dvd-timing.c -o model-test */
#include <assert.h>
#include <stdio.h>
#include "dvd-timing.h"

int main(void)
{
    const uint32_t blocks = 1000000;
    struct dvd_timing drive = {0};
    uint32_t ms;
    uint64_t done = dvd_schedule_read(&drive, blocks, 0, 32, 0, &ms);
    assert(done == 11 && ms == 11 && drive.seeks == 0);

    /* An overlapping request queues behind the transfer, even on a hit. */
    done = dvd_schedule_read(&drive, blocks, 0, 1, 1, &ms);
    assert(done == 12 && ms == 1 && drive.cache_hits == 1);
    done = dvd_schedule_read(&drive, blocks, 32, 32, 1, &ms);
    assert(done == 23 && ms == 11 && drive.head == 64);

    /* Idle time fills only the allowed look-ahead. */
    done = dvd_schedule_read(&drive, blocks, 64, 32, 70, &ms);
    assert(done == 71 && ms == 1 && drive.head == 192 && drive.cache_hits == 2);
    done = dvd_schedule_read(&drive, blocks, 64, 32, 150, &ms);
    assert(done == 151 && drive.head == 224);
    done = dvd_schedule_read(&drive, blocks, 64, 32, 250, &ms);
    assert(done == 251 && drive.head == 224);

    /* Partial hits pay only for the uncached tail. */
    done = dvd_schedule_read(&drive, blocks, 208, 32, 251, &ms);
    assert(done == 257 && ms == 6 && drive.head == 240);

    /* A nearby gap costs transfer time. A far miss incurs a seek. */
    done = dvd_schedule_read(&drive, blocks, 250, 1, 257, &ms);
    assert(done == 261 && ms == 4 && drive.seeks == 0);
    done = dvd_schedule_read(&drive, blocks, blocks - 2, 1, 261, &ms);
    assert(ms >= 140 && drive.seeks == 1 && drive.cache_start == blocks - 2);
    uint64_t later = done + 100;
    done = dvd_schedule_read(&drive, blocks, blocks - 1, 1, later, &ms);
    assert(done == later + 1 && drive.head == blocks);

    /* A long backward seek replaces the old extent. */
    done = dvd_schedule_read(&drive, blocks, 0, 512, done, &ms);
    assert(ms >= 300 && drive.seeks == 2 && drive.cache_start == 256);

    drive = (struct dvd_timing){0};
    done = dvd_schedule_read(&drive, blocks, 0, 32, UINT32_MAX, &ms);
    assert(done == (uint64_t)UINT32_MAX + 11 && drive.reads == 1);

    /* Fast loading: a far seek and a long transfer cost 1 ms each, and the
     * head, cache and counters still follow the reads. */
    drive = (struct dvd_timing){0};
    drive.fast = 1;
    done = dvd_schedule_read(&drive, blocks, blocks - 4096, 4096, 10, &ms);
    assert(done == 11 && ms == 1 && drive.seeks == 1 && drive.head == blocks);
    done = dvd_schedule_read(&drive, blocks, blocks - 8, 8, 10, &ms);
    assert(done == 12 && ms == 1 && drive.cache_hits == 1);
    drive.fast = 0;
    done = dvd_schedule_read(&drive, blocks, 0, 32, 12, &ms);
    assert(ms >= 140 && drive.seeks == 2);

    /* Synchronous parsing in fast mode pays once per sector, even
     * for a stream of 4-byte fields. Preserve the physical drive queue. */
    drive = (struct dvd_timing){ .fast = 1 };
    done = 10;
    for (uint32_t off = 0; off < 4096; off += 4) {
        done = dvd_schedule_file_read(&drive, blocks, off, 4, 1, done, &ms);
        assert(ms == (off % 2048 == 0));
    }
    assert(done == 12 && drive.reads == 2 && drive.service_ms == 2);
    done = dvd_schedule_file_read(&drive, blocks, 4092, 4, 1, done, &ms);
    assert(ms == 1);  /* repeat */
    done = dvd_schedule_file_read(&drive, blocks, 4100, 4, 1, done, &ms);
    assert(ms == 1);  /* seek within a sector */
    done = dvd_schedule_file_read(&drive, blocks, 4104, 4, 0, done, &ms);
    assert(ms == 1);  /* asynchronous */
    done = dvd_schedule_file_read(&drive, blocks, 4108, 4, 1, done, &ms);
    assert(ms == 1);
    done = dvd_schedule_file_read(&drive, blocks, 4112, 2048, 1, done, &ms);
    assert(ms == 1);  /* crosses sector boundary */
    drive.fast = 0;
    dvd_schedule_file_read(&drive, blocks, 6160, 4, 1, done, &ms);
    assert(ms == 1);  /* regular timing */
    drive = (struct dvd_timing){ .fast = 1 };
    dvd_schedule_file_read(&drive, blocks, 6164, 4, 1, done, &ms);
    assert(ms == 1);  /* new media */

    puts("DVD model: cache, read-ahead, seek, media bounds, queue and fast-loading tests passed");
    return 0;
}
