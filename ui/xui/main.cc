//
// coppermine User Interface
//
// Copyright (C) 2020-2022 Matt Borgerson
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//

#include <SDL3/SDL.h>
#include <epoxy/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <functional>
#include <assert.h>
#include <fpng.h>

#include <deque>
#include <vector>
#include <string>
#include <memory>

#include "actions.hh"
#include "../power-on.h"
#include <algorithm>
#include "log-upload.hh"
#include "launcher.hh"
#include "common.hh"
#include "coppermine-hud.h"
#include "misc.hh"
#include "gl-helpers.hh"
#include "input-manager.hh"
#include "menu-shortcut.hh"
#include "arcadia_tv.h"
#include "snapshot-manager.hh"
#include "viewport-manager.hh"
#include "font-manager.hh"
#include "scene.hh"
#include "scene-manager.hh"
#include "main-menu.hh"
#include "popup-menu.hh"
#include "notifications.hh"
#include "dashboard-exit.hh"
#include "monitor.hh"
#include "debug.hh"
#include "welcome.hh"
#include "menubar.hh"
#include "compat.hh"
#if defined(_WIN32)
#include "update.hh"
#endif

bool g_screenshot_pending;
const char *g_snapshot_pending_load_name;

float g_main_menu_height;

static ImGuiStyle g_base_style;
static float g_last_scale;
static int g_vsync;
static GLuint g_tex;
static bool g_flip_req;


static void InitializeStyle()
{
    g_font_mgr.Rebuild();

    ImGui::StyleColorsDark();
    ImVec4 *c = ImGui::GetStyle().Colors;
    const ImVec4 base(0.045f, 0.068f, 0.078f, 1);
    const ImVec4 panel(0.065f, 0.102f, 0.113f, 1);
    const ImVec4 control(0.14f, 0.24f, 0.25f, 1);
    const ImVec4 hover(0.20f, 0.35f, 0.34f, 1);
    const ImVec4 selected(0.25f, 0.42f, 0.37f, 1);
    const ImVec4 copper(0.94f, 0.61f, 0.41f, 1);
    c[ImGuiCol_Text] = ImVec4(0.97f, 0.93f, 0.87f, 1);
    c[ImGuiCol_TextDisabled] = ImVec4(0.60f, 0.69f, 0.67f, 1);
    c[ImGuiCol_WindowBg] = c[ImGuiCol_PopupBg] = base;
    c[ImGuiCol_ChildBg] = c[ImGuiCol_MenuBarBg] = panel;
    c[ImGuiCol_Border] = ImVec4(0.20f, 0.30f, 0.31f, 1);
    c[ImGuiCol_FrameBg] = c[ImGuiCol_Button] = c[ImGuiCol_Tab] = control;
    c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_ButtonHovered] =
        c[ImGuiCol_HeaderHovered] = c[ImGuiCol_TabHovered] = hover;
    c[ImGuiCol_FrameBgActive] = c[ImGuiCol_ButtonActive] =
        c[ImGuiCol_HeaderActive] = c[ImGuiCol_TabSelected] = selected;
    c[ImGuiCol_Header] = c[ImGuiCol_TextSelectedBg] = selected;
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgCollapsed] = base;
    c[ImGuiCol_TitleBgActive] = control;
    c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrabActive] =
        c[ImGuiCol_NavCursor] = c[ImGuiCol_DragDropTarget] = copper;
    c[ImGuiCol_SliderGrab] = ImVec4(0.45f, 0.79f, 0.70f, 1);
    c[ImGuiCol_Separator] = c[ImGuiCol_Border];
    c[ImGuiCol_SeparatorHovered] = c[ImGuiCol_SeparatorActive] = copper;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.02f, 0.03f, 0.04f, 0.75f);

    ImGuiStyle &s = ImGui::GetStyle();
    s.WindowRounding = 6.0;
    s.FrameRounding = 6.0;
    s.PopupRounding = 6.0;
    g_base_style = s;
}

