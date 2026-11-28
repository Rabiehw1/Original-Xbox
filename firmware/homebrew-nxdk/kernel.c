/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Kernel services test title: on-demand sections, structured exception
 * handling (fault, raise, unwind), IRQL, DPCs, timers and event waits.
 * Prototypes and layouts follow XboxDev/nxdk's xboxkrnl.h. Original code.
 *
 * build.sh clears the preload flag of the ".ondem" section after cxbe
 * runs, so that section starts out unloaded.
 */
#include <stdint.h>

#define IMPORT __declspec(dllimport)
#define STDCALL __stdcall

IMPORT unsigned long __cdecl DbgPrint(const char *format, ...);
IMPORT long STDCALL XeLoadSection(void *section);
IMPORT long STDCALL XeUnloadSection(void *section);
IMPORT void STDCALL RtlRaiseException(void *record);
IMPORT void STDCALL RtlUnwind(void *frame, void *ip, void *record, void *ret);
IMPORT void STDCALL KeInitializeDpc(void *dpc, void *routine, void *ctx);
IMPORT void STDCALL KeInitializeTimerEx(void *timer, int type);
IMPORT unsigned char STDCALL KeSetTimer(void *timer, int64_t due, void *dpc);
IMPORT unsigned char STDCALL KeCancelTimer(void *timer);
IMPORT long STDCALL KeSetEvent(void *event, long increment, unsigned char wait);
IMPORT long STDCALL KeWaitForSingleObject(void *object, int reason, char mode,
                                          unsigned char alertable,
                                          int64_t *timeout);
IMPORT unsigned char STDCALL KeInsertQueueDpc(void *dpc, void *a1, void *a2);
IMPORT void STDCALL KeQuerySystemTime(int64_t *time);
IMPORT void STDCALL KeStallExecutionProcessor(unsigned long us);
IMPORT unsigned char __fastcall KfRaiseIrql(unsigned char irql);
IMPORT void __fastcall KfLowerIrql(unsigned char irql);
IMPORT unsigned long STDCALL MmQueryAddressProtect(void *address);

__attribute__((section(".ondem"))) volatile uint32_t ondemand_value = 0x5EC71011u;

static int failures;

static void check(int ok, const char *what)
{
    DbgPrint("%s %s\n", ok ? "  ok  " : "  FAIL", what);
    failures += !ok;
}

/* ---- sections ---- */

struct section_header {
    uint32_t flags, address, size, raw_address, raw_size, name;
    uint32_t refcount, head_ref, tail_ref;
    uint8_t digest[20];
};

static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++, b++;
    }
    return *a == *b;
}

static void test_sections(void)
{
    uint32_t count = *(uint32_t *)0x1011C;
    struct section_header *s = *(struct section_header **)0x10120;
    struct section_header *mine = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (same((const char *)s[i].name, ".ondem")) {
            mine = &s[i];
        }
    }
    check(mine != 0, "on-demand section present");
    if (!mine) {
        return;
    }
    check(ondemand_value == 0 && mine->refcount == 0, "section starts unloaded");
    check(XeLoadSection(mine) == 0 && ondemand_value == 0x5EC71011u,
          "XeLoadSection reads the data");
    check(XeLoadSection(mine) == 0 && mine->refcount == 2,
          "second load counts a reference");
    check(XeUnloadSection(mine) == 0 && ondemand_value == 0x5EC71011u,
          "first unload keeps the data");
    check(XeUnloadSection(mine) == 0 && ondemand_value == 0 &&
          mine->refcount == 0, "last unload releases it");
    check(XeUnloadSection(mine) != 0, "extra unload is refused");
}

/* ---- exceptions ---- */

struct registration { struct registration *next; void *handler; };
struct record { uint32_t code, flags; void *inner, *address; uint32_t n, info[15]; };

static struct registration *chain_head(void)
{
    struct registration *r;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(r));
    return r;
}

static void set_chain_head(struct registration *r)
{
    __asm__ volatile("movl %0, %%fs:0" : : "r"(r) : "memory");
}

static volatile uint32_t fault_code, fault_address;

static int __cdecl fault_handler(struct record *rec, void *frame,
                                 uint8_t *ctx, void *dispatcher)
{
    (void)frame;
    (void)dispatcher;
    fault_code = rec->code;
    fault_address = rec->n >= 2 ? rec->info[1] : 0xFFFFFFFFu;
    *(uint32_t *)(ctx + 0x224) += 6;            /* skip movl $1,(%eax) */
    *(uint32_t *)(ctx + 0x21C) = 0x600DF00Du;   /* EAX after resuming */
    return 0;                                   /* continue execution */
}

static volatile int inner_unwound, outer_calls;
static struct registration outer_frame;

