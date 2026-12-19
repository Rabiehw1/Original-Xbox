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
#pragma once
#include "scene.hh"

class PopupMenuScene : public Scene {
public:
    void Show() override;
    void Hide() override;
    bool Draw() override;
    void RequestBack() { back = true; }
    void SnapshotLoaded() { loaded = true; }

private:
    bool back = false;
    bool loaded = false;
    bool resume = false;
};

extern PopupMenuScene g_popup_menu;