void coppermine_hud_init(SDL_Window* window, void* sdl_gl_context)
{
    coppermine_monitor_init();
    g_vsync = g_config.display.window.vsync;

    InitCustomRendering();

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;

    // Setup Platform/Renderer bindings
    ImGui_ImplSDL3_InitForOpenGL(window, sdl_gl_context);
    ImGui_ImplOpenGL3_Init("#version 150");
    ImPlot::CreateContext();

#if defined(_WIN32)
    if (!g_config.general.show_welcome && g_config.general.updates.check) {
        update_window.CheckForUpdates();
    }
#endif
    g_log_uploader.UploadPreviousSession();
    g_last_scale = g_viewport_mgr.m_scale;
    InitializeStyle();
    g_main_menu.SetNextViewIndex(g_config.general.last_viewed_menu_index);
    first_boot_window.is_open = coppermine_show_welcome_at_start();
    if (g_config.general.launcher.show_on_start &&
        !coppermine_has_command_line_disc()) {
        first_boot_window.is_open = false;
        g_config.general.show_welcome = false;
        g_launcher.Open();
    }
}

void coppermine_hud_cleanup(void)
{
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
}

void coppermine_hud_process_sdl_events(SDL_Event *event)
{
    // A key held across Power On may deliver repeats without the initial
    // down event. Only a new press can open or dismiss a menu.
    if (event->type == SDL_EVENT_KEY_DOWN && event->key.repeat &&
        event->key.scancode == SDL_SCANCODE_ESCAPE) {
        return;
    }

    // Ignore inputs that are consumed by rebinding
    if (g_main_menu.ConsumeRebindEvent(event)) {
        return;
    }

    ImGui_ImplSDL3_ProcessEvent(event);
}

void coppermine_hud_should_capture_kbd_mouse(int *kbd, int *mouse)
{
    ImGuiIO& io = ImGui::GetIO();
    if (kbd) *kbd = io.WantCaptureKeyboard;
    if (mouse) *mouse = io.WantCaptureMouse;
}

void coppermine_hud_set_framebuffer_texture(GLuint tex, bool flip)
{
    g_tex = tex;
    g_flip_req = flip;
}

// The main loop owns the BQL. Preserve the first visible guest picture
// and only resume a VM we paused ourselves.
static bool DrawPowerOn()
{
    static GLuint texture;
    static unsigned serial;
    static bool paused;
    static std::vector<unsigned> pixels;
    if (!power_on_active()) return false;
    if (!power_on_tick(int(g_config.audio.volume_limit * 100), paused || !runstate_is_running())) {
        if (texture) glDeleteTextures(1, &texture);
        texture = 0;
        std::vector<unsigned>().swap(pixels);
        if (paused && runstate_check(RUN_STATE_PAUSED)) vm_start();
        paused = false;
        return false;
    }
    auto &io = ImGui::GetIO();
    auto *draw = ImGui::GetForegroundDrawList();
    draw->AddRectFilled({0, 0}, io.DisplaySize, IM_COL32_BLACK);
    // The display thread owns this GL context. A synchronous read while
    // holding the BQL stalls the guest clock, especially on blank frames.
    // Probe at the film's 30 Hz cadence, independently of the UI rate.
    static Uint64 nextProbe;
    const Uint64 now = SDL_GetTicks();
    if (!paused && runstate_is_running() && g_tex && now >= nextProbe) {
        nextProbe = now + 33;
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(coppermine_get_window(), &w, &h);
        if (w > 0 && h > 0) {
            pixels.resize(size_t(w) * h);
            coppermine_main_loop_unlock();
            GLint draw, read;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, draw);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
            const bool visible = std::any_of(pixels.begin(), pixels.end(),
                [](unsigned p) { return (p & 0xfcfcfc) != 0; });
            coppermine_main_loop_lock();
            if (visible && runstate_is_running()) {
                vm_stop(RUN_STATE_PAUSED);
                paused = true;
            }
        }
    }
    if (power_on_pixels()) {
        if (serial != power_on_serial()) {
            GLint previous;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
            if (!texture) glGenTextures(1, &texture);
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1280, 720, 0, GL_RGBA, GL_UNSIGNED_BYTE, power_on_pixels());
            glBindTexture(GL_TEXTURE_2D, previous);
            serial = power_on_serial();
        }
        const float scale = (std::min)(io.DisplaySize.x / 1280.f, io.DisplaySize.y / 720.f);
        const ImVec2 offset((io.DisplaySize.x - 1280 * scale) / 2, (io.DisplaySize.y - 720 * scale) / 2);
        draw->AddImage((ImTextureID)(intptr_t)texture, offset, io.DisplaySize - offset);
    }
    return true;
}

