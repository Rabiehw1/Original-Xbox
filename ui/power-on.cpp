// SPDX-License-Identifier: GPL-2.0-or-later
// Power On v1. The host retains its own window, event queue and renderer.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define POWER_ON_SDL3
#include "power-on.h"
#include <filesystem>
#include <fstream>
#include <string>
#include <memory>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include "ArcadiaRenderer.h"
#ifdef POWER_ON_SDL3
#include <SDL3/SDL.h>
#else
#include <SDL.h>
#endif


#include "private_tv/sdl3_tv.h"
void private_tv_ac97(const void *pcm, size_t bytes) {
    tv5::ac97.push(pcm, bytes);
}
int private_tv_enabled(void) { return tv5::enabled(); }
int private_tv_setup(void) { return tv5::setup_sdl(); }
int private_tv_window(void *win) { return tv5::window(static_cast<SDL_Window*>(win)); }
int private_tv_reject(const void *ev) { return tv5::reject(*static_cast<const SDL_Event*>(ev)); }
int private_tv_capture(void *stream) { return tv5::capture(static_cast<SDL_AudioStream*>(stream)); }

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
namespace {
// The packaged film is 120 frames of 720p30 with stereo 48 kHz audio.
constexpr int width = 1280, height = 720, rate = 48000;
constexpr uint64_t maxExtraWaitMs = 4000;
constexpr size_t pcmSize = rate * 4 * 4;
using Bytes = std::vector<unsigned char>;

// Resolve Media Foundation at runtime so a Windows edition without the media
// components can still launch games. The worker owns both modules and COM.
struct Decoder {
	HMODULE mf = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	HMODULE rw = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	decltype(&MFStartup) startup = mf ? reinterpret_cast<decltype(startup)>(GetProcAddress(mf, "MFStartup")) : nullptr;
	decltype(&MFShutdown) shutdown = mf ? reinterpret_cast<decltype(shutdown)>(GetProcAddress(mf, "MFShutdown")) : nullptr;
	decltype(&MFCreateMediaType) type = mf ? reinterpret_cast<decltype(type)>(GetProcAddress(mf, "MFCreateMediaType")) : nullptr;
	decltype(&MFCreateSourceReaderFromURL) open = rw ? reinterpret_cast<decltype(open)>(GetProcAddress(rw, "MFCreateSourceReaderFromURL")) : nullptr;
	bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
	bool ready = com && startup && shutdown && type && open && SUCCEEDED(startup(MF_VERSION, MFSTARTUP_FULL));

	~Decoder()
	{
		if (ready) shutdown();
		if (com) CoUninitialize();
		if (rw) FreeLibrary(rw);
		if (mf) FreeLibrary(mf);
	}

	bool reader(const fs::path& file, bool video, IMFSourceReader** result)
	{
		ComPtr<IMFMediaType> format;
		DWORD id = video ? MF_SOURCE_READER_FIRST_VIDEO_STREAM : MF_SOURCE_READER_FIRST_AUDIO_STREAM;
		if (!ready || FAILED(open(file.c_str(), nullptr, result)) ||
			FAILED((*result)->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE)) ||
			FAILED((*result)->SetStreamSelection(id, TRUE)) || FAILED(type(&format)) ||
			FAILED(format->SetGUID(MF_MT_MAJOR_TYPE, video ? MFMediaType_Video : MFMediaType_Audio)) ||
			FAILED(format->SetGUID(MF_MT_SUBTYPE, video ? MFVideoFormat_NV12 : MFAudioFormat_PCM)) ||
			FAILED((*result)->SetCurrentMediaType(id, nullptr, format.Get())))
			return false;
		return compatible(*result, id);
	}

	static bool compatible(IMFSourceReader* reader, DWORD id)
	{
		ComPtr<IMFMediaType> actual;
		const bool video = id == DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
		GUID subtype{};
		if (FAILED(reader->GetCurrentMediaType(id, &actual)) ||
			FAILED(actual->GetGUID(MF_MT_SUBTYPE, &subtype)) ||
			subtype != (video ? MFVideoFormat_NV12 : MFAudioFormat_PCM))
			return false;
		UINT32 a, b, c;
		if (video) {
			UINT64 dimensions;
			return SUCCEEDED(actual->GetUINT64(MF_MT_FRAME_SIZE, &dimensions)) &&
				dimensions == (UINT64(width) << 32 | height) &&
				(FAILED(actual->GetUINT32(MF_MT_DEFAULT_STRIDE, &a)) || a == width);
		}
		return SUCCEEDED(actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &a)) && a == 2 &&
			SUCCEEDED(actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &b)) && b == rate &&
			SUCCEEDED(actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &c)) && c == 16;
	}
};

