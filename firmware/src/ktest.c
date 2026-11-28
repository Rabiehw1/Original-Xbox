/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Kernel self-tests, run as a task at boot. Each test uses only the public
 * native API (kapi.h) plus task creation, so it checks what titles and
 * drivers will rely on. Results go to the boot log. Original code.
 */
#include <stdbool.h>
#include <stdint.h>

#include "console.h"
#include "kapi.h"
#include "kheap.h"
#include "ktest.h"
#include "sched.h"

static int failures;
static int checks;

static void check(bool ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        kprintf("  self-test FAIL: %s\n", what);
    }
}

/* Workers report completion through this semaphore. */
static struct kapi_semaphore done;

static bool join(uint32_t workers, uint32_t timeout_ms)
{
    for (uint32_t i = 0; i < workers; i++) {
        if (!kapi_semaphore_wait(&done, timeout_ms)) {
            return false;
        }
    }
    return true;
}

/* ---- heap --------------------------------------------------------------- */

static void test_heap(void)
{
    static const uint32_t sizes[] = { 1, 15, 16, 17, 100, 500, 2048, 2049,
                                      10000, 70000 };
    enum { N = sizeof(sizes) / sizeof(sizes[0]) };
    uint8_t *blocks[N];
    struct kheap_stats before, after;

    kheap_stats(&before);
    for (unsigned i = 0; i < N; i++) {
        blocks[i] = kapi_alloc(sizes[i]);
        check(blocks[i] != 0, "heap: allocation");
        if (!blocks[i]) {
            return;
        }
        check(((uint32_t)blocks[i] & 15) == 0, "heap: 16-byte alignment");
        for (uint32_t j = 0; j < sizes[i]; j++) {
            blocks[i][j] = (uint8_t)(i * 31 + j);
        }
    }
    bool intact = true;
    for (unsigned i = 0; i < N; i++) {
        for (uint32_t j = 0; j < sizes[i]; j++) {
            if (blocks[i][j] != (uint8_t)(i * 31 + j)) {
                intact = false;
            }
        }
    }
    check(intact, "heap: blocks don't overlap");

    void *first = blocks[4];
    kapi_free(blocks[4]);
    blocks[4] = kapi_alloc(sizes[4]);
    check(blocks[4] == first, "heap: freed block is reused");

    uint8_t *z = kapi_alloc_zeroed(300);
    bool zero = z != 0;
    for (unsigned j = 0; z && j < 300; j++) {
        zero = zero && z[j] == 0;
    }
    check(zero, "heap: zeroed allocation");
    kapi_free(z);

    for (unsigned i = 0; i < N; i++) {
        kapi_free(blocks[i]);
    }
    kapi_free(0);
    kheap_stats(&after);
    check(after.small_in_use == before.small_in_use &&
              after.large_runs == before.large_runs,
          "heap: everything returned");
}

/* ---- mutex -------------------------------------------------------------- */

static struct kapi_mutex lock;
static volatile uint32_t shared_counter;
static volatile uint32_t inside;
static volatile bool overlap;

enum { MUTEX_WORKERS = 4, MUTEX_ROUNDS = 40 };

static void mutex_worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < MUTEX_ROUNDS; i++) {
        kapi_mutex_lock(&lock, KAPI_WAIT_FOREVER);
        if (inside++) {
            overlap = true;
        }
        uint32_t v = shared_counter;
        if (i % 4 == 0) {
            kapi_delay_ms(1);       /* hold the lock across a sleep */
        } else {
            kapi_delay_ms(0);       /* or across a yield */
        }
        shared_counter = v + 1;
        inside--;
        kapi_mutex_unlock(&lock);
    }
    kapi_semaphore_release(&done, 1);
}

static void test_mutex(void)
{
    check(kapi_mutex_lock(&lock, 0), "mutex: lock when free");
    check(kapi_mutex_lock(&lock, 0), "mutex: recursive lock by owner");
    check(kapi_mutex_unlock(&lock) && kapi_mutex_unlock(&lock),
          "mutex: unlock twice after locking twice");
    check(!kapi_mutex_unlock(&lock), "mutex: unlock when not owner fails");

    for (int i = 0; i < MUTEX_WORKERS; i++) {
        check(sched_create(mutex_worker, 0) == 0, "mutex: start worker");
    }
    check(join(MUTEX_WORKERS, 5000), "mutex: workers finish");
    check(!overlap, "mutex: never two holders at once");
    check(shared_counter == MUTEX_WORKERS * MUTEX_ROUNDS,
          "mutex: no lost updates");
}

/* ---- semaphore producer/consumer ---------------------------------------- */

enum { RING = 4, ITEMS = 100 };
static uint32_t ring[RING];
static struct kapi_semaphore slots_free, slots_full;
static volatile uint32_t received_sum;
static volatile bool in_order;

