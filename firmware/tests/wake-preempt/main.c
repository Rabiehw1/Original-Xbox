// Wake preemption test for the Coppermine firmware (nxdk title).
// On the console, a kernel call that makes a thread of higher priority
// than its caller ready to run switches to it before the call returns.
// Gladius relies on this: a low-priority thread resumes a high-priority
// worker and suspends it again straight after, so the worker only ever
// runs in the moment the resume preempts its caller.
//
// Resume: the worker (highest priority) counts and sleeps 1 ms; main
// (lowest priority) lets the sleep end while the worker is suspended,
// then resumes and at once suspends it. The count must have moved.
// Event: main sets an event a high-priority waiter is blocked on; the
// waiter must have run before SetEvent returns.
#include <hal/debug.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#define ROUNDS 200

static volatile LONG g_count;
static volatile LONG g_seen;
static HANDLE g_event;

static DWORD WINAPI counter(LPVOID p)
{
    (void)p;
    for (;;) {
        InterlockedIncrement((LONG *)&g_count);
        Sleep(1);
    }
    return 0;
}

static DWORD WINAPI waiter(LPVOID p)
{
    (void)p;
    for (;;) {
        WaitForSingleObject(g_event, INFINITE);
        InterlockedIncrement((LONG *)&g_seen);
    }
    return 0;
}

int main(void)
{
    DbgPrint("WAKE-TEST start\n");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);

    HANDLE worker = CreateThread(NULL, 0, counter, NULL, CREATE_SUSPENDED, NULL);
    SetThreadPriority(worker, THREAD_PRIORITY_HIGHEST);
    int resume_ok = 0;
    for (int round = 0; round < ROUNDS; round++) {
        Sleep(3); // the worker's 1 ms sleep ends while it is suspended
        LONG before = g_count;
        ResumeThread(worker);
        SuspendThread(worker);
        if (g_count != before)
            resume_ok++;
    }

    g_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    HANDLE w = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
    SetThreadPriority(w, THREAD_PRIORITY_HIGHEST);
    Sleep(10);
    int event_ok = 0;
    for (int round = 0; round < ROUNDS; round++) {
        LONG before = g_seen;
        SetEvent(g_event);
        if (g_seen != before)
            event_ok++;
        Sleep(1);
    }

    DbgPrint("WAKE-TEST resume ok=%d/%d event ok=%d/%d\n", resume_ok, ROUNDS, event_ok, ROUNDS);
    debugPrint("WAKE-TEST resume ok=%d/%d event ok=%d/%d\n", resume_ok, ROUNDS, event_ok, ROUNDS);
    for (;;)
        Sleep(1000);
    return 0;
}