bool sample(IMFSourceReader* reader, DWORD id, Bytes& out, bool& end)
{
	ComPtr<IMFSample> data;
	ComPtr<IMFMediaBuffer> buffer;
	DWORD flags = 0;
	if (FAILED(reader->ReadSample(id, 0, nullptr, &flags, nullptr, &data)) ||
		(flags & MF_SOURCE_READERF_ERROR) ||
		((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !Decoder::compatible(reader, id)))
		return false;
	end = (flags & MF_SOURCE_READERF_ENDOFSTREAM) != 0;
	if (!data) return true;
	BYTE* raw = nullptr;
	DWORD bytes = 0;
	if (FAILED(data->ConvertToContiguousBuffer(&buffer)) ||
		FAILED(buffer->Lock(&raw, nullptr, &bytes))) return false;
	const bool valid = bytes <= width * height * 3 / 2;
	if (valid) out.insert(out.end(), raw, raw + bytes);
	buffer->Unlock();
	return valid;
}


struct Audio {
    tv5::movie_audio movie;
#ifdef POWER_ON_SDL3
    SDL_AudioStream *device = nullptr;
    ~Audio() { if (device) SDL_DestroyAudioStream(device); }
    bool start(const Bytes &pcm, int volume) {
        if (volume <= 0) return true;
        SDL_AudioSpec spec{};
        spec.freq = rate;
        spec.format = SDL_AUDIO_S16LE;
        spec.channels = 2;
        if (tv5::enabled()) return movie.start(pcm.data(),pcm.size(),volume);
        device = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        return device && SDL_SetAudioStreamGain(device, (std::min)(volume,100) / 100.f) &&
            SDL_PutAudioStreamData(device, pcm.data(), int(pcm.size())) && SDL_ResumeAudioStreamDevice(device);
    }
    bool queued() const { return tv5::enabled() ? movie.queued() : device && SDL_GetAudioStreamQueued(device) > 0; }
#else
    bool queued() const { return device && SDL_GetQueuedAudioSize(device); }

	SDL_AudioDeviceID device = 0;
	~Audio() { close(); }
	void close() {
		if (device) {
			SDL_ClearQueuedAudio(device);
			SDL_CloseAudioDevice(device);
			device = 0;
		}
	}
	bool start(const Bytes &pcm, int volume) {
		if (volume <= 0) return true;
		SDL_AudioSpec spec{};
		spec.freq = rate;
		spec.format = AUDIO_S16LSB;
		spec.channels = 2;
		spec.samples = 512;
		device = SDL_OpenAudioDevice(nullptr, 0, &spec, nullptr, 0);
		if (!device) return false;
		Bytes scaled(pcm.size());
		SDL_MixAudioFormat(scaled.data(), pcm.data(), spec.format, Uint32(pcm.size()),
						   std::min(volume, 100) * SDL_MIX_MAXVOLUME / 100);
		if (SDL_QueueAudio(device, scaled.data(), Uint32(scaled.size())) < 0) return false;
		SDL_PauseAudioDevice(device, 0);
		return true;
	}

#endif
};

struct Stream {
    std::mutex mutex;
    std::condition_variable space;
    std::atomic<bool> cancel{false}, failed{false};
    Bytes audio;
    std::deque<Bytes> frames;
    unsigned next = 0, serial = 0;
    std::thread worker;
    std::unique_ptr<Audio> sound;
    Bytes pixels;
    uint64_t entered = 0, start = 0, neutral = 0;
    bool armed = false, ending = false, holdingLogo = false;
    ~Stream() {
        { std::lock_guard<std::mutex> lock(mutex); cancel = true; }
        space.notify_one();
        if (worker.joinable()) worker.join();
    }
	std::atomic<unsigned> lengthMs{4000};
	bool decode(const fs::path& file)
	{
		Decoder decoder;
		ComPtr<IMFSourceReader> sound, video;
		if (!decoder.reader(file, false, &sound))
			return false;
		bool end = false;
		while (!end && !cancel && audio.size() < pcmSize)
			if (!sample(sound.Get(), MF_SOURCE_READER_FIRST_AUDIO_STREAM, audio, end))
				return false;
		if (audio.size() < pcmSize) return false;
		audio.resize(pcmSize);
		sound.Reset();
		end = false;
		// Preload the second soundtrack before publishing any frames. Keep
		// one audio clock and the same bounded video queue across the cut.
		const auto opening = file.parent_path() / "openings" / "coppermine.mp4";
		std::error_code ec;
		ComPtr<IMFSourceReader> second;
		int limit = 120;
		if (fs::is_regular_file(opening, ec) && decoder.reader(opening, false, &sound)) {
			constexpr size_t total = rate * 4 * 9;
			while (!end && !cancel && audio.size() < total)
				if (!sample(sound.Get(), MF_SOURCE_READER_FIRST_AUDIO_STREAM, audio, end))
					break;
			if (audio.size() >= total) {
				limit = 270;
				lengthMs = 9000;
			}
			audio.resize(limit == 270 ? total : pcmSize);
			sound.Reset();
		}
		arcadia_intro::Renderer renderer;
		const bool live = !cancel && renderer.start(file, arcadia_intro::PowerOn,
			limit == 270 ? &arcadia_intro::Coppermine : nullptr, width, height);
		if (!live && !cancel) {
			if (!decoder.reader(file, true, &video)) return false;
			if (limit == 270 && !decoder.reader(opening, true, &second)) {
				limit = 120;
				lengthMs = 4000;
				audio.resize(pcmSize);
			}
		}
		end = false;
		for (int count = 0; count < limit && !cancel;) {
			Bytes frame;
			if (live) {
				frame.resize(width * height * 4);
				if (!renderer.draw(count, frame.data())) return false;
			} else {
				if (count == 120 && second.Get()) {
					video = std::move(second);
					end = false;
				}
				if (end) return false;
				if (!sample(video.Get(), MF_SOURCE_READER_FIRST_VIDEO_STREAM, frame, end))
					return false;
				if (frame.empty()) continue;
				if (frame.size() != width * height * 3 / 2) return false;
			}
			std::unique_lock<std::mutex> lock(mutex);
			space.wait(lock, [this] { return cancel || frames.size() < 5; });
			if (cancel) return true;
			frames.push_back(std::move(frame));
			++count;
		}
		return true;
	}
};


// Only the presentation thread owns the stream. The other emulator threads
// observe the gate, never the decoder, SDL device or frame buffer.
std::atomic<bool> active{false};
std::unique_ptr<Stream> movie;
fs::path logFile;
HWND cover = nullptr;

void trace(const char *key) {
    if (!logFile.empty())
        std::ofstream(logFile, std::ios::app) << GetTickCount64() << " " << key << " " << GetCurrentProcessId() << "\n";
}

bool tick(Stream &m, int volume, bool pictureReady) {
    const auto now = GetTickCount64();
    if (!m.entered) m.entered = now;
    if (m.failed || (!m.start && now - m.entered > 4000)) {
        trace("decoder-failed");
        return false;
    }
    const auto *keys = SDL_GetKeyboardState(nullptr);
    bool skip = keys[SDL_SCANCODE_ESCAPE];
    bool held = skip || keys[SDL_SCANCODE_RETURN] || keys[SDL_SCANCODE_SPACE] || keys[SDL_SCANCODE_F2];
#ifdef POWER_ON_SDL3
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; i < count; ++i) {
        SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[i]);
        if (!pad) continue;
        skip |= SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START);
        skip |= SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_SOUTH);
        for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b)
            held |= SDL_GetGamepadButton(pad, SDL_GamepadButton(b));
    }
    SDL_free(ids);
