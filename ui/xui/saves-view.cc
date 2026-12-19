//
// Coppermine save manager page
//
// Copyright (C) 2026 Rabiehw1
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
#include "common.hh"
#include "main-menu.hh"
#include "misc.hh"
#include "font-manager.hh"
#include "viewport-manager.hh"
#include "widgets.hh"
#include "../coppermine-saves.h"
#include <epoxy/gl.h>
#include <ctime>

static CoppermineSaveList *list_of(void *p)
{
    return static_cast<CoppermineSaveList *>(p);
}

static std::string human_size(uint64_t bytes)
{
    char buf[32];
    if (bytes >= (1ull << 30)) {
        snprintf(buf, sizeof(buf), "%.1f GB", bytes / double(1ull << 30));
    } else if (bytes >= (1ull << 20)) {
        snprintf(buf, sizeof(buf), "%.1f MB", bytes / double(1ull << 20));
    } else {
        snprintf(buf, sizeof(buf), "%.0f KB", std::max(1.0, bytes / 1024.0));
    }
    return buf;
}

static std::string safe_file_name(std::string s)
{
    for (char &c : s) {
        if (strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32) {
            c = '_';
        }
    }
    return s;
}

MainMenuSavesView::~MainMenuSavesView()
{
    ClearTextures();
    if (m_list) {
        coppermine_saves_free(list_of(m_list));
        delete list_of(m_list);
    }
}

void MainMenuSavesView::Hide()
{
    // Read the disk again the next time the page is shown
    m_loaded = false;
}

void MainMenuSavesView::ClearTextures()
{
    for (auto &t : m_textures) {
        GLuint id = t.second;
        glDeleteTextures(1, &id);
    }
    m_textures.clear();
}

unsigned int MainMenuSavesView::Texture(const std::string &key,
                                        const void *image)
{
    const CoppermineImage *img = static_cast<const CoppermineImage *>(image);
    if (!img->rgba) {
        return 0;
    }
    for (auto &t : m_textures) {
        if (t.first == key) {
            return t.second;
        }
    }
    GLuint id;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img->width, img->height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, img->rgba);
    m_textures.emplace_back(key, id);
    return id;
}

void MainMenuSavesView::Reload()
{
    ClearTextures();
    if (!m_list) {
        m_list = new CoppermineSaveList();
    } else {
        coppermine_saves_free(list_of(m_list));
    }
    char *error = nullptr;
    m_error.clear();
    if (!coppermine_saves_read(list_of(m_list), &error)) {
        m_error = error ? error : "The disk couldn't be read.";
        g_free(error);
    }
    m_loaded = true;
}

