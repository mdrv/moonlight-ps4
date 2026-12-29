// Copyright (C) 2026 fourletterworkshop.com
// Copyright (C) 2026 natko (github.com/natkokrasevac)
// This file is part of Moonlight MP for PlayStation 4.
// Moonlight MP for PlayStation 4 is free software: you can redistribute it
// and/or modify it under the terms of the GNU General Public License as
// published by the Free Software Foundation, either version 3 of the License,
// or (at your option) any later version.
// Moonlight MP for PlayStation 4 is distributed in the hope that it will be
// useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General
// Public License for more details.
// You should have received a copy of the GNU General Public License along with
// Moonlight MP for PlayStation 4. If not, see <https://www.gnu.org/licenses/>.
//

// === Shortcuts.h ============================================================
//
// In-stream shortcut (chord) definitions shared by the settings store, the
// controller streaming engine, the application layer, and the settings UI.
//
// A shortcut is a button MASK over the raw ORBIS_PAD_BUTTON_* bits of
// ps4::ControllerState::buttons. Four shortcuts exist:
//   exit  - stops the stream (held for 1 s)
//   guide - synthesizes the PS/Guide button (Pulse/Hold mode)
//   stats - toggles the statistics overlay (edge-triggered)
//   mouse - toggles touchpad mouse emulation (edge-triggered)
//
// This header is the single source of truth for the raw button bits, which
// were previously duplicated as magic hex in ControllerInputStreaming.cpp
// and MoonlightApp.cpp. It deals ONLY in raw bits; the host-side button
// flag mapping (A_FLAG and friends) stays private to the streaming engine.
//
// The PS and Share buttons are reserved by the PS4 OS and are deliberately
// not representable in a shortcut.
//
// Dependencies: C++ standard library subset supported by the PS4 toolchain.
// =============================================================================

#ifndef MOONLIGHT_SHORTCUTS_H
#define MOONLIGHT_SHORTCUTS_H

#include <cstdint>
#include <cstring>

