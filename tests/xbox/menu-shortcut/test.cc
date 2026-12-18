// Coppermine gameplay shortcuts, 2026-12-18. GPL-2.0-or-later.
#include "../../../ui/xui/menu-shortcut.hh"
#include <cassert>

int main()
{
    MenuShortcut menu;
    assert(!menu.Pressed(true, true, false, true)); // Power On exit frame
    assert(!menu.Pressed(false, true, true, false)); // held through startup
    assert(!menu.Pressed(false, true, false, false));
    assert(menu.Pressed(false, true, true, false)); // fresh Guide
    assert(!menu.Pressed(false, true, true, false)); // no repeat
    assert(!menu.Pressed(false, false, false, true)); // dashboard Esc
    assert(!menu.Pressed(false, false, true, false)); // dashboard Guide
    assert(!menu.Pressed(false, true, true, false)); // held into gameplay
    assert(menu.Pressed(false, true, false, true)); // fresh Esc
}
