// Level-change test for the Coppermine firmware (nxdk title).
// Like 007: Everything or Nothing between levels: the title frees a large
// contiguous block, starts a thread, then asks for a block of the same size.
// The new thread's stack must not land in the freed block and split it.
#include <hal/debug.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#define BIG (8u << 20)
#define CHUNK (1u << 20)

static DWORD WINAPI worker(LPVOID p)
{
    (void)p;
    Sleep(INFINITE);
    return 0;
}

int main(void)
{
    static void *chunks[64];
    int n = 0;
    void *big = MmAllocateContiguousMemory(BIG);
    while (n < 64 && (chunks[n] = MmAllocateContiguousMemory(CHUNK)) != NULL)
        n++;
    DbgPrint("LEVEL-TEST big=%p, %d one-MiB chunks fill memory\n", big, n);
    if (!big || n < 2) {
        DbgPrint("LEVEL-TEST setup FAILED\n");
        for (;;) Sleep(1000);
    }

    MmFreeContiguousMemory(chunks[n / 2]);  // a small gap elsewhere
    MmFreeContiguousMemory(big);            // the level's memory
    HANDLE h = CreateThread(NULL, 0, worker, NULL, 0, NULL);  // next level's thread
    Sleep(10);
    void *again = MmAllocateContiguousMemory(BIG);
    DbgPrint("LEVEL-TEST after a new thread, 8 MiB again: %s\n", again ? "ok" : "FAILED");
    (void)h;
    for (;;)
        Sleep(1000);
    return 0;
}