namespace ml {

// ---------------------------------------------------------------------------
// Raw button bits (ORBIS_PAD_BUTTON_*)
// ---------------------------------------------------------------------------

// All bits below are verified against the forwarding code in
// ControllerInputStreaming.cpp, except L2/R2 which the engine never forwards
// digitally (only the analog trigger bytes reach the host); those two use
// the standard SDK values.

constexpr uint32_t kBtnL3       = 0x00000002u;  // ORBIS_PAD_BUTTON_L3
constexpr uint32_t kBtnR3       = 0x00000004u;  // ORBIS_PAD_BUTTON_R3
constexpr uint32_t kBtnOptions  = 0x00000008u;  // ORBIS_PAD_BUTTON_OPTIONS
constexpr uint32_t kBtnUp       = 0x00000010u;  // ORBIS_PAD_BUTTON_UP
constexpr uint32_t kBtnRight    = 0x00000020u;  // ORBIS_PAD_BUTTON_RIGHT
constexpr uint32_t kBtnDown     = 0x00000040u;  // ORBIS_PAD_BUTTON_DOWN
constexpr uint32_t kBtnLeft     = 0x00000080u;  // ORBIS_PAD_BUTTON_LEFT
constexpr uint32_t kBtnL2       = 0x00000100u;  // ORBIS_PAD_BUTTON_L2 (SDK value)
constexpr uint32_t kBtnR2       = 0x00000200u;  // ORBIS_PAD_BUTTON_R2 (SDK value)
constexpr uint32_t kBtnL1       = 0x00000400u;  // ORBIS_PAD_BUTTON_L1
constexpr uint32_t kBtnR1       = 0x00000800u;  // ORBIS_PAD_BUTTON_R1
constexpr uint32_t kBtnTriangle = 0x00001000u;  // ORBIS_PAD_BUTTON_TRIANGLE
constexpr uint32_t kBtnCircle   = 0x00002000u;  // ORBIS_PAD_BUTTON_CIRCLE
constexpr uint32_t kBtnCross    = 0x00004000u;  // ORBIS_PAD_BUTTON_CROSS
constexpr uint32_t kBtnSquare   = 0x00008000u;  // ORBIS_PAD_BUTTON_SQUARE
constexpr uint32_t kBtnTouchpad = 0x00100000u;  // ORBIS_PAD_BUTTON_TOUCH_PAD

/// Every button a shortcut may contain.
constexpr uint32_t kShortcutButtonAny =
    kBtnL3 | kBtnR3 | kBtnOptions | kBtnUp | kBtnRight | kBtnDown | kBtnLeft |
    kBtnL2 | kBtnR2 | kBtnL1 | kBtnR1 | kBtnTriangle | kBtnCircle | kBtnCross |
    kBtnSquare | kBtnTouchpad;

// ---------------------------------------------------------------------------
// Shortcut configuration
// ---------------------------------------------------------------------------

/// The four configurable in-stream shortcuts: one button mask each plus a
/// passthrough flag per shortcut. When passthrough is false (the default)
/// the shortcut's buttons are masked from the host while the shortcut is
/// active; when true the buttons reach the host game as well.
///
/// Defaults reproduce the pre-configuration behavior of every shortcut.
struct ShortcutConfig {
    /// Stops the stream after a 1-second hold. Never empty: an exit
    /// shortcut of Off would leave no in-stream way to leave a stream.
    uint32_t exitMask = kBtnOptions | kBtnL3;
    /// Synthesizes the PS/Guide button (see GuideChordMode).
    uint32_t guideMask = kBtnL1 | kBtnR1 | kBtnOptions;
    /// Toggles the statistics overlay.
    uint32_t statsMask = kBtnL1 | kBtnR1 | kBtnTouchpad;
    /// Toggles touchpad mouse emulation.
    uint32_t mouseMask = kBtnOptions | kBtnTouchpad;
    bool exitPassthrough = false;
    bool guidePassthrough = false;
    bool statsPassthrough = false;
    bool mousePassthrough = false;
};

/// Number of buttons in a mask (0..16).
inline int shortcutButtonCount(uint32_t mask) {
    int count = 0;
    while (mask != 0) {
        mask &= (mask - 1);
        ++count;
    }
    return count;
}

/// True when every bit of the mask names a bindable button.
inline bool shortcutMaskKnown(uint32_t mask) {
    return (mask & ~kShortcutButtonAny) == 0;
}

// ---------------------------------------------------------------------------
// Shortcut identities
// ---------------------------------------------------------------------------

/// The four configurable shortcuts. Declaration order is the config/INI and
/// settings-row order, not runtime priority: at runtime the longest fully
/// held combo wins, and ties resolve in the order Mouse, Guide, Exit, Stats.
enum class Shortcut : uint8_t {
    Exit,   ///< Stops the stream after a 1-second hold.
    Guide,  ///< Synthesizes the PS/Guide button.
    Stats,  ///< Toggles the statistics overlay.
    Mouse   ///< Toggles touchpad mouse emulation.
};

/// Number of configurable shortcuts.
constexpr int kShortcutCount = 4;

// ---------------------------------------------------------------------------
// Text form ("options+l3")
// ---------------------------------------------------------------------------

// Button table shared by the parser and the formatter. Parse names are
// lowercase; the formatter uses the display spelling. The table order is
// the display order.
struct ShortcutButtonName {
    uint32_t bit;
    const char* parseName;
    const char* displayName;
};

constexpr ShortcutButtonName kShortcutButtonNames[16] = {
    {kBtnCross,    "cross",    "Cross"},
    {kBtnCircle,   "circle",   "Circle"},
    {kBtnSquare,   "square",   "Square"},
    {kBtnTriangle, "triangle", "Triangle"},
    {kBtnL1,       "l1",       "L1"},
    {kBtnR1,       "r1",       "R1"},
    {kBtnL2,       "l2",       "L2"},
    {kBtnR2,       "r2",       "R2"},
    {kBtnL3,       "l3",       "L3"},
    {kBtnR3,       "r3",       "R3"},
    {kBtnOptions,  "options",  "Options"},
    {kBtnUp,       "up",       "Up"},
    {kBtnDown,     "down",     "Down"},
    {kBtnLeft,     "left",     "Left"},
    {kBtnRight,    "right",    "Right"},
    {kBtnTouchpad, "touchpad", "Touchpad"},
};

/// Case-insensitive comparison of a counted span against a lowercase name.
inline bool shortcutNameEquals(const char* start, int len, const char* name) {
    int i = 0;
    for (; i < len && name[i] != '\0'; ++i) {
        char c = start[i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (c != name[i]) {
            return false;
        }
    }
    return i == len && name[i] == '\0';
}

/// Case-insensitive equality of a whole NUL-terminated string with a
/// lowercase name.
inline bool shortcutTextEquals(const char* text, const char* name) {
    int i = 0;
    for (; name[i] != '\0'; ++i) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        if (c != name[i]) {
            return false;
        }
    }
    return text[i] == '\0';
}

/// Parses the text form of a shortcut mask: button names joined by '+',
/// case-insensitive, spaces allowed around tokens ("L1 + r1 + Touchpad").
/// "off" or an empty/blank string parses as 0 (shortcut disabled).
/// Returns true when the whole string was understood; false (with
/// outMask untouched) on any unknown token, in which case the caller
/// keeps the default. Masks with unknown non-button bits are rejected.
inline bool parseShortcutMask(const char* text, uint32_t& outMask) {
    if (text == nullptr) {
        return false;
    }
    // Skip leading spaces.
    while (*text == ' ' || *text == '\t') {
        ++text;
    }
    if (*text == '\0') {
        outMask = 0;
        return true;
    }
    if (shortcutTextEquals(text, "off")) {
        outMask = 0;
        return true;
    }

    uint32_t mask = 0;
    const char* p = text;
    for (;;) {
        // Trim spaces before the token.
        while (*p == ' ' || *p == '\t') {
            ++p;
        }
        // Token extent: up to '+' or end of string.
        const char* start = p;
        while (*p != '\0' && *p != '+') {
            ++p;
        }
        // Trim spaces after the token.
        const char* end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
            --end;
        }
        const int len = static_cast<int>(end - start);
        if (len <= 0) {
            return false;  // empty token ("a++b" or trailing '+')
        }
        bool matched = false;
        for (const ShortcutButtonName& btn : kShortcutButtonNames) {
            if (shortcutNameEquals(start, len, btn.parseName)) {
                mask |= btn.bit;
                matched = true;
                break;
            }
        }
        if (!matched) {
            return false;
        }
        if (*p == '\0') {
            break;
        }
        ++p;  // step over '+'
    }
    if (!shortcutMaskKnown(mask)) {
        return false;
    }
    outMask = mask;
    return true;
}

