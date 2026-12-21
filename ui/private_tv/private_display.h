// SPDX-License-Identifier: MIT
/** @file private_display.h
 *  @brief Identify the dedicated extended Windows display without relying on numbering.
 */
#pragma once
#include <windows.h>

namespace private_tv {
  /** @brief Accept exactly one non-primary virtual adapter with no overlap or clones. */
  inline bool locate(MONITORINFOEXW &result) {
    struct scan {
      MONITORINFOEXW *target;
      int found;
    } state {&result, 0};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM l) -> BOOL {
      MONITORINFOEXW info {};
      info.cbSize = sizeof(info);
      if (!GetMonitorInfoW(m, &info) || (info.dwFlags & MONITORINFOF_PRIMARY)) return TRUE;
      DISPLAY_DEVICEW dev {};
      dev.cb = sizeof(dev);
      for (DWORD i=0; EnumDisplayDevicesW(nullptr, i, &dev, 0); ++i) {
        if (!_wcsicmp(dev.DeviceName,info.szDevice) && !_wcsicmp(dev.DeviceString,L"Virtual Display Driver")
            && (dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
          auto &s = *reinterpret_cast<scan *>(l);
          *s.target = info;
          ++s.found;
        }
      }
      return TRUE;
    }, reinterpret_cast<LPARAM>(&state));
    if (state.found != 1) return false;
    return EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT r, LPARAM l) -> BOOL {
      auto &target = *reinterpret_cast<MONITORINFOEXW *>(l);
      MONITORINFOEXW info {};
      info.cbSize = sizeof(info);
      RECT overlap;
      return GetMonitorInfoW(m, &info) && (!_wcsicmp(info.szDevice, target.szDevice) ||
        !IntersectRect(&overlap, r, &target.rcMonitor));
    }, reinterpret_cast<LPARAM>(&result)) != FALSE;
  }
}

// SDL's normal creation path can activate the window before it is moved.
// Limit activation suppression to the dedicated TV rendering thread.
namespace private_tv {
  inline LRESULT CALLBACK passive(int code, WPARAM w, LPARAM l) {
    if (code == HCBT_ACTIVATE || code == HCBT_SETFOCUS) return 1;
    if (code == HCBT_CREATEWND) {
      auto *cs = reinterpret_cast<CBT_CREATEWNDW *>(l)->lpcs;
      if (!(cs->style & WS_CHILD)) {
        cs->dwExStyle |= WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        cs->dwExStyle &= ~WS_EX_APPWINDOW;
        MONITORINFOEXW tv {};
        if (locate(tv)) { cs->x = tv.rcMonitor.left; cs->y = tv.rcMonitor.top; }
      }
    }
    return CallNextHookEx(nullptr, code, w, l);
  }
  // This callback lives in reality-video.dll. Remove it on every renderer
  // teardown, including initialization failures, before the DLL is unloaded.
  class ActivationGuard {
    HHOOK hook = nullptr;
  public:
    ActivationGuard() = default;
    ActivationGuard(const ActivationGuard &) = delete;
    ActivationGuard &operator=(const ActivationGuard &) = delete;
    ~ActivationGuard() { if (hook) UnhookWindowsHookEx(hook); }
    bool install() {
      if (!hook) hook = SetWindowsHookExW(WH_CBT, passive, nullptr, GetCurrentThreadId());
      return hook != nullptr;
    }
  };
  inline bool place(HWND hwnd) {
    MONITORINFOEXW tv {};
    if (!hwnd || !locate(tv)) return false;
    auto r = tv.rcMonitor;
    SetWindowLongPtrW(hwnd, GWL_STYLE, (GetWindowLongPtrW(hwnd, GWL_STYLE) & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
    // Arcadia deliberately excludes tool windows when looking for the game.
    // NOACTIVATE keeps the game out of the foreground without that flag.
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                      (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & ~(WS_EX_APPWINDOW | WS_EX_TOOLWINDOW)) |
                      WS_EX_NOACTIVATE);
    return SetWindowPos(hwnd, HWND_TOPMOST, r.left, r.top, r.right-r.left, r.bottom-r.top,
                        SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW) != FALSE;
  }
}
