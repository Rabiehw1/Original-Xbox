// SPDX-License-Identifier: MIT
/** @file tv_pcm.h
 *  @brief Session-local stereo PCM transport between Reality and Helios.
 */
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

namespace tv_pcm {
  constexpr DWORD frames = 65536;  ///< Power of two so counter wrap is harmless.
  /** @brief One producer and a read-only receiver, sharing 48 kHz signed stereo. */
  struct data {
    volatile DWORD end;
    DWORD stereo[frames];
  };

  /** @brief Keep the mapping alive across the transition from movie to game. */
  struct channel {
    HANDLE file = nullptr;
    data *view = nullptr;
    DWORD cursor = 0;
    channel() = default;
    channel(const channel &) = delete;
    channel &operator=(const channel &) = delete;
    ~channel() { close(); }

    /** @brief Release both handles when the verified game exits. */
    void close() {
      if (view) UnmapViewOfFile(view);
      if (file) CloseHandle(file);
      view = nullptr;
      file = nullptr;
    }

    /** @brief Only the producer creates storage. Never substitute the desktop mix. */
    bool open(DWORD pid, bool writer) {
      close();
      auto name = L"Local\\Arcadia.TV.PCM1." + std::to_wstring(pid);
      file = writer ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(data), name.c_str())
                    : OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
      if (!file) return false;
      view = static_cast<data *>(MapViewOfFile(file, writer ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, sizeof(data)));
      if (!view) { close(); return false; }
      DWORD end = view->end;
      cursor = end > 1440 ? end - 1440 : 0;
      return true;
    }

    /** @brief Publish a complete block before updating the frame counter. */
    void send(const void *pcm, unsigned count) {
      DWORD at = view->end;
      for (unsigned i = 0; i < count; ++i)
        memcpy(&view->stereo[(at + i) % frames], static_cast<const BYTE *>(pcm) + 4 * i, 4);
      MemoryBarrier();
      view->end = at + count;
    }

    /** @brief Read into a pre-silenced interleaved output, bounding reconnect latency. */
    unsigned receive(float *out, unsigned count, unsigned channels) {
      if (!view || channels < 2) return 0;
      DWORD end = view->end;
      MemoryBarrier();
      if (end - cursor > 5760) cursor = end - 1440;
      unsigned i = 0;
      for (; i < count && cursor != end; ++i, ++cursor) {
        DWORD pair = view->stereo[cursor % frames];
        out[i * channels] = int16_t(pair) / 32768.f;
        out[i * channels + 1] = int16_t(pair >> 16) / 32768.f;
      }
      return i;
    }
  };
}
