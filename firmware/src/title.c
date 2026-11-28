/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "title.h"

#include "console.h"
#include "kapi.h"
#include "mm.h"
#include "sched.h"

enum {
    COMMAND_WORD = 0x5449544c,
    WORK_DELAY_MS = 20,
    TEST_TIMEOUT_MS = 500,
};

static struct kapi_event worker_started;
static struct kapi_event command_ready;
static struct kapi_event worker_done;
static uint32_t completion_word;

static void title_worker(void *arg)
{
    (void)arg;
    kapi_event_signal(&worker_started);
    if (kapi_event_wait(&command_ready, TEST_TIMEOUT_MS)) {
        kapi_delay_ms(WORK_DELAY_MS);
        completion_word = COMMAND_WORD;
        kapi_event_signal(&worker_done);
    }
}

static bool title_memory_check(void)
{
    const uint32_t pages = 2;
    volatile uint32_t *buffer = mm_alloc_pages(pages);
    if (!buffer) {
        return false;
    }

    const uint32_t last = pages * MM_PAGE_SIZE / sizeof(*buffer) - 1;
    const uint32_t tail_word = ~(uint32_t)COMMAND_WORD;
    bool zeroed = buffer[0] == 0 && buffer[last] == 0;
    buffer[0] = COMMAND_WORD;
    buffer[last] = tail_word;
    bool distinct = buffer[0] == COMMAND_WORD && buffer[last] == tail_word;
    return mm_free_pages((void *)buffer, pages) == 0 && zeroed && distinct;
}

static void title_main(void *arg)
{
    (void)arg;

    if (!title_memory_check()) {
        kprintf("  Native title FAIL: page allocation\n");
        return;
    }

    if (sched_create(title_worker, 0) != 0) {
        kprintf("  Native title FAIL: worker creation\n");
        return;
    }

    /* Stay runnable without yielding. The worker reaching its first
     * signal demonstrates a timer-driven context switch. */
    uint32_t start = kapi_ticks_ms();
    while (!kapi_event_wait(&worker_started, 0)) {
        if (kapi_ticks_ms() - start >= TEST_TIMEOUT_MS) {
            kprintf("  Native title FAIL: timer preemption\n");
            return;
        }
        __asm__ volatile("pause");
    }

    start = kapi_ticks_ms();
    kapi_event_signal(&command_ready);
    if (!kapi_event_wait(&worker_done, TEST_TIMEOUT_MS) ||
        completion_word != COMMAND_WORD ||
        kapi_ticks_ms() - start < WORK_DELAY_MS) {
        kprintf("  Native title FAIL: event or sleep\n");
        return;
    }

    kapi_event_reset(&worker_done);
    start = kapi_ticks_ms();
    if (kapi_event_wait(&worker_done, WORK_DELAY_MS) ||
        kapi_ticks_ms() - start < WORK_DELAY_MS) {
        kprintf("  Native title FAIL: event reset or timeout\n");
        return;
    }

    kprintf("  Native title PASS: pages, preemption, sleep, event handoff\n");
}

bool title_start(void)
{
    return sched_create(title_main, 0) == 0;
}
