//
// Coppermine game launcher
//
// Coppermine starts with an empty drive and shows this list of the games
// in the games folder. Choosing one inserts the disc and restarts the
// machine, so the firmware boots it. "Quit to Launcher" ejects the disc,
// restarts into the firmware and shows the list again. The chosen disc is
// not remembered across launches.
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
#include "common.hh"
#include <algorithm>
#include <filesystem>
#include "imgui.h"
#include "launcher.hh"
#include "actions.hh"
#include "main-menu.hh"
#include "misc.hh"
#include "viewport-manager.hh"
#include "widgets.hh"
#include "font-manager.hh"
#include "notifications.hh"
#include "coppermine-hud.h"
#include "qapi/error.h"
#include "system/runstate.h"

LauncherWindow g_launcher;

static bool is_disc_image(const std::filesystem::path &p)
{
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    return ext == ".iso" || ext == ".xiso";
}

void LauncherWindow::Refresh()
{
    m_games.clear();
    const char *dir = g_config.general.games_dir;
    if (!dir || !dir[0]) {
        return;
    }
    std::error_code ec;
    std::filesystem::path root(dir);
    // The games folder and one level of subfolders.
    for (auto it = std::filesystem::recursive_directory_iterator(
             root, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (it.depth() > 1) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_directory(ec) && it.depth() == 1) {
            it.disable_recursion_pending();
        }
        if (it->is_regular_file(ec) && is_disc_image(it->path())) {
            m_games.emplace_back(it->path().stem().string(),
                                 it->path().string());
        }
    }
    std::sort(m_games.begin(), m_games.end());
    m_selected = std::min(m_selected, std::max(0, (int)m_games.size() - 1));
}

void LauncherWindow::Open()
{
    Refresh();
    is_open = true;
    m_focus_list = true;
}

void LauncherWindow::Launch(const std::string &path)
{
    is_open = false;
    ActionLaunchGame(path.c_str());
}

void LauncherWindow::Draw()
{
    if (!is_open) {
        return;
    }

    float s = g_viewport_mgr.m_scale;
    ImGuiIO &io = ImGui::GetIO();
    ImVec2 size(std::min(io.DisplaySize.x - 40 * s, 640 * s),
                std::min(io.DisplaySize.y - 40 * s, 520 * s));
    ImGui::SetNextWindowPos(ImVec2((io.DisplaySize.x - size.x) / 2,
                                   (io.DisplaySize.y - size.y) / 2),
                            ImGuiCond_Always);
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    if (!ImGui::Begin("Launcher", nullptr,
                      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                      ImGuiWindowFlags_NoCollapse |
                      ImGuiWindowFlags_NoDecoration)) {
        ImGui::End();
        return;
    }

    ImGui::PushFont(g_font_mgr.m_menu_font_medium);
    ImGui::Text("Choose a game");
    ImGui::PopFont();
    ImGui::TextDisabled("%s", g_config.general.games_dir &&
                              g_config.general.games_dir[0] ?
                              g_config.general.games_dir :
                              "No games folder set");
    ImGui::Separator();

    float footer = ImGui::GetFrameHeightWithSpacing() * 1.5f;
    ImGui::BeginChild("games", ImVec2(0, -footer), ImGuiChildFlags_None);
    if (m_games.empty()) {
        ImGui::TextWrapped("No .iso or .xiso discs found. Choose the folder "
                           "that holds your games.");
    }
    for (int i = 0; i < (int)m_games.size(); i++) {
        ImGui::PushID(i);
        if (m_focus_list && i == m_selected) {
            ImGui::SetKeyboardFocusHere();
            ImGui::SetNavCursorVisibleAfterMove();
            m_focus_list = false;
        }
        if (ImGui::Selectable(m_games[i].first.c_str(), i == m_selected,
                              ImGuiSelectableFlags_AllowDoubleClick)) {
            m_selected = i;
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) ||
                !ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                // Double-click, or Enter / gamepad A on the item.
                std::string path = m_games[i].second;
                ImGui::PopID();
                ImGui::EndChild();
                ImGui::End();
                Launch(path);
                return;
            }
        }
        if (ImGui::IsItemFocused()) {
            m_selected = i;
        }
        ImGui::PopID();
    }
    ImGui::EndChild();

    ImGui::Separator();
    bool can_play = m_selected < (int)m_games.size();
    ImGui::BeginDisabled(!can_play);
    if (ImGui::Button("Play")) {
        std::string path = m_games[m_selected].second;
        ImGui::EndDisabled();
        ImGui::End();
        Launch(path);
        return;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Games Folder...")) {
        ShowOpenFolderDialog(g_config.general.games_dir, [](const char *path) {
            coppermine_settings_set_string(&g_config.general.games_dir, path);
            g_launcher.Refresh();
        });
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) {
        Refresh();
    }
    ImGui::SameLine();
    if (ImGui::Button("Settings")) {
        g_main_menu.ShowSettings();
    }
    ImGui::SameLine();
    if (ImGui::Button("Exit")) {
        ActionShutdown();
    }
    ImGui::End();
}

void ActionLaunchGame(const char *path)
{
    Error *err = NULL;
    coppermine_load_disc(path, &err);
    if (err) {
        coppermine_queue_error_message(error_get_pretty(err));
        error_free(err);
        g_launcher.Open();
        return;
    }
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    if (!runstate_is_running()) {
        vm_start();
    }
}

void ActionQuitToLauncher()
{
    Error *err = NULL;
    coppermine_eject_disc(&err);
    if (err) {
        error_free(err);
    }
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    if (!runstate_is_running()) {
        vm_start();
    }
    g_launcher.Open();
}
