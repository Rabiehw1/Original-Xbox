// SPDX-License-Identifier: MIT
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "private_display.h"
#include "tv_pcm.h"
#include <atomic>
#include <algorithm>
#include <thread>
#include <chrono>
#include <vector>
#include <mutex>
namespace tv5 {
inline bool enabled() {
    static const bool result = [] {
        wchar_t flag[2]{};
        return GetEnvironmentVariableW(L"ARCADIA_PRIVATE_TV",flag,2)==1 && flag[0]==L'1';
    }();
    return result;
}
inline bool prepare() {
    if (!enabled()) return true;
    static thread_local private_tv::ActivationGuard guard;
    MONITORINFOEXW info{};
    return private_tv::locate(info) && guard.install();
}
inline bool fit(HWND window) {
    if (!enabled()) return true;
    static thread_local HWND current = nullptr;
    static thread_local ULONGLONG check = 0;
    if (!window) return false;
    if (current == window && GetTickCount64() < check) return true;
    MONITORINFOEXW info{};
    if (!private_tv::locate(info)) return false;
    RECT r{};
    if (window != current || !GetWindowRect(window,&r) || !EqualRect(&r,&info.rcMonitor) ||
        !IsWindowVisible(window)) {
        if (!private_tv::place(window)) return false;
    }
    current = window;
    check = GetTickCount64()+150;
    return true;
}
struct output {
    tv_pcm::channel pipe;
    std::mutex writer;
    bool film = false;
    bool ready() {
        return pipe.view || pipe.open(GetCurrentProcessId(), true);
    }
    void send(const void *data, unsigned frames, bool movie=false) {
        if (!frames) return;
        std::lock_guard<std::mutex> lock(writer);
        if (movie == film && ready()) pipe.send(data, frames);
    }
};
inline output& sound() { static output sink; return sink; }
// The movie is decoded ahead. Pace it independently and surrender the
// single PCM writer only once playback has stopped, including on skip.
class movie_audio {
    std::atomic<bool> running{false};
    std::thread thread;
public:
    ~movie_audio() { stop(); }
    bool queued() const { return running; }
    void stop() {
        running=false;
        if (thread.joinable()) {
            thread.join();
            auto& sink=sound();
            std::lock_guard<std::mutex> lock(sink.writer);
            sink.film=false;
        }
    }
    bool start(const void *bytes, size_t count, int volume) {
        stop();
        auto& sink=sound();
        {
            std::lock_guard<std::mutex> lock(sink.writer);
            if (!sink.ready()) return false;
            sink.film=true;
        }
        std::vector<int16_t> samples(count/2);
        memcpy(samples.data(),bytes,samples.size()*2);
        for(auto& v:samples) v=int16_t(int(v)*std::clamp(volume,0,100)/100);
        running=true;
        thread=std::thread([this, pcm=std::move(samples)] {
            using namespace std::chrono;
            auto next=steady_clock::now();
            for(size_t i=0; running && i<pcm.size(); i+=960) {
                sound().send(&pcm[i],unsigned((std::min)(size_t(960),pcm.size()-i)/2),true);
                next+=milliseconds(10);
                if (steady_clock::now()-next>milliseconds(40)) next=steady_clock::now();
                std::this_thread::sleep_until(next);
            }
            running=false;
        });
        return true;
    }
};
}