void coppermine_hud_update(void)
{
    ImGuiIO& io = ImGui::GetIO();
    uint32_t now = SDL_GetTicks();

    g_viewport_mgr.Update();
    g_font_mgr.Update();
    if (g_last_scale != g_viewport_mgr.m_scale) {
        ImGuiStyle &style = ImGui::GetStyle();
        style = g_base_style;
        style.ScaleAllSizes(g_viewport_mgr.m_scale);
        g_last_scale = g_viewport_mgr.m_scale;
    }

    if (!first_boot_window.is_open) {
        int ww, wh;
        SDL_GetWindowSizeInPixels(coppermine_get_window(), &ww, &wh);
        RenderFramebuffer(g_tex, ww, wh, g_flip_req);
    }

    ImGui_ImplOpenGL3_NewFrame();
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL3_NewFrame();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    if (!power_on_active()) g_input_mgr.Update();

    // Esc may dismiss a focused window during NewFrame. Keep that press
    // with the window that owned it before ImGui processed cancellation.
    const bool keyboardCaptured = io.WantCaptureKeyboard;
    ImGui::NewFrame();
    const bool opening = power_on_active();
    if (DrawPowerOn()) return;
    // The initial cursor position is not user movement. Leave the bar
    // asleep until the user actually moves or clicks after Power On.
    static bool waitForMouse = false;
    if (opening) {
        g_input_mgr.SyncMouseAfterOpening();
        waitForMouse = true;
    } else if (g_input_mgr.MouseMoved()) {
        waitForMouse = false;
    }
    if (!g_scene_mgr.IsActiveScene(g_popup_menu)) ProcessKeyboardShortcuts();

#if defined(CONFIG_RENDERDOC)
    if (g_capture_renderdoc_frame) {
        nv2a_dbg_renderdoc_capture_frames(1, false);
        g_capture_renderdoc_frame = false;
    }
#endif

    if (!g_scene_mgr.IsActiveScene(g_popup_menu) &&
        !waitForMouse && g_config.display.ui.show_menubar && !first_boot_window.is_open &&
        !g_launcher.is_open) {
        // Auto-hide main menu after 5s of inactivity
        static uint32_t last_check = 0;
        float alpha = 1.0;
        const uint32_t timeout = 5000;
        const float fade_duration = 1000.0;
        bool menu_wakeup = g_input_mgr.MouseMoved();
        if (menu_wakeup) {
            last_check = now;
        }
        if ((now-last_check) > timeout) {
            if (g_config.display.ui.use_animations) {
                float t = fmin((float)((now-last_check)-timeout)/fade_duration, 1);
                alpha = 1-t;
                if (t >= 1) {
                    alpha = 0;
                }
            } else {
                alpha = 0;
            }
        }
        if (alpha > 0.0) {
            ImVec4 tc = ImGui::GetStyle().Colors[ImGuiCol_Text];
            tc.w = alpha;
            ImGui::PushStyleColor(ImGuiCol_Text, tc);
            ImGui::SetNextWindowBgAlpha(alpha);
            ShowMainMenu();
            ImGui::PopStyleColor();
        } else {
            g_main_menu_height = 0;
        }
    } else {
        g_main_menu_height = 0;
    }

    static uint32_t last_mouse_move = 0;
    if (g_input_mgr.MouseMoved()) {
        last_mouse_move = now;
    }

    // FIXME: Handle time wrap around
    if (g_config.display.ui.hide_cursor && (now - last_mouse_move) > 3000) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    }

    const uint32_t buttons = g_input_mgr.CombinedButtons();
    const uint32_t menu_chord = CONTROLLER_BUTTON_BACK | CONTROLLER_BUTTON_START;
    const bool menu_gesture = (buttons & CONTROLLER_BUTTON_GUIDE) ||
                              (buttons & menu_chord) == menu_chord;
    static MenuShortcut shortcut;
    const bool gameplay = !first_boot_window.is_open && !g_launcher.is_open &&
                          !g_main_menu.IsInputRebinding();
    const bool menu_button = shortcut.Pressed(
        opening, gameplay, menu_gesture,
        !keyboardCaptured && ImGui::IsKeyPressed(ImGuiKey_Escape, false));

    const bool tv_pause = arcadia_tv::take_pause(
        !opening && (g_scene_mgr.IsActiveScene(g_popup_menu) ||
                     (gameplay && !g_scene_mgr.IsDisplayingScene())));
    if (tv_pause && !g_scene_mgr.IsActiveScene(g_popup_menu))
        g_scene_mgr.PushScene(g_popup_menu);
    if (!tv_pause && g_scene_mgr.IsActiveScene(g_popup_menu) && menu_button && menu_gesture)
        g_popup_menu.RequestBack();

    if (!ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow) &&
        !g_scene_mgr.IsDisplayingScene()) {
        // Test automation: COPPERMINE_UI_TEST=menu:<page> opens the menu
        static bool ui_test_done;
        const char *ui_test = ui_test_done ? nullptr : getenv("COPPERMINE_UI_TEST");
        ui_test_done = true;
        if (ui_test && !strncmp(ui_test, "menu:", 5)) {
            g_main_menu.SetNextViewIndex(atoi(ui_test + 5));
            g_scene_mgr.PushScene(g_main_menu);
        } else if (ImGui::IsKeyPressed(ImGuiKey_F1)) {
            g_scene_mgr.PushScene(g_main_menu);
        } else if (menu_button ||
                   (ImGui::IsMouseClicked(ImGuiMouseButton_Right) &&
                    !ImGui::IsAnyItemFocused() && !ImGui::IsAnyItemHovered())) {
            g_scene_mgr.PushScene(g_popup_menu);
        } else if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            coppermine_toggle_fullscreen();
        }

        bool mod_key_down = ImGui::IsKeyDown(ImGuiKey_ModShift);
        for (int f_key = 0; f_key < 4; ++f_key) {
            if (ImGui::IsKeyPressed((enum ImGuiKey)(ImGuiKey_F5 + f_key))) {
                ActionActivateBoundSnapshot(f_key, mod_key_down);
                break;
            }
        }
    }

    first_boot_window.Draw();
    if (!first_boot_window.is_open) g_launcher.Draw();
    monitor_window.Draw();
    apu_window.Draw();
    video_window.Draw();
    compatibility_reporter_window.Draw();
#if defined(_WIN32)
    update_window.Draw();
#endif
    g_scene_mgr.Draw();
    g_dashboard_exit.Draw();
    if (!first_boot_window.is_open) notification_manager.Draw();
    g_snapshot_mgr.Draw();

    // static bool show_demo = true;
    // if (show_demo) ImGui::ShowDemoWindow(&show_demo);
}

void coppermine_hud_render()
{
    ImGui::Render();
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    if (g_vsync != g_config.display.window.vsync) {
        g_vsync = g_config.display.window.vsync;
        SDL_GL_SetSwapInterval(g_vsync ? 1 : 0);
    }

    if (g_screenshot_pending) {
        SaveScreenshot(g_tex, g_flip_req);
        g_screenshot_pending = false;
    }
}
