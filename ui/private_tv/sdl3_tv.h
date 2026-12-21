// SPDX-License-Identifier: MIT
#pragma once
#include <SDL3/SDL.h>
#include "session.h"
#include "tv_pad.h"
namespace tv5 {
inline bool setup_sdl() {
    if (!enabled()) return true;
    if (!prepare()) return false;
    SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS,"1",SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER,"dummy",SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_FREQUENCY,"48000",SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_CHANNELS,"2",SDL_HINT_OVERRIDE);
    return true;
}
inline bool window(SDL_Window *win) {
    return !enabled() || (win && fit(static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(win),SDL_PROP_WINDOW_WIN32_HWND_POINTER,nullptr))));
}
inline bool reject(const SDL_Event& e) {
    if (!enabled()) return false;
    if ((e.type>=SDL_EVENT_KEY_DOWN && e.type<=SDL_EVENT_TEXT_INPUT) ||
        (e.type>=SDL_EVENT_MOUSE_MOTION && e.type<=SDL_EVENT_MOUSE_WHEEL)) return true;
    if (e.type==SDL_EVENT_GAMEPAD_ADDED || e.type==SDL_EVENT_JOYSTICK_ADDED)
        return !tv_pad::allow(e.gdevice.which);
    if (e.type>=SDL_EVENT_GAMEPAD_AXIS_MOTION && e.type<=SDL_EVENT_GAMEPAD_BUTTON_UP)
        return !SDL_GetGamepadFromID(e.gdevice.which) || !tv_pad::allow(e.gdevice.which);
    return false;
}
inline bool capture(SDL_AudioStream *stream) {
    if (!enabled()) return true;
    const char *driver=SDL_GetCurrentAudioDriver();
    if (!stream || !driver || SDL_strcmp(driver,"dummy")) return false;
    return SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(stream),
        [](void*,const SDL_AudioSpec *spec,float *data,int bytes) {
            if (spec->freq!=48000 || spec->channels!=2) return;
            int16_t pair[960];
            while (bytes>=8) {
                int frames=(std::min)(480,bytes/8);
                for(int i=0;i<2*frames;++i)
                    pair[i]=int16_t(std::clamp(*data++,-1.f,1.f)*32767.f);
                sound().send(pair,unsigned(frames));
                bytes-=8*frames;
            }
        },nullptr);
}
}
