/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Structured exception handling for titles: CPU faults in title code are
 * passed to the title's handler chain at FS:[0], plus RtlRaiseException,
 * RtlUnwind, KeBugCheck and DbgBreakPoint.
 *
 * Sources: EXCEPTION_RECORD, CONTEXT, exception flags and the export
 * signatures from XboxDev/nxdk's xboxdef.h/xboxkrnl.h; the x86 handler
 * chain (registration records linked from FS:[0], ending at 0xFFFFFFFF,
 * cdecl handlers returning an EXCEPTION_DISPOSITION) and NTSTATUS codes
 * from Microsoft's public Win32/WDK documentation. Original code.
 */
#include <stddef.h>
#include <stdint.h>

#include "console.h"
#include "cpu.h"
#include "idt.h"
#include "sched.h"
#include "mm.h"
#include "wait-trace.h"
#include "xbox-thread.h"
#include "xbox-calltrace.h"
#include "xbox-kernel.h"
#include "xbox-memory.h"

#define STDCALL __attribute__((stdcall))

#define EXCEPTION_NONCONTINUABLE 0x01u
#define EXCEPTION_UNWINDING      0x02u
#define EXCEPTION_EXIT_UNWIND    0x04u

#define DISPOSITION_CONTINUE_EXECUTION 0
#define DISPOSITION_CONTINUE_SEARCH    1
#define DISPOSITION_NESTED_EXCEPTION   2

#define CONTEXT_CONTROL_INTEGER 0x00010003u
#define CHAIN_END   0xFFFFFFFFu
#define MAX_FRAMES  4096u

#define STATUS_UNWIND                      0xC0000027u
#define STATUS_NONCONTINUABLE_EXCEPTION    0xC0000025u
#define STATUS_INVALID_DISPOSITION         0xC0000026u
#define STATUS_ACCESS_VIOLATION            0xC0000005u
#define STATUS_INTEGER_DIVIDE_BY_ZERO      0xC0000094u
#define STATUS_INTEGER_OVERFLOW            0xC0000095u
#define STATUS_ARRAY_BOUNDS_EXCEEDED       0xC000008Cu
#define STATUS_ILLEGAL_INSTRUCTION         0xC000001Du
#define STATUS_FLOAT_INVALID_OPERATION     0xC0000090u
#define STATUS_FLOAT_MULTIPLE_TRAPS        0xC00002B5u
#define STATUS_DATATYPE_MISALIGNMENT       0x80000002u
#define STATUS_SINGLE_STEP                 0x80000004u

struct exception_record {
    uint32_t code, flags, record, address, parameter_count;
    uint32_t information[15];
};

struct xbox_context {
    uint32_t flags;
    uint8_t float_save[0x204];
    uint32_t edi, esi, ebx, edx, ecx, eax, ebp, eip, cs, eflags, esp, ss;
};

_Static_assert(sizeof(struct exception_record) == 0x50, "EXCEPTION_RECORD");
_Static_assert(offsetof(struct xbox_context, edi) == 0x208, "CONTEXT");
_Static_assert(offsetof(struct xbox_context, eip) == 0x224, "CONTEXT");
_Static_assert(offsetof(struct xbox_context, esp) == 0x230, "CONTEXT");
_Static_assert(sizeof(struct xbox_context) == 0x238, "CONTEXT");

struct registration {
    uint32_t next;
    uint32_t handler;
};

extern void xbox_seh_fault_entry(void);
extern _Noreturn void xbox_resume_context(const struct xbox_context *ctx);

/* Per-task scratch the fault handler fills before resuming at
 * xbox_seh_fault_entry, which copies it onto the title stack. */
#define SCRATCH_BYTES 0x290
static _Alignas(16) uint8_t scratch[16][SCRATCH_BYTES];
_Static_assert(SCRATCH_BYTES >= sizeof(struct exception_record) +
                                sizeof(struct xbox_context), "scratch");

static uint32_t chain_head(void)
{
    uint32_t head;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(head));
    return head;
}

