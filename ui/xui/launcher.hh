//
// Coppermine game launcher
//
// SPDX-License-Identifier: GPL-2.0-or-later
//
#pragma once
#include <string>
#include <utility>
#include <vector>

class LauncherWindow
{
public:
    bool is_open = false;
    void Open();
    void Close();
    void Draw();
    void Refresh();

private:
    enum class Page { Library, Settings, Snapshots };
    void Launch(const std::string &path);
    std::string DrawLibrary(float scale);

    Page m_page = Page::Library;
    std::vector<std::pair<std::string, std::string>> m_games;
    int m_selected = 0;
    bool m_focus_list = false;
};

extern LauncherWindow g_launcher;

// Start the chosen disc from a fresh boot.
void ActionLaunchGame(const char *path);
// Stop the running game and go back to the launcher.
void ActionQuitToLauncher();
