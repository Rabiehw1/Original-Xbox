// SPDX-License-Identifier: GPL-2.0-or-later
//
// See dashboard-exit.hh. Original code.
#include "common.hh"
#include <string>
#include "imgui.h"
#include "dashboard-exit.hh"
#include "launcher.hh"
#include "notifications.hh"
#include "coppermine-hud.h"
extern "C" {
#include "hw/xbox/coppermine-host.h"
#include "hw/ide/xbox-disc.h"
}

DashboardExitDialog g_dashboard_exit;

// LDT_LAUNCH_DASHBOARD reasons (nxdk xboxkrnl.h), as the firmware names
// them in firmware/src/xbox-system.c.
static const char *ReasonName(unsigned reason)
{
    switch (reason) {
    case 0:  return "main menu";
    case 1:  return "error";
    case 2:  return "saved games";
    case 3:  return "settings";
    case 4:  return "music";
    case 6:  return "network settings";
    case 7:  return "Xbox Live sign-up";
    case 8:  return "Xbox Live message";
    case 9:  return "Xbox Live policies";
    case 10: return "Xbox Live menu";
    case 11: return "account name change";
    case 12: return "billing details";
    default: return nullptr;
    }
}

void DashboardExitDialog::Draw()
{
    char rejected[256];
    if (xbox_disc_take_rejected(rejected, sizeof(rejected))) {
        std::string message = std::string("\"") + rejected +
            "\" isn't an Xbox game disc image.\n"
            "No Xbox game partition was found in it.";
        coppermine_queue_error_message(message.c_str());
    }

    unsigned reason;
    if (coppermine_host_take_dashboard_request(&reason)) {
        m_open = true;
        m_reason = reason;
    }
    if (!m_open) {
        return;
    }

    static const char *title = "Xbox dashboard";
    ImGuiIO &io = ImGui::GetIO();
    if (!ImGui::IsPopupOpen(title)) {
        ImGui::OpenPopup(title);
    }
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x / 2, io.DisplaySize.y / 2),
                            ImGuiCond_Always, ImVec2(0.5, 0.5));
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        return;
    }
    const char *page = ReasonName(m_reason);
    if (page) {
        ImGui::Text("The game asked to open the Xbox dashboard (%s).", page);
    } else {
        ImGui::Text("The game asked to open the Xbox dashboard.");
    }
    ImGui::Text("Coppermine doesn't have one, so the game is paused.");
    ImGui::Dummy(ImVec2(0, 16));

    bool restart = ImGui::Button("Restart game", ImVec2(160, 0));
    ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    bool quit = ImGui::Button(coppermine_has_command_line_disc() ?
                              "Return to library" : "Quit to launcher",
                              ImVec2(160, 0));
    if (restart || quit) {
        m_open = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();

    if (restart) {
        // A cold boot starts the disc's default.xbe with no launch data.
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        if (!runstate_is_running()) {
            vm_start();
        }
    } else if (quit) {
        ActionQuitToLauncher();
    }
}
