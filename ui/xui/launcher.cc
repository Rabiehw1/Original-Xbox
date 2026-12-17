//
// Coppermine game launcher
//
// Coppermine starts with an empty drive and shows the dashboard for games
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
    return ext == ".iso" || ext == ".xiso" || ext == ".chd";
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
    m_page = Page::Library;
    is_open = true;
    m_focus_list = true;
}

void LauncherWindow::Launch(const std::string &path)
{
    Close();
    ActionLaunchGame(path.c_str());
}

void LauncherWindow::Close()
{
    if (is_open && m_page != Page::Library) {
        g_main_menu.LeaveDashboardSettings(m_page == Page::Snapshots);
    }
    m_page = Page::Library;
    is_open = false;
}

static void DrawDashboardHeader(float scale, const char *page)
{
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float height = 86 * scale;
    ImDrawList *draw = ImGui::GetWindowDrawList();
    const ImVec2 end(origin.x + width, origin.y + height);
    draw->AddRectFilledMultiColor(origin, end, IM_COL32(18, 39, 38, 255),
                                 IM_COL32(50, 34, 29, 255),
                                 IM_COL32(29, 24, 24, 255),
                                 IM_COL32(13, 24, 27, 255));
    draw->PushClipRect(origin, end, true);
    for (int i = 0; i < 7; ++i) {
        float x = end.x - (16 + i * 25) * scale;
        draw->AddLine(ImVec2(x, origin.y), ImVec2(x - 72 * scale, end.y),
                      IM_COL32(229, 156, 112, 35), scale);
    }
    const ImVec2 mark(origin.x + 35 * scale, origin.y + height / 2);
    draw->AddCircle(mark, 19 * scale, IM_COL32(233, 152, 105, 255), 6,
                    2 * scale);
    draw->AddCircleFilled(mark, 6 * scale, IM_COL32(117, 203, 180, 255), 6);
    draw->AddText(g_font_mgr.m_menu_font, 34 * scale,
                  ImVec2(origin.x + 67 * scale, origin.y + 11 * scale),
                  IM_COL32(247, 237, 222, 255), "CopperMine");
    draw->AddText(ImVec2(origin.x + 68 * scale, origin.y + 53 * scale),
                  IM_COL32(174, 203, 190, 255), page);
    draw->PopClipRect();
    draw->AddLine(ImVec2(origin.x, end.y), end,
                  IM_COL32(204, 123, 81, 255), 2 * scale);
    ImGui::Dummy(ImVec2(width, height));
}

void LauncherWindow::Draw()
{
    if (!is_open) {
        return;
    }

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    if (display.x <= 0 || display.y <= 0) {
        return;
    }
    const float s = g_viewport_mgr.m_scale;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->Pos);
    ImGui::SetNextWindowSize(display);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18 * s, 18 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8 * s, 8 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10 * s, 5 * s));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.045f, 0.068f, 0.078f, 1));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.065f, 0.102f, 0.113f, 1));
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.16f, 0.31f, 0.28f, 1));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.21f, 0.37f, 0.33f, 1));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.25f, 0.42f, 0.37f, 1));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.24f, 0.25f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.35f, 0.34f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.24f, 0.41f, 0.38f, 1));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0.94f, 0.61f, 0.41f, 1));

    std::string launch_path;
    if (ImGui::Begin("CopperMine Dashboard", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings)) {
        const bool snapshots = m_page == Page::Snapshots;
        DrawDashboardHeader(s, m_page == Page::Library ? "GAME LIBRARY" :
                               snapshots ? "SNAPSHOTS" : "SETTINGS");
        if (m_page == Page::Library) {
            launch_path = DrawLibrary(s);
        } else {
            if (ImGui::Button("Back to Library") ||
                (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows |
                                        ImGuiFocusedFlags_NoPopupHierarchy) &&
                 !g_main_menu.IsInputRebinding() &&
                 (ImGui::IsKeyPressed(ImGuiKey_Escape) ||
                  ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight)))) {
                g_main_menu.LeaveDashboardSettings(snapshots);
                m_page = Page::Library;
                m_focus_list = true;
            } else {
                g_main_menu.DrawDashboardSettings(snapshots);
            }
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(9);
    ImGui::PopStyleVar(5);

    if (!launch_path.empty()) {
        Launch(launch_path);
    }
}

