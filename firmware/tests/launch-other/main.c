// Launch-other test for the Coppermine firmware (nxdk title).
// Like 007: Everything or Nothing, which runs its driving missions in a
// second executable on the same disc: default.xbe launches D:\second.xbe
// (a copy of itself) with launch data, and second.xbe checks it arrived.
// Both print XeImageFileName, the running executable's device path.
#include <hal/debug.h>
#include <hal/xbox.h>
#include <windows.h>
#include <string.h>
#include <xboxkrnl/xboxkrnl.h>

int main(void)
{
    char name[300];
    unsigned n = XeImageFileName->Length < sizeof(name) - 1 ? XeImageFileName->Length
                                                            : sizeof(name) - 1;
    memcpy(name, XeImageFileName->Buffer ? XeImageFileName->Buffer : "", n);
    name[n] = 0;
    DbgPrint("LAUNCH-TEST XeImageFileName: %s\n", n ? name : "(empty)");
    const char *file = strrchr(name, '\\');
    file = file ? file + 1 : name;
    if (!strcmp(file, "second.xbe")) {
        PLAUNCH_DATA_PAGE page = LaunchDataPage;
        BOOL ok = page && !strcmp((const char *)page->LaunchData, "driving level 3");
        DbgPrint("LAUNCH-TEST second.xbe got the launch data: %s\n", ok ? "ok" : "FAILED");
    } else {
        static char data[3072] = "driving level 3";
        DbgPrint("LAUNCH-TEST default.xbe: launching D:\\second.xbe\n");
        XLaunchXBEEx("D:\\second.xbe", data);
        DbgPrint("LAUNCH-TEST launch returned: FAILED\n");
    }
    for (;;) Sleep(1000);
    return 0;
}
