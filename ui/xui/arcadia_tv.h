// SPDX-License-Identifier: MIT
// Copyright 2026 Arcadia contributors
// Arcadia TV v1. Vendored by tools/sync-tv-adapters.py from the Arcadia repository.
#pragma once

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#endif

namespace arcadia_tv {
inline bool active()
{
#if defined(_WIN32)
    static const bool enabled = [] {
        wchar_t value[2] = {};
        return GetEnvironmentVariableW(L"ARCADIA_TV_SESSION", value, 2) == 1 &&
               value[0] == L'1';
    }();
    return enabled;
#else
    return false;
#endif
}

// Call from the native menu owner, including while paused. Open only, never toggle.
// A request during boot remains pending until the menu can actually be shown.
inline bool take_pause(bool ready = true)
{
#if defined(_WIN32)
    if (!active())
        return false;

    struct Listener {
        HANDLE event;
        Listener()
        {
            const auto name = L"Local\\Arcadia.GameMenu.Pause.v1." +
                              std::to_wstring(GetCurrentProcessId());
            event = CreateEventW(nullptr, FALSE, FALSE, name.c_str());
            if (event && GetLastError() == ERROR_ALREADY_EXISTS) {
                CloseHandle(event);
                event = nullptr;
            }
        }
        ~Listener() { if (event) CloseHandle(event); }
    };
    static Listener listener;
    return ready && listener.event && WaitForSingleObject(listener.event, 0) == WAIT_OBJECT_0;
#else
    (void)ready;
    return false;
#endif
}
} // namespace arcadia_tv
