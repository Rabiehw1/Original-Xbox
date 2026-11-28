/* SPDX-License-Identifier: GPL-2.0-or-later */

/* Public cdecl signature from nxdk's xboxkrnl/xboxkrnl.h.
 * The import library generated from nxdk's xboxkrnl.exe.def binds
 * DbgPrint by its standard ordinal (8). */
__declspec(dllimport) unsigned long __cdecl DbgPrint(const char *format, ...);

int nxdk_probe(void)
{
    DbgPrint("NXDK HOME BREW PASS\n");
    return 0;
}