std::string LauncherWindow::DrawLibrary(float s)
{
    std::string launch_path;
    ImGui::Text("%zu %s", m_games.size(), m_games.size() == 1 ? "game" : "games");
    const float width = ImGui::GetContentRegionAvail().x;
    const bool show_details = width >= 610 * s;
    float actions_width = 0;
    for (const char *label : {"Play", "Open Disc", "Games Folder",
                              "Refresh", "Snapshots", "Settings", "Exit"}) {
        actions_width += ImGui::CalcTextSize(label).x + 20 * s;
    }
    const bool stack_actions = width < actions_width + 6 * 8 * s;
    const float body_height = std::max(54 * s, ImGui::GetContentRegionAvail().y -
        (stack_actions ? 2 : 1) * ImGui::GetFrameHeightWithSpacing() - 8 * s);
    const float list_width = show_details ? width * 0.62f : width;

    if (ImGui::BeginChild("Games", ImVec2(list_width, body_height),
                          ImGuiChildFlags_Borders)) {
        if (m_games.empty()) {
            ImGui::TextWrapped("No games found. Choose a folder with ISO or XISO "
                               "images, or open a disc directly.");
        }
        for (int i = 0; i < static_cast<int>(m_games.size()); ++i) {
            ImGui::PushID(i);
            if (m_focus_list && i == m_selected) {
                ImGui::SetKeyboardFocusHere();
                ImGui::SetNavCursorVisibleAfterMove();
                m_focus_list = false;
            }
            const ImVec2 row = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable("##disc", i == m_selected,
                                  ImGuiSelectableFlags_AllowDoubleClick,
                                  ImVec2(0, 34 * s))) {
                m_selected = i;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) ||
                    !ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                    launch_path = m_games[i].second;
                }
            }
            if (ImGui::IsItemFocused()) {
                m_selected = i;
            }
            const ImVec2 row_end = ImGui::GetItemRectMax();
            ImDrawList *draw = ImGui::GetWindowDrawList();
            draw->PushClipRect(row, row_end, true);
            if (i == m_selected) {
                draw->AddRectFilled(ImVec2(row.x, row.y + 5 * s),
                                    ImVec2(row.x + 3 * s, row.y + 29 * s),
                                    IM_COL32(233, 152, 105, 255));
            }
            draw->AddText(ImVec2(row.x + 13 * s,
                                 row.y + (34 * s - ImGui::GetFontSize()) / 2),
                          ImGui::GetColorU32(ImGuiCol_Text),
                          m_games[i].first.c_str());
            draw->PopClipRect();
            ImGui::SetItemTooltip("%s", m_games[i].first.c_str());
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    const bool can_play = m_selected >= 0 &&
                          m_selected < static_cast<int>(m_games.size());
    if (show_details) {
        ImGui::SameLine();
        if (ImGui::BeginChild("Selected game", ImVec2(0, body_height),
                              ImGuiChildFlags_Borders)) {
            ImGui::TextDisabled("SELECTED DISC");
            ImGui::PushFont(g_font_mgr.m_menu_font_medium);
            ImGui::TextWrapped("%s", can_play ? m_games[m_selected].first.c_str()
                                             : "No disc selected");
            ImGui::PopFont();
            ImGui::Separator();
            ImGui::TextDisabled("GAMES FOLDER");
            const char *folder = g_config.general.games_dir;
            ImGui::TextWrapped("%s", folder && folder[0] ? folder : "No folder set");
        }
        ImGui::EndChild();
    }

    ImGui::BeginDisabled(!can_play);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.38f, 0.22f, 0.15f, 1));
    if (ImGui::Button("Play")) {
        launch_path = m_games[m_selected].second;
    }
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (m_games.empty() && m_focus_list) {
        ImGui::SetKeyboardFocusHere();
        ImGui::SetNavCursorVisibleAfterMove();
        m_focus_list = false;
    }
    if (ImGui::Button("Open Disc")) {
        static const SDL_DialogFileFilter filters[] = {{"Xbox disc images", "iso;xiso;chd"}};
        ShowOpenFileDialog(filters, 1, g_config.general.games_dir,
                           [](const char *path) { g_launcher.Launch(path); });
    }
    ImGui::SameLine();
    if (ImGui::Button("Games Folder")) {
        ShowOpenFolderDialog(g_config.general.games_dir, [](const char *path) {
            coppermine_settings_set_string(&g_config.general.games_dir, path);
            g_launcher.Refresh();
            g_launcher.m_focus_list = true;
        });
    }
    if (!stack_actions) {
        ImGui::SameLine();
    }
    if (ImGui::Button("Refresh")) {
        Refresh();
        m_focus_list = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Snapshots")) {
        m_page = Page::Snapshots;
    }
    ImGui::SameLine();
    if (ImGui::Button("Settings")) {
        m_page = Page::Settings;
    }
    ImGui::SameLine();
    if (ImGui::Button("Exit")) {
        ActionShutdown();
    }
    return launch_path;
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
    if (coppermine_has_command_line_disc()) {
        fprintf(stderr, "Launch: returning to calling launcher\n");
        ActionShutdown();
        return;
    }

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