static void set_chain_head(uint32_t head)
{
    __asm__ volatile("movl %0, %%fs:0" : : "r"(head) : "memory");
}

static _Noreturn void title_fatal(const char *what, uint32_t code,
                                  uint32_t address)
{
    kprintf("\n*** Title %s: code %08x at %08x\n", what, code, address);
    kprintf("[fw-status] crashed: title %s %08x at %08x\n", what, code,
            address);
    for (;;) {
        cpu_cli();
        cpu_hlt();
    }
}

/* What a crash log needs to find the cause without the title's code: the
 * faulting access, the registers and the top of the stack. */
static void report_fault(const struct exception_record *record,
                         const struct xbox_context *ctx)
{
    xbox_trace_dump(512);
    kprintf("  [kernel] faulting task %u\n", sched_current_id());
    if (record->code == 0xC0000005u && record->parameter_count >= 2) {
        kprintf("  [kernel] access violation: %s %08x\n",
                record->information[0] ? "write to" : "read from",
                record->information[1]);
    }
    kprintf("  [kernel] eax=%08x ebx=%08x ecx=%08x edx=%08x\n",
            ctx->eax, ctx->ebx, ctx->ecx, ctx->edx);
    kprintf("  [kernel] esi=%08x edi=%08x ebp=%08x esp=%08x eflags=%08x\n",
            ctx->esi, ctx->edi, ctx->ebp, ctx->esp, ctx->eflags);
    if (mm_ram_range_present(ctx->esp, 16 * 4)) {
        const uint32_t *stack = (const uint32_t *)ctx->esp;
        for (int row = 0; row < 16; row += 4) {
            kprintf("  [kernel] stack+%02x: %08x %08x %08x %08x\n", row * 4,
                    stack[row], stack[row + 1], stack[row + 2], stack[row + 3]);
        }
    }
    /* Where the data registers point, then the title's memory and threads:
     * a null from a full pool shows which allocations filled it. */
    const uint32_t pointers[] = {ctx->ebx, ctx->esi, ctx->edi, ctx->ebp};
    for (unsigned i = 0; i < sizeof(pointers) / sizeof(pointers[0]); i++) {
        if (pointers[i] >= 0x10000u) {
            xbox_memory_describe(pointers[i]);
        }
    }
    xbox_memory_report();
    xbox_threads_report();
    wait_trace_report();
}

static bool valid_frame(uint32_t frame)
{
    return frame && frame != CHAIN_END && (frame & 3) == 0;
}

/* Walk the handler chain. Returns true if a handler asked to continue
 * execution with (possibly modified) ctx. */
static bool dispatch(struct exception_record *record, struct xbox_context *ctx)
{
    uint32_t frame = chain_head();
    uint16_t fs;
    __asm__ volatile ("mov %%fs, %0" : "=rm"(fs));

    for (uint32_t n = 0; n < MAX_FRAMES && valid_frame(frame); n++) {
        const struct registration *reg = (const struct registration *)frame;
        uint32_t dispatcher_context = 0;
        uint32_t args[4] = { (uint32_t)record, frame, (uint32_t)ctx,
                             (uint32_t)&dispatcher_context };
        uint32_t disposition = xbox_call_title(fs, reg->handler, 4, args);

        if (disposition == DISPOSITION_CONTINUE_EXECUTION) {
            static unsigned logged;
            if (logged < 8) {
                logged++;
                kprintf("  [kernel] handler %08x continues %08x at eip=%08x "
                        "esp=%08x eflags=%08x flags=%08x\n", reg->handler,
                        record->code, ctx->eip, ctx->esp, ctx->eflags, ctx->flags);
            }
            if (record->flags & EXCEPTION_NONCONTINUABLE) {
                title_fatal("exception not continuable",
                            STATUS_NONCONTINUABLE_EXCEPTION, record->address);
            }
            return true;
        }
        if (disposition != DISPOSITION_CONTINUE_SEARCH &&
            disposition != DISPOSITION_NESTED_EXCEPTION) {
            title_fatal("exception handler returned a bad disposition",
                        STATUS_INVALID_DISPOSITION, record->address);
        }
        frame = reg->next;
    }
    return false;
}

