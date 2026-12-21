// SPDX-License-Identifier: GPL-2.0-or-later
//
// Coppermine has no Xbox dashboard. When a game asks for it, the firmware
// reports it through the host options port and the machine pauses; this
// window says so and offers to restart the game or quit. Also reports an
// inserted image that isn't an Xbox game.
#pragma once

class DashboardExitDialog
{
public:
    void Draw();

private:
    bool m_open = false;
    unsigned m_reason = 0;
    unsigned m_detail = 0;
};

extern DashboardExitDialog g_dashboard_exit;
