// Dashboard-launch test for the Coppermine firmware (nxdk title).
// Like Conker: Live & Reloaded when Xbox Live can't connect: a worker
// thread asks for the dashboard's network settings by quick reboot
// (LDT_LAUNCH_DASHBOARD, reason 6) and names the disc's dashupdate.xbe as
// the dashboard, while the first thread keeps running. Coppermine has no
// dashboard: it must end every thread, not start dashupdate.xbe (a copy of
// this program), and after A is pressed start default.xbe again with no
// launch data. A file on the hard disk tells the first run from the restart.
// Layouts and constants from nxdk's xboxkrnl.h.
#include <hal/debug.h>
#include <hal/xbox.h>
#include <nxdk/mount.h>
#include <windows.h>
#include <string.h>
#include <xboxkrnl/xboxkrnl.h>

#define MARKER "E:\\dashboard-test.txt"

static void write_marker(const char *text)
{
    HANDLE f = CreateFileA(MARKER, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD done = 0;
    if (f == INVALID_HANDLE_VALUE ||
        !WriteFile(f, text, (DWORD)strlen(text), &done, NULL) ||
        done != strlen(text)) {
        DbgPrint("DASH-TEST could not write the marker: FAILED\n");
    }
    if (f != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
    }
}

static void read_marker(char *text, DWORD room)
{
    text[0] = 0;
    HANDLE f = CreateFileA(MARKER, GENERIC_READ, 0, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD done = 0;
    if (ReadFile(f, text, room - 1, &done, NULL)) {
        text[done] = 0;
    }
    CloseHandle(f);
}

static DWORD WINAPI ask_for_dashboard(LPVOID unused)
{
    (void)unused;
    PLAUNCH_DATA_PAGE page = MmAllocateContiguousMemory(sizeof(LAUNCH_DATA_PAGE));
    if (!page) {
        DbgPrint("DASH-TEST no memory for the launch page: FAILED\n");
        return 1;
    }
    MmPersistContiguousMemory(page, sizeof(LAUNCH_DATA_PAGE), TRUE);
    memset(page, 0, sizeof(LAUNCH_DATA_PAGE));
    page->Header.dwLaunchDataType = LDT_LAUNCH_DASHBOARD;
    page->Header.dwTitleId = CURRENT_XBE_HEADER->CertificateHeader->TitleID;
    strcpy(page->Header.szLaunchPath, "\\Device\\CdRom0;dashupdate.xbe");
    *(DWORD *)page->LaunchData = LDT_LAUNCH_DASHBOARD_REASON_NETWORK;
    LaunchDataPage = page;
    DbgPrint("DASH-TEST asking for the dashboard (network settings)\n");
    HalReturnToFirmware(HalQuickRebootRoutine);
    DbgPrint("DASH-TEST quick reboot returned: FAILED\n");
    return 1;
}

int main(void)
{
    char name[300];
    unsigned n = XeImageFileName->Length < sizeof(name) - 1 ? XeImageFileName->Length
                                                            : sizeof(name) - 1;
    memcpy(name, XeImageFileName->Buffer ? XeImageFileName->Buffer : "", n);
    name[n] = 0;
    DbgPrint("DASH-TEST XeImageFileName: %s\n", n ? name : "(empty)");
    const char *file = strrchr(name, '\\');
    file = file ? file + 1 : name;
    if (!strcmp(file, "dashupdate.xbe")) {
        DbgPrint("DASH-TEST dashupdate.xbe ran: FAILED\n");
        for (;;) Sleep(1000);
    }

    if (!nxMountDrive('E', "\\Device\\Harddisk0\\Partition1\\")) {
        DbgPrint("DASH-TEST could not mount E: FAILED\n");
    }
    char marker[16];
    read_marker(marker, sizeof(marker));
    if (!strcmp(marker, "asked")) {
        DbgPrint("DASH-TEST restarted after the dashboard request: ok\n");
        DbgPrint("DASH-TEST no launch data after the restart: %s\n",
                 LaunchDataPage ? "FAILED" : "ok");
        write_marker("done");
        for (;;) Sleep(1000);
    }

    write_marker("asked");
    HANDLE worker = CreateThread(NULL, 0, ask_for_dashboard, NULL, 0, NULL);
    if (!worker) {
        DbgPrint("DASH-TEST could not start the worker: FAILED\n");
    }
    // Keep this thread busy, as a game's other threads are: the quick
    // reboot has to end it too.
    for (unsigned i = 0;; i++) {
        Sleep(100);
        if (i == 100) {
            DbgPrint("DASH-TEST first thread still running 10 s later: FAILED\n");
        }
    }
    return 0;
}