/* Reached on the title stack after a CPU fault (see xbox-kernel.asm). */
_Noreturn void xbox_seh_dispatch_fault(struct exception_record *record,
                                       struct xbox_context *ctx);
_Noreturn void xbox_seh_dispatch_fault(struct exception_record *record,
                                       struct xbox_context *ctx)
{
    if (dispatch(record, ctx)) {
        xbox_resume_context(ctx);
    }
    report_fault(record, ctx);
    title_fatal("exception not handled", record->code, record->address);
}

static uint32_t fault_status(const struct isr_frame *f, uint32_t *params,
                             uint32_t *count)
{
    *count = 0;
    switch (f->vector) {
    case 0:  return STATUS_INTEGER_DIVIDE_BY_ZERO;
    case 1:  return STATUS_SINGLE_STEP;
    case 4:  return STATUS_INTEGER_OVERFLOW;
    case 5:  return STATUS_ARRAY_BOUNDS_EXCEEDED;
    case 6:  return STATUS_ILLEGAL_INSTRUCTION;
    case 13:
        params[0] = 0;
        params[1] = 0xFFFFFFFFu;
        *count = 2;
        return STATUS_ACCESS_VIOLATION;
    case 14:
        params[0] = (f->error_code >> 1) & 1;   /* 1 = write */
        params[1] = read_cr2();
        *count = 2;
        return STATUS_ACCESS_VIOLATION;
    case 16: return STATUS_FLOAT_INVALID_OPERATION;
    case 17: return STATUS_DATATYPE_MISALIGNMENT;
    case 19: return STATUS_FLOAT_MULTIPLE_TRAPS;
    default: return 0;
    }
}

bool xbox_seh_fault(struct isr_frame *f)
{
    unsigned task = sched_current_id();
    if (!xbox_title_fs() || !xbox_in_title_image(f->eip) || task >= 16) {
        return false;
    }
    uint32_t params[2];
    uint32_t count;
    uint32_t status = fault_status(f, params, &count);
    if (!status) {
        return false;
    }
    {
        static uint32_t logged, total;
        total++;
        if (logged < 8) {
            logged++;
            kprintf("  [kernel] title fault %08x at %08x (param %08x %08x), "
                    "to the title's handlers\n", status, f->eip,
                    count > 0 ? params[0] : 0, count > 1 ? params[1] : 0);
            if (status == STATUS_ACCESS_VIOLATION && count > 1) {
                xbox_memory_describe(params[1]);
                kprintf("  [kernel] fault registers esp=%08x ebp=%08x esi=%08x "
                        "edi=%08x task %u\n", (uint32_t)&f->eflags + 4, f->ebp,
                        f->esi, f->edi, task);
                xbox_trace_dump_task(task);
            }
        } else if ((total & (total - 1)) == 0) {
            kprintf("  [kernel] title faults so far: %u (latest %08x at %08x)\n",
                    total, status, f->eip);
        }
    }

    struct exception_record *record = (struct exception_record *)scratch[task];
    struct xbox_context *ctx = (struct xbox_context *)(scratch[task] +
                                                       sizeof(*record));
    *record = (struct exception_record){
        .code = status, .address = f->eip, .parameter_count = count,
    };
    for (uint32_t i = 0; i < count; i++) {
        record->information[i] = params[i];
    }
    for (size_t i = 0; i < sizeof(ctx->float_save); i++) {
        ctx->float_save[i] = 0;
    }
    ctx->flags = CONTEXT_CONTROL_INTEGER;
    ctx->edi = f->edi;
    ctx->esi = f->esi;
    ctx->ebx = f->ebx;
    ctx->edx = f->edx;
    ctx->ecx = f->ecx;
    ctx->eax = f->eax;
    ctx->ebp = f->ebp;
    ctx->eip = f->eip;
    ctx->cs = f->cs;
    ctx->eflags = f->eflags;
    /* Same privilege level: the CPU pushed no ESP, so the title's ESP at
     * the fault is just above the hardware frame. */
    ctx->esp = (uint32_t)&f->eflags + 4;
    ctx->ss = 0x10;

    f->eip = (uint32_t)xbox_seh_fault_entry;
    f->eax = (uint32_t)scratch[task];
    f->eflags &= ~0x100u;               /* no single-step into the entry */
    return true;
}