static void producer(void *arg)
{
    (void)arg;
    for (uint32_t i = 1; i <= ITEMS; i++) {
        kapi_semaphore_wait(&slots_free, KAPI_WAIT_FOREVER);
        ring[i % RING] = i;
        kapi_semaphore_release(&slots_full, 1);
    }
    kapi_semaphore_release(&done, 1);
}

static void consumer(void *arg)
{
    (void)arg;
    in_order = true;
    for (uint32_t i = 1; i <= ITEMS; i++) {
        kapi_semaphore_wait(&slots_full, KAPI_WAIT_FOREVER);
        uint32_t v = ring[i % RING];
        kapi_semaphore_release(&slots_free, 1);
        if (v != i) {
            in_order = false;
        }
        received_sum += v;
        if (i % 10 == 0) {
            kapi_delay_ms(1);       /* let the ring fill up */
        }
    }
    kapi_semaphore_release(&done, 1);
}

static void test_semaphore(void)
{
    struct kapi_semaphore s;
    kapi_semaphore_init(&s, 1, 2);
    check(kapi_semaphore_wait(&s, 0), "semaphore: take available unit");
    check(!kapi_semaphore_wait(&s, 0), "semaphore: empty fails at once");
    check(kapi_semaphore_release(&s, 2), "semaphore: release up to max");
    check(!kapi_semaphore_release(&s, 1), "semaphore: release past max fails");

    kapi_semaphore_init(&slots_free, RING, RING);
    kapi_semaphore_init(&slots_full, 0, RING);
    check(sched_create(consumer, 0) == 0 && sched_create(producer, 0) == 0,
          "semaphore: start producer and consumer");
    check(join(2, 5000), "semaphore: producer and consumer finish");
    check(in_order, "semaphore: items arrive in order");
    check(received_sum == ITEMS * (ITEMS + 1) / 2, "semaphore: nothing lost");
}

/* ---- events: auto-reset, timeout, latency ------------------------------- */

static struct kapi_event auto_event;
static volatile uint32_t auto_woken;

static void auto_waiter(void *arg)
{
    (void)arg;
    if (kapi_event_wait(&auto_event, 2000)) {
        __atomic_add_fetch(&auto_woken, 1, __ATOMIC_SEQ_CST);
    }
    kapi_semaphore_release(&done, 1);
}

static struct kapi_event latency_event;
static volatile uint32_t signal_time, wake_time;

static void latency_waiter(void *arg)
{
    (void)arg;
    kapi_event_wait(&latency_event, KAPI_WAIT_FOREVER);
    wake_time = kapi_ticks_ms();
    kapi_semaphore_release(&done, 1);
}

static void test_events(void)
{
    /* Auto-reset: each signal releases exactly one of two waiters. */
    kapi_event_init(&auto_event, true);
    check(sched_create(auto_waiter, 0) == 0 &&
              sched_create(auto_waiter, 0) == 0,
          "event: start two waiters");
    kapi_delay_ms(20);                  /* both are blocked now */
    kapi_event_signal(&auto_event);
    kapi_delay_ms(20);
    check(auto_woken == 1, "event: auto-reset releases one waiter");
    check(!kapi_event_wait(&auto_event, 0), "event: auto-reset cleared itself");
    kapi_event_signal(&auto_event);
    check(join(2, 3000), "event: second signal releases the other");
    check(auto_woken == 2, "event: both waiters released in the end");

    /* Timeout accuracy. */
    struct kapi_event never = { 0, 0 };
    uint32_t t0 = kapi_ticks_ms();
    bool got = kapi_event_wait(&never, 50);
    uint32_t elapsed = kapi_ticks_ms() - t0;
    check(!got && elapsed >= 50 && elapsed <= 60,
          "event: 50 ms timeout lands within 50-60 ms");

    /* Wake latency: a blocked task should run within about a tick. */
    kapi_event_init(&latency_event, false);
    check(sched_create(latency_waiter, 0) == 0, "event: start latency waiter");
    kapi_delay_ms(10);
    signal_time = kapi_ticks_ms();
    kapi_event_signal(&latency_event);
    check(join(1, 1000), "event: latency waiter finishes");
    check(wake_time - signal_time <= 2,
          "event: blocked task wakes within 2 ms of the signal");
}

/* ---- runner ------------------------------------------------------------- */

static void ktest_main(void *arg)
{
    (void)arg;
    kapi_semaphore_init(&done, 0, 16);
    uint32_t t0 = kapi_ticks_ms();

    test_heap();
    test_mutex();
    test_semaphore();
    test_events();

    if (failures) {
        kprintf("  Kernel self-test FAIL: %d of %d checks failed\n", failures,
                checks);
        kprintf("[fw-status] warning: kernel self-test failed (%d of %d)\n",
                failures, checks);
    } else {
        kprintf("  Kernel self-test PASS: %d checks (heap, mutex, semaphore, "
                "events) in %u ms\n",
                checks, kapi_ticks_ms() - t0);
    }
}

bool ktest_start(void)
{
    return sched_create(ktest_main, 0) == 0;
}
