// Coppermine gameplay shortcuts, 2026-12-18. GPL-2.0-or-later.
#pragma once

class MenuShortcut {
    bool padHeld = false;

public:
    // Power On discards input, so require release before accepting a
    // controller button that was already held during the opening.
    bool Pressed(bool opening, bool gameplay, bool padDown, bool escapePressed)
    {
        const bool padPressed = padDown && !padHeld;
        padHeld = opening || padDown;
        return !opening && gameplay && (padPressed || escapePressed);
    }
};