/* ---- RtlRaiseException ---------------------------------------------------
 * The assembly entry (below) captures the caller's registers into a
 * CONTEXT and calls here. Continuing resumes right after the call. */
_Noreturn void xbox_seh_raise(struct exception_record *record,
                              struct xbox_context *ctx);
_Noreturn void xbox_seh_raise(struct exception_record *record,
                              struct xbox_context *ctx)
{
    if (!record) {
        title_fatal("raised a null exception record", 0, ctx->eip);
    }
    record->address = ctx->eip;
    if (dispatch(record, ctx)) {
        xbox_resume_context(ctx);
    }
    report_fault(record, ctx);
    title_fatal("exception not handled", record->code, record->address);
}

/* ---- RtlUnwind ------------------------------------------------------------
 * Calls each handler from FS:[0] up to (not including) target_frame with
 * the unwinding flags, unlinking each one. The assembly entry handles the
 * return: to the caller, or to target_ip with EAX = return value. */
void xbox_seh_unwind(uint32_t target_frame, struct exception_record *record,
                     uint32_t caller_ip);
void xbox_seh_unwind(uint32_t target_frame, struct exception_record *record,
                     uint32_t caller_ip)
{
    struct exception_record local = { .code = STATUS_UNWIND,
                                      .address = caller_ip };
    if (!record) {
        record = &local;
    }
    record->flags |= EXCEPTION_UNWINDING;
    if (!target_frame) {
        record->flags |= EXCEPTION_EXIT_UNWIND;
    }

    uint16_t fs;
    __asm__ volatile ("mov %%fs, %0" : "=rm"(fs));
    uint32_t frame = chain_head();
    struct xbox_context ctx = { .flags = CONTEXT_CONTROL_INTEGER,
                                .eip = caller_ip };

    for (uint32_t n = 0; n < MAX_FRAMES && valid_frame(frame); n++) {
        if (frame == target_frame) {
            return;
        }
        const struct registration *reg = (const struct registration *)frame;
        uint32_t dispatcher_context = 0;
        uint32_t args[4] = { (uint32_t)record, frame, (uint32_t)&ctx,
                             (uint32_t)&dispatcher_context };
        xbox_call_title(fs, reg->handler, 4, args);
        frame = reg->next;
        set_chain_head(frame);
    }
    if (target_frame && frame != target_frame) {
        title_fatal("unwind target not on the handler chain", STATUS_UNWIND,
                    caller_ip);
    }
}

/* ---- KeBugCheck, DbgBreakPoint ------------------------------------------- */

static void STDCALL __attribute__((noreturn)) ke_bug_check(uint32_t code)
{
    title_fatal("called KeBugCheck", code,
                (uint32_t)__builtin_return_address(0));
}

static void STDCALL dbg_break_point(void)
{
    /* No debugger is attached: note it and carry on. */
    kprintf("  [kernel] DbgBreakPoint from %08x (no debugger, continuing)\n",
            (uint32_t)__builtin_return_address(0));
}

extern void xbox_rtl_raise_exception(void);
extern void xbox_rtl_unwind(void);

uint32_t xbox_seh_export(uint32_t ordinal)
{
    switch (ordinal) {
    case 5:   return (uint32_t)dbg_break_point;
    case 95:  return (uint32_t)ke_bug_check;
    case 302: return (uint32_t)xbox_rtl_raise_exception;
    case 312: return (uint32_t)xbox_rtl_unwind;
    default:  return 0;
    }
}
