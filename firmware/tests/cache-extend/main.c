// Cache file extension test for the Coppermine firmware (nxdk title).
// Gladius recreates a cache file on Z: at every launch, makes it hundreds
// of MiB long and closes it. Space added by a resize must read as zeros,
// so the firmware writes zeros over it when the last handle closes; the
// game waits in NtClose meanwhile. This times that close and checks the
// new space reads back as zeros after reopening.
#include <hal/debug.h>
#include <nxdk/mount.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>

#define EXTEND_MIB 256

static char block[65536];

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
    for (;;) Sleep(1000);
    return 0;
}