#else
    for (int i = 0; i < SDL_NumJoysticks(); ++i) {
        auto *pad = SDL_GameControllerFromInstanceID(SDL_JoystickGetDeviceInstanceID(i));
        if (!pad) continue;
        skip |= SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START) != 0;
        skip |= SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A) != 0;
        for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX; ++b)
            held |= SDL_GameControllerGetButton(pad, SDL_GameControllerButton(b)) != 0;
    }
#endif
    if (held) m.neutral = 0;
    else if (!m.neutral) m.neutral = now;
    if (!skip) m.armed = true;
    const bool requested = m.armed && skip && (tv5::enabled() || SDL_GetKeyboardFocus());
    const unsigned duration = m.lengthMs.load();
    const unsigned logoFrames = duration == 9000 ? 250 : 96;
    const auto elapsed = m.start ? now - m.start : 0;
    if (!m.ending && (requested || (elapsed >= duration &&
            (elapsed >= duration + 250 || !m.sound || !m.sound->queued())))) {
        trace(requested ? "skip-pressed" : "film-ended");
        m.sound.reset();
        trace("audio-closed");
        m.ending = true;
    }
    // Slow boots may still have a blank scanout when the film fades out.
    // Keep the last complete logo while the guest runs. Audio ends on
    // schedule. Skip and a bounded timeout always let the user through.
    if (requested) m.holdingLogo = false;
    if (m.ending) {
        if (m.holdingLogo && !pictureReady && elapsed < duration + maxExtraWaitMs) return true;
        if (!m.neutral || now - m.neutral < 50) return true;
        trace("controls-released");
        return false;
    }
    if (!m.start && cover && IsWindowVisible(cover) && now - m.entered < 2000)
        return true;
    if (m.next >= logoFrames && !pictureReady) m.holdingLogo = true;
    if (m.holdingLogo) return true;
    Bytes frame;
    {
        std::lock_guard<std::mutex> lock(m.mutex);
        if (!m.start && m.frames.size() < 2) return true;
        while (m.next <= unsigned(elapsed * 30 / 1000) && !m.frames.empty()) {
            frame = std::move(m.frames.front());
            m.frames.pop_front();
            ++m.next;
            if (!pictureReady && m.next == logoFrames) break;
        }
    }
    if (frame.empty()) return true;
    m.space.notify_one();
    if (frame.size() == width * height * 4) {
        m.pixels.swap(frame);
    } else {
        m.pixels.resize(width * height * 4);
        const auto converted = SDL_ConvertPixels(width, height, SDL_PIXELFORMAT_NV12, frame.data(), width,
                                                SDL_PIXELFORMAT_RGBA32, m.pixels.data(), width * 4);
#ifdef POWER_ON_SDL3
        if (!converted) return false;
#else
        if (converted < 0) return false;
#endif
    }
    ++m.serial;
    if (!m.start) {
        m.sound = std::make_unique<Audio>();
        if (!m.sound->start(m.audio, volume)) trace("audio-unavailable");
        m.start = GetTickCount64();
        trace("film-start");
    }
    return true;
}
} // namespace

