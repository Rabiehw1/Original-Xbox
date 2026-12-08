// Disc timing test for the Coppermine firmware (nxdk title).
// Reads D:\data.bin whole, then in small pieces at scattered offsets and in
// sequential chunks, and checks every piece against the whole read. While
// the main thread reads, a lower-priority thread counts: a synchronous read
// waits for the drive, so that thread must get to run (as on the console).
#include <hal/debug.h>
#include <windows.h>
#include <stdlib.h>
#include <string.h>

static volatile LONG counter;
static volatile LONG stop;

static DWORD WINAPI count_thread(LPVOID p)
{
    (void)p;
    while (!stop) {
        InterlockedIncrement(&counter);
        for (volatile int i = 0; i < 1000; i++) { }
    }
    return 0;
}

static BOOL read_at(HANDLE f, DWORD offset, void *out, DWORD size)
{
    DWORD got = 0;
    if (SetFilePointer(f, (LONG)offset, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER)
        return FALSE;
    return ReadFile(f, out, size, &got, NULL) && got == size;
}

int main(void)
{
    HANDLE f = CreateFileA("D:\\data.bin", GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        DbgPrint("DISC-TEST open FAILED\n");
        for (;;) Sleep(1000);
    }
    DWORD size = GetFileSize(f, NULL);
    unsigned char *all = malloc(size), *piece = malloc(65536);
    DWORD t0 = GetTickCount();
    BOOL ok = all && piece && read_at(f, 0, all, size);
    DWORD t1 = GetTickCount();
    DbgPrint("DISC-TEST whole read of %lu bytes: %s, %lu ms\n", size, ok ? "ok" : "FAILED",
             t1 - t0);

    HANDLE h = CreateThread(NULL, 0, count_thread, NULL, 0, NULL);
    SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
    Sleep(20);
    LONG before = counter;

    unsigned seed = 12345, bad = 0;
    t0 = GetTickCount();
    for (int i = 0; i < 40 && ok; i++) {
        seed = seed * 1103515245u + 12345u;
        DWORD len = 1 + (seed >> 8) % 6000;
        DWORD off = (seed >> 4) % (size - len);
        if (!read_at(f, off, piece, len) || memcmp(piece, all + off, len))
            bad++;
    }
    t1 = GetTickCount();
    DbgPrint("DISC-TEST random reads match: %s (%u bad), 40 reads in %lu ms\n",
             ok && !bad ? "ok" : "FAILED", bad, t1 - t0);

    t0 = GetTickCount();
    for (DWORD off = 0; off < size && ok; off += 65536) {
        if (!read_at(f, off, piece, 65536) || memcmp(piece, all + off, 65536))
            bad++;
    }
    t1 = GetTickCount();
    /* 007's archive loader: a 16-byte header, then the directory from
     * offset 16 into a heap buffer that is not page aligned. */
    for (int k = 0; k < 4 && ok; k++) {
        static const DWORD starts[] = {16, 2050, 4096 + 16, 77777};
        static const DWORD lengths[] = {153700, 150000, 131072 + 100, 200001};
        unsigned char *big = malloc(lengths[k] + 0x800);
        unsigned char *dst = big + 0x6f0;
        BOOL same = big && read_at(f, starts[k], dst, lengths[k]) &&
                    !memcmp(dst, all + starts[k], lengths[k]);
        if (!same)
            bad++;
        DbgPrint("DISC-TEST unaligned read %lu at %lu: %s\n", lengths[k], starts[k],
                 same ? "ok" : "FAILED");
        free(big);
    }
    LONG during = counter - before;
    stop = 1;
    DbgPrint("DISC-TEST sequential 64 KiB reads match: %s, %lu ms\n",
             ok && !bad ? "ok" : "FAILED", t1 - t0);
    DbgPrint("DISC-TEST other thread ran during reads: %s (%ld counts)\n",
             during > 0 ? "ok" : "FAILED", during);
    for (;;) Sleep(1000);
    return 0;
}