/// Writes the display form ("Options + L3") into out[0..cap-1], always
/// NUL-terminating. Returns the number of characters EXCLUDING the NUL
/// that the full text would need (so a return value >= cap means it was
/// truncated). A mask of 0 writes "Off".
inline int formatShortcutMask(uint32_t mask, char* out, int cap) {
    if (out == nullptr || cap <= 0) {
        return 0;
    }
    if (mask == 0) {
        // "Off"
        if (cap < 4) {
            if (cap >= 1) {
                out[0] = '\0';
            }
            return 3;
        }
        out[0] = 'O';
        out[1] = 'f';
        out[2] = 'f';
        out[3] = '\0';
        return 3;
    }
    int written = 0;
    bool first = true;
    for (const ShortcutButtonName& btn : kShortcutButtonNames) {
        if ((mask & btn.bit) == 0) {
            continue;
        }
        // Separator (before every button except the first).
        if (!first) {
            if (written + 1 < cap) {
                out[written] = ' ';
                ++written;
            } else {
                ++written;
            }
            if (written + 1 < cap) {
                out[written] = '+';
                ++written;
            } else {
                ++written;
            }
            if (written + 1 < cap) {
                out[written] = ' ';
                ++written;
            } else {
                ++written;
            }
        }
        first = false;
        for (const char* c = btn.displayName; *c != '\0'; ++c) {
            if (written + 1 < cap) {
                out[written] = *c;
            }
            ++written;
        }
    }
    if (written < cap) {
        out[written] = '\0';
    } else if (cap > 0) {
        out[cap - 1] = '\0';
    }
    return written;
}

} // namespace ml

#endif // MOONLIGHT_SHORTCUTS_H