static int __cdecl inner_handler(struct record *rec, void *frame, void *ctx,
                                 void *dispatcher)
{
    (void)frame; (void)ctx; (void)dispatcher;
    if (rec->flags & 2) {
        inner_unwound = 1;
    }
    return 1;                                   /* continue search */
}

static int __cdecl outer_handler(struct record *rec, void *frame, void *ctx,
                                 void *dispatcher)
{
    (void)frame; (void)ctx; (void)dispatcher;
    if (rec->flags & 2) {
        return 1;
    }
    outer_calls++;
    RtlUnwind(&outer_frame, 0, rec, 0);
    return 0;
}

static void test_exceptions(void)
{
    struct registration *saved = chain_head();

    struct registration frame = { saved, (void *)fault_handler };
    set_chain_head(&frame);
    uint32_t eax;
    __asm__ volatile(".byte 0xC7, 0x00, 0x01, 0x00, 0x00, 0x00"
                     : "=a"(eax) : "a"(0) : "memory");
    set_chain_head(saved);
    check(fault_code == 0xC0000005u && fault_address == 0 &&
          eax == 0x600DF00Du, "page fault reaches the title handler");

    outer_frame.next = saved;
    outer_frame.handler = (void *)outer_handler;
    struct registration inner = { &outer_frame, (void *)inner_handler };
    set_chain_head(&inner);
    struct record rec = { 0xE0001234u, 0, 0, 0, 0, {0} };
    RtlRaiseException(&rec);
    check(outer_calls == 1 && inner_unwound, "RtlRaiseException and RtlUnwind");
    check(chain_head() == &outer_frame, "unwind removed the inner frame");
    set_chain_head(saved);
}

/* ---- dispatcher ---- */

static uint32_t timer[10], dpc[7], event[4];
static volatile int dpc_runs;
static volatile uint32_t dpc_context;

static void STDCALL dpc_routine(void *d, void *ctx, void *a1, void *a2)
{
    (void)d; (void)a1; (void)a2;
    dpc_context = (uint32_t)ctx;
    dpc_runs++;
}

static int wait_for_dpcs(int n)
{
    for (int i = 0; i < 200 && dpc_runs < n; i++) {
        KeStallExecutionProcessor(1000);
    }
    return dpc_runs >= n;
}

static void test_dispatcher(void)
{
    check(KfRaiseIrql(2) == 0, "KfRaiseIrql returns the old level");
    KfLowerIrql(0);

    int64_t t0, t1;
    KeQuerySystemTime(&t0);
    KeStallExecutionProcessor(5000);
    KeQuerySystemTime(&t1);
    check(t0 > 0x01D0000000000000LL && t1 - t0 >= 30000,
          "system time and 5 ms stall");

    KeInitializeDpc(dpc, (void *)dpc_routine, (void *)0xC0FFEE);
    check(KeInsertQueueDpc(dpc, 0, 0) && wait_for_dpcs(1) &&
          dpc_context == 0xC0FFEE, "queued DPC runs");

    KeInitializeTimerEx(timer, 0);
    KeQuerySystemTime(&t0);
    KeSetTimer(timer, -20LL * 10000, dpc);
    check(KeWaitForSingleObject(timer, 0, 0, 0, 0) == 0, "wait on timer");
    KeQuerySystemTime(&t1);
    check(t1 - t0 >= 15LL * 10000 && wait_for_dpcs(2), "timer fires its DPC");

    KeSetTimer(timer, -1000LL * 10000, 0);
    check(KeCancelTimer(timer) == 1, "cancel an armed timer");
    int64_t short_wait = -10LL * 10000;
    timer[1] = 0;   /* SignalState */
    check(KeWaitForSingleObject(timer, 0, 0, 0, &short_wait) == 0x102,
          "cancelled timer times out");

    event[0] = 1 | (4u << 16);   /* SynchronizationEvent, size 4 */
    event[1] = 0;
    event[2] = event[3] = (uint32_t)&event[2];
    int64_t zero = 0;
    KeSetEvent(event, 0, 0);
    check(KeWaitForSingleObject(event, 0, 0, 0, &zero) == 0, "signalled event");
    check(KeWaitForSingleObject(event, 0, 0, 0, &zero) == 0x102,
          "synchronization event resets");

    check((MmQueryAddressProtect((void *)&failures) & 0x04) != 0,
          "MmQueryAddressProtect on data");
}

int nxdk_kernel(void)
{
    DbgPrint("KERNEL TEST BEGIN\n");
    test_sections();
    test_exceptions();
    test_dispatcher();
    DbgPrint(failures ? "KERNEL TEST FAIL (%d)\n" : "KERNEL TEST PASS\n",
             failures);
    return failures;
}
