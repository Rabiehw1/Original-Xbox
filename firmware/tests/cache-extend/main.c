// Cache file extension test for the Coppermine firmware (nxdk title).
// Gladius recreates a cache file on Z: at every launch, makes it hundreds
// of MiB long and closes it. Space added by a resize must read as zeros,
// so the firmware writes zeros over it when the last handle closes; the
// game waits in NtClose meanwhile. This times that close and checks the
// new space reads back as zeros after reopening. Then it fills cache files
// while another thread reads data.bin from the disc: no disc read may
// fail or change.
#include <hal/debug.h>
#include <nxdk/mount.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#define EXTEND_MIB 256

static char block[65536];
static char dvd_buf[61440];
static volatile LONG reads_done, reads_bad, stop_reading;
static unsigned first_hash[1024];

// Reads data.bin from the disc over and over while the other thread fills
// cache files: every pass must give the same bytes and no read may fail.
static DWORD WINAPI dvd_reader(LPVOID p)
{
    (void)p;
    for (int pass = 0; !stop_reading; pass++) {
        HANDLE d = CreateFileA("D:\\data.bin", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                               FILE_FLAG_NO_BUFFERING, NULL);
        if (d == INVALID_HANDLE_VALUE) { InterlockedIncrement((LONG *)&reads_bad); return 0; }
        for (int i = 0; i < 1024 && !stop_reading; i++) {
            DWORD got = 0;
            if (!ReadFile(d, dvd_buf, sizeof(dvd_buf), &got, NULL) || got != sizeof(dvd_buf)) {
                InterlockedIncrement((LONG *)&reads_bad);
                break;
            }
            unsigned h = 2166136261u;
            for (unsigned k = 0; k < sizeof(dvd_buf); k += 61) h = (h ^ (unsigned char)dvd_buf[k]) * 16777619u;
            if (pass == 0) first_hash[i] = h;
            else if (first_hash[i] != h) InterlockedIncrement((LONG *)&reads_bad);
            InterlockedIncrement((LONG *)&reads_done);
        }
        CloseHandle(d);
    }
    return 0;
}

int main(void)
{
    DbgPrint("CACHE-TEST start\n");
    if (!nxMountDrive('E', "\\Device\\Harddisk0\\Partition1\\")) {
        DbgPrint("CACHE-TEST mount failed\n");
        for (;;) Sleep(1000);
    }
    const char *path = "E:\\cmcache.bin";
    // Leave old data behind first, so zeros can't come from a fresh disk.
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    for (int i = 0; i < (int)sizeof(block); i++) block[i] = (char)(0x5a ^ i);
    DWORD done;
    for (int i = 0; i < 64; i++) WriteFile(f, block, sizeof(block), &done, NULL);
    CloseHandle(f);
    DeleteFileA(path);

    f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    LARGE_INTEGER size; size.QuadPart = (LONGLONG)EXTEND_MIB << 20;
    SetFilePointerEx(f, size, NULL, FILE_BEGIN);
    SetEndOfFile(f);
    DWORD t0 = GetTickCount();
    CloseHandle(f);
    DWORD close_ms = GetTickCount() - t0;

    int zeros = 1;
    f = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    for (int at = 0; at < EXTEND_MIB && zeros; at += 37) {
        LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)at << 20;
        SetFilePointerEx(f, pos, NULL, FILE_BEGIN);
        if (!ReadFile(f, block, sizeof(block), &done, NULL) || done != sizeof(block)) { zeros = 0; break; }
        for (int i = 0; i < (int)sizeof(block); i++) if (block[i]) { zeros = 0; break; }
    }
    CloseHandle(f);
    DeleteFileA(path);
    DbgPrint("CACHE-TEST extend=%dMiB close=%lums zeros=%s\n", EXTEND_MIB, close_ms, zeros ? "ok" : "BAD");
    debugPrint("CACHE-TEST extend=%dMiB close=%lums zeros=%s\n", EXTEND_MIB, close_ms, zeros ? "ok" : "BAD");

    // Fill cache files while another thread reads the disc, as Gladius does.
    HANDLE reader = CreateThread(NULL, 0, dvd_reader, NULL, 0, NULL);
    for (int round = 0; round < 6; round++) {
        f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
        size.QuadPart = (LONGLONG)64 << 20;
        SetFilePointerEx(f, size, NULL, FILE_BEGIN);
        SetEndOfFile(f);
        CloseHandle(f);
        DeleteFileA(path);
        Sleep(20);
    }
    Sleep(500);
    stop_reading = 1;
    WaitForSingleObject(reader, 5000);
    DbgPrint("CACHE-TEST disc reads during fills: %ld, bad %ld\n", reads_done, reads_bad);
    debugPrint("CACHE-TEST disc reads during fills: %ld, bad %ld\n", reads_done, reads_bad);
    for (;;) Sleep(1000);
    return 0;
}