void MainMenuSavesView::DrawSaveRow(int ti, int si)
{
    CoppermineSaveTitle *title = &list_of(m_list)->titles[ti];
    CoppermineSave *save = &title->saves[si];
    ImGuiStyle &style = ImGui::GetStyle();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImGui::PushID(si);

    const float icon = (g_viewport_mgr.m_scale * 56);
    const float pad = (g_viewport_mgr.m_scale * 12);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;

    ImGui::PushFont(g_font_mgr.m_menu_font_small);
    const char *export_label = "Export";
    const char *delete_label = "Delete";
    const float bw1 = ImGui::CalcTextSize(export_label).x + style.FramePadding.x * 4;
    const float bw2 = ImGui::CalcTextSize(delete_label).x + style.FramePadding.x * 4;
    const float bh = ImGui::GetFrameHeight();
    const float lh = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    ImGui::PushFont(g_font_mgr.m_menu_font_medium);
    const float th = ImGui::GetTextLineHeight();
    ImGui::PopFont();
    const float height = std::max(icon, th + lh + (g_viewport_mgr.m_scale * 4)) + pad * 2;

    ImU32 bg = ImGui::GetColorU32(ImGuiCol_FrameBg);
    ImU32 border = ImGui::GetColorU32(ImGuiCol_Border);
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), bg,
                      (g_viewport_mgr.m_scale * 8));
    dl->AddRect(pos, ImVec2(pos.x + width, pos.y + height), border,
                (g_viewport_mgr.m_scale * 8));

    // Icon: the save's own image, else the game's
    ImVec2 ip(pos.x + pad, pos.y + (height - icon) / 2);
    dl->AddRectFilled(ip, ImVec2(ip.x + icon, ip.y + icon), IM_COL32(0, 0, 0, 120),
                      (g_viewport_mgr.m_scale * 6));
    std::string key = std::string(title->title_id) + "/" + save->dir;
    GLuint tex = Texture(key, &save->icon);
    if (!tex) {
        tex = Texture(title->title_id, &title->icon);
    }
    if (tex) {
        dl->AddImage((ImTextureID)(uint64_t)tex, ip, ImVec2(ip.x + icon, ip.y + icon));
    }

    // Name, then folder, size and date
    const float tx = ip.x + icon + pad;
    const float ty = pos.y + (height - th - lh - (g_viewport_mgr.m_scale * 4)) / 2;
    const float buttons_x = pos.x + width - pad - bw1 - bw2 - style.ItemSpacing.x;
    // Keep the text clear of the buttons on narrow windows
    dl->PushClipRect(ImVec2(tx, pos.y), ImVec2(buttons_x - pad, pos.y + height), true);
    ImGui::PushFont(g_font_mgr.m_menu_font_medium);
    dl->AddText(ImVec2(tx, ty), ImGui::GetColorU32(ImGuiCol_Text), save->name);
    ImGui::PopFont();
    char date[24];
    coppermine_saves_format_time(save->modified, date, sizeof(date));
    std::string detail = std::string(save->dir) + "  \xC2\xB7  " +
                         human_size(save->size) + "  \xC2\xB7  " + date;
    ImGui::PushFont(g_font_mgr.m_menu_font_small);
    dl->AddText(ImVec2(tx, ty + th + (g_viewport_mgr.m_scale * 4)),
                ImGui::GetColorU32(ImGuiCol_TextDisabled), detail.c_str());
    dl->PopClipRect();

    // Buttons
    const float by = pos.y + (height - bh) / 2;
    ImGui::SetCursorScreenPos(ImVec2(buttons_x, by));
    if (ImGui::Button(export_label, ImVec2(bw1, 0))) {
        std::string tid = title->title_id, dir = save->dir;
        std::string suggested = safe_file_name(std::string(title->name) + " - " +
                                               save->name) + ".zip";
        static const SDL_DialogFileFilter zip[] = { { "ZIP archive", "zip" } };
        ShowSaveFileDialog(zip, 1, suggested.c_str(), [this, tid, dir](const char *path) {
            char *error = nullptr;
            std::string p = path;
            if (p.size() < 4 || g_ascii_strcasecmp(p.c_str() + p.size() - 4, ".zip")) {
                p += ".zip";
            }
            if (coppermine_saves_export(tid.c_str(), dir.c_str(), p.c_str(), &error)) {
                m_status = "Exported to " + p;
                m_status_error = false;
            } else {
                m_status = error ? error : "Export failed.";
                m_status_error = true;
            }
            g_free(error);
        });
    }
    ImGui::SameLine();
    if (ImGui::Button(delete_label, ImVec2(bw2, 0))) {
        m_pending = Pending::DeleteSave;
        m_pending_title = title->title_id;
        m_pending_dir = save->dir;
    }
    ImGui::PopFont();

    ImGui::SetCursorScreenPos(pos);
    ImGui::Dummy(ImVec2(width, height));
    ImGui::PopID();
}