void power_on_args(int *argc, char **argv) {
    for (int i = 1; i + 1 < *argc; ++i)
        if (!std::strcmp(argv[i], "-logs_path"))
            logFile = fs::u8path(argv[i+1]) / "startup.log";
    for (int i = 1; i + 2 < *argc; ++i) {
        if (std::strcmp(argv[i], "--arcadia-startup-v1")) continue;
        const auto path = fs::u8path(argv[i+1]);
        cover = reinterpret_cast<HWND>(std::strtoull(argv[i+2], nullptr, 10));
        *argc -= 3;
        for (int j = i; j < *argc; ++j) argv[j] = argv[j+3];
        argv[*argc] = nullptr;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) return;
        try {
            movie = std::make_unique<Stream>();
            movie->worker = std::thread([m = movie.get(), path] {
                try { m->failed = !m->decode(path); }
                catch (...) { m->failed = true; }
            });
            active = true;
            trace("boot-start");
        } catch (...) { movie.reset(); }
        return;
    }
}

int power_on_active() { return active.load(); }
void power_on_cancel() {
    movie.reset();
    active = false;
}
int power_on_tick(int volume, int picture_ready) {
    if (!active) return 0;
    try {
        if (tick(*movie, volume, picture_ready != 0)) return 1;
    } catch (...) { trace("presentation-failed"); }
    power_on_cancel();
    trace("game-ready");
    return 0;
}
const unsigned char *power_on_pixels() {
    return movie && movie->serial ? movie->pixels.data() : nullptr;
}
unsigned power_on_serial() { return movie ? movie->serial : 0; }
