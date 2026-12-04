// Thread-start ordering test for the Coppermine firmware (nxdk title).
// The creator starts a worker, then stores its handle and does about a
// millisecond of set-up before marking the shared data ready, the way a
// game hands a new thread its handle and callbacks. On real hardware a new
// thread of equal priority doesn't run until its creator waits or its
// quantum ends, so the worker always finds the data ready.
#include <hal/debug.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

static volatile HANDLE g_handle;
static volatile LONG g_ready;
static volatile LONG g_ok, g_early;

static DWORD WINAPI worker(LPVOID p)
{
    (void)p;
    if (g_handle != NULL && g_ready)
        InterlockedIncrement((LONG *)&g_ok);
    else
        InterlockedIncrement((LONG *)&g_early);
    return 0;
}

int main(void)
{
    DbgPrint("RACE-TEST start\n");
    for (int round = 0; round < 300; round++) {
        if (round % 50 == 0)
            DbgPrint("RACE-TEST round %d ok=%ld early=%ld at %lu ms\n", round, g_ok, g_early,
                     (ULONG)(KeQueryInterruptTime() / 10000));
        g_handle = NULL;
        g_ready = 0;
        HANDLE h = CreateThread(NULL, 0, worker, NULL, 0, NULL);
        g_handle = h;
        ULONGLONG start = KeQueryInterruptTime();
        while (KeQueryInterruptTime() - start < 10000) { } // 1 ms of set-up
        g_ready = 1;
        ULONGLONG waited = KeQueryInterruptTime();
        WaitForSingleObject(h, INFINITE);
        waited = KeQueryInterruptTime() - waited;
        if (round < 3)
            DbgPrint("RACE-TEST round %d: thread exit seen after %lu us\n", round, (ULONG)(waited / 10));
        CloseHandle(h);
    }
    DbgPrint("RACE-TEST rounds=300 ok=%ld early=%ld\n", g_ok, g_early);
    debugPrint("RACE-TEST ok=%ld early=%ld\n", g_ok, g_early);
    for (;;)
        Sleep(1000);
    return 0;
}