void MainMenuSavesView::DrawConfirm()
{
    const char *popup = "Change saves?";
    if (m_pending != Pending::None && !ImGui::IsPopupOpen(popup)) {
        ImGui::OpenPopup(popup);
    }
    ImGui::SetNextWindowSize(g_viewport_mgr.Scale(ImVec2(520, 0)));
    if (!ImGui::BeginPopupModal(popup, nullptr,
                                ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) {
        return;
    }
    ImGui::PushTextWrapPos(0);
    if (m_pending == Pending::DeleteSave) {
        ImGui::TextWrapped("Delete the save %s? This can't be undone. Export it "
                           "first if you might want it back.",
                           m_pending_dir.c_str());
    } else {
        ImGui::TextWrapped("A save named %s is already on the disk. Replace it "
                           "with the one in the ZIP?",
                           m_pending_dir.c_str());
    }
    ImGui::Spacing();
    ImGui::TextColored(ImGui::GetStyle().Colors[ImGuiCol_TextDisabled], "%s",
                       "The console restarts to make this change, so progress "
                       "in the running game that isn't saved is lost.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    const char *yes = m_pending == Pending::DeleteSave ? "Delete and restart"
                                                       : "Replace and restart";
    bool close = false;
    if (ImGui::Button(yes) && !ImGui::IsWindowAppearing()) {
        char *error = nullptr;
        bool ok;
        if (m_pending == Pending::DeleteSave) {
            ok = coppermine_saves_delete(m_pending_title.c_str(),
                                         m_pending_dir.c_str(), &error);
            m_status = ok ? "Deleted " + m_pending_dir : (error ? error : "Delete failed.");
        } else {
            char *conflict = nullptr;
            ok = coppermine_saves_import(m_pending_path.c_str(), true, &conflict,
                                         &error);
            g_free(conflict);
            m_status = ok ? "Imported " + m_pending_path : (error ? error : "Import failed.");
        }
        m_status_error = !ok;
        g_free(error);
        m_loaded = false;
        close = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
        close = true;
    }
    ImGui::SetItemDefaultFocus();
    if (close) {
        m_pending = Pending::None;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void MainMenuSavesView::Draw()
{
    if (!m_loaded) {
        Reload();
    }
    CoppermineSaveList *list = list_of(m_list);

    SectionTitle("Saves");
    ImGui::PushFont(g_font_mgr.m_menu_font_small);
    if (!m_status.empty()) {
        ImVec4 c = m_status_error ? ImVec4(1.0f, 0.55f, 0.5f, 1.0f)
                                  : ImGui::GetStyle().Colors[ImGuiCol_CheckMark];
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(c, "%s", m_status.c_str());
        ImGui::PopTextWrapPos();
    }
    if (!m_error.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextWrapped("%s", m_error.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button("Try again")) {
            m_loaded = false;
        }
        ImGui::PopFont();
        return;
    }

    // Space on E:
    if (list->total_bytes) {
        uint64_t used = list->total_bytes - std::min(list->free_bytes, list->total_bytes);
        ImGui::Text("%s free of %s on the hard disk",
                    human_size(list->free_bytes).c_str(),
                    human_size(list->total_bytes).c_str());
        ImGui::ProgressBar(float(double(used) / list->total_bytes),
                           ImVec2(-FLT_MIN, (g_viewport_mgr.m_scale * 6)), "");
    }

    if (ImGui::Button("Import saves")) {
        static const SDL_DialogFileFilter zip[] = { { "ZIP archive", "zip" } };
        ShowOpenFileDialog(zip, 1, nullptr, [this](const char *path) {
            char *error = nullptr, *conflict = nullptr;
            if (coppermine_saves_import(path, false, &conflict, &error)) {
                m_status = std::string("Imported ") + path;
                m_status_error = false;
                m_loaded = false;
            } else if (conflict) {
                m_pending = Pending::ReplaceImport;
                m_pending_dir = conflict;
                m_pending_path = path;
            } else {
                m_status = error ? error : "Import failed.";
                m_status_error = true;
            }
            g_free(error);
            g_free(conflict);
        });
    }
    ImGui::SameLine();
    if (ImGui::Button("Back up all saves")) {
        char name[64];
        time_t now = time(nullptr);
        strftime(name, sizeof(name), "Coppermine saves %Y-%m-%d.zip", localtime(&now));
        static const SDL_DialogFileFilter zip[] = { { "ZIP archive", "zip" } };
        ShowSaveFileDialog(zip, 1, name, [this](const char *path) {
            char *error = nullptr;
            std::string p = path;
            if (p.size() < 4 || g_ascii_strcasecmp(p.c_str() + p.size() - 4, ".zip")) {
                p += ".zip";
            }
            if (coppermine_saves_export(nullptr, nullptr, p.c_str(), &error)) {
                m_status = "Backed up to " + p;
                m_status_error = false;
            } else {
                m_status = error ? error : "Back-up failed.";
                m_status_error = true;
            }
            g_free(error);
        });
    }
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) {
        m_loaded = false;
        m_status.clear();
    }
    ImGui::PopFont();

    if (list->count == 0) {
        ImGui::Dummy(g_viewport_mgr.Scale(ImVec2(0, 16)));
        ImGui::TextDisabled("No saves yet. They appear here once a game saves.");
    }

    for (int ti = 0; ti < list->count; ti++) {
        CoppermineSaveTitle *t = &list->titles[ti];
        ImGui::PushID(ti);
        ImGui::Dummy(g_viewport_mgr.Scale(ImVec2(0, 10)));
        // Game heading: its image, name, title ID and space used
        const float hi = (g_viewport_mgr.m_scale * 28);
        ImVec2 p = ImGui::GetCursorScreenPos();
        GLuint tex = Texture(t->title_id, &t->icon);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        if (tex) {
            dl->AddImage((ImTextureID)(uint64_t)tex, p, ImVec2(p.x + hi, p.y + hi));
        }
        ImGui::PushFont(g_font_mgr.m_menu_font_medium);
        float x = p.x + (tex ? hi + (g_viewport_mgr.m_scale * 10) : 0);
        dl->AddText(ImVec2(x, p.y + (hi - ImGui::GetTextLineHeight()) / 2),
                    ImGui::GetColorU32(ImGuiCol_Text), t->name);
        float nw = ImGui::CalcTextSize(t->name).x;
        ImGui::PopFont();
        ImGui::PushFont(g_font_mgr.m_menu_font_small);
        std::string sub = std::string(t->title_id) + "  \xC2\xB7  " +
                          std::to_string(t->save_count) +
                          (t->save_count == 1 ? " save" : " saves") +
                          "  \xC2\xB7  " + human_size(t->size);
        dl->AddText(ImVec2(x + nw + (g_viewport_mgr.m_scale * 12),
                           p.y + (hi - ImGui::GetTextLineHeight()) / 2),
                    ImGui::GetColorU32(ImGuiCol_TextDisabled), sub.c_str());
        ImGui::PopFont();
        ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, hi));
        if (t->save_count == 0) {
            ImGui::TextDisabled("Game data only, no saves");
        }
        for (int si = 0; si < t->save_count; si++) {
            DrawSaveRow(ti, si);
        }
        ImGui::PopID();
    }

    DrawConfirm();
}
