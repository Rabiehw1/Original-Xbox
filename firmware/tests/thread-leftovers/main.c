// Thread-leftovers test for the Coppermine firmware (nxdk title).
// A thread leaves a record on its stack, published through a global, and
// exits. The title then allocates memory as games do. Freed memory keeps
// its contents for a while on the console, and 007: Everything or Nothing
// relies on that: it follows such a record when it starts its next movie
// thread. Then the title allocates nearly all free memory, which must still
// succeed: held pages are released when an allocation needs them.
#include <hal/debug.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#define MAGIC 0x52454344u  // "RECD"

struct record {
    DWORD magic;
    DWORD self;
    DWORD words[30];
};

static struct record *volatile g_record;
static HANDLE g_done;

static DWORD WINAPI worker(LPVOID p)
{
    (void)p;
    struct record r;
    r.magic = MAGIC;
    r.self = (DWORD)&r;
    for (int i = 0; i < 30; i++)
        r.words[i] = MAGIC + i;
    g_record = &r;
    ExitThread(0);  // exits with r still in a live frame, as games' records are
    return 0;
}

static int record_intact(void)
{
    struct record *r = g_record;
    if (r->magic != MAGIC || r->self != (DWORD)r)
        return 0;
    for (int i = 0; i < 30; i++)
        if (r->words[i] != MAGIC + i)
            return 0;
    return 1;
}

int main(void)
{
    HANDLE h = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    Sleep(50);  // let the kernel finish with the thread
    DbgPrint("LEFTOVERS-TEST record %s after the thread exited\n",
             record_intact() ? "intact" : "overwritten");

    // Allocations a game makes between two threads.
    int kept = 1;
    for (int i = 0; i < 16; i++) {
        void *c = MmAllocateContiguousMemory(64 * 1024);
        if (c)
            memset(c, 0xA5, 64 * 1024);
        PVOID v = NULL;
        SIZE_T size = 64 * 1024;
        if (NT_SUCCESS(NtAllocateVirtualMemory(&v, 0, &size, MEM_COMMIT, PAGE_READWRITE)))
            memset(v, 0x5A, size);
        kept &= record_intact();
    }
    DbgPrint("LEFTOVERS-TEST record %s after 16 allocations\n", kept ? "intact" : "overwritten");

    // Memory pressure: take nearly everything in 64 KiB pieces.
    MM_STATISTICS stats;
    stats.Length = sizeof(stats);
    MmQueryStatistics(&stats);
    ULONG wanted = stats.AvailablePages > 64 ? stats.AvailablePages - 64 : 0;
    ULONG got = 0;
    while (got + 16 <= wanted) {
        void *c = MmAllocateContiguousMemory(64 * 1024);
        if (!c)
            break;
        got += 16;
    }
    DbgPrint("LEFTOVERS-TEST pressure: wanted %lu pages, got %lu (%s)\n", wanted, got,
             got + 16 > wanted ? "ok" : "FAILED");
    for (;;)
        Sleep(1000);
    return 0;
}
