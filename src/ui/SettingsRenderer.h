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

// === SettingsRenderer.h =====================================================
//
// OpenOrbis Moonlight client — CPU Settings overlay renderer.
//
// Consumes a plain `SettingsRenderState` snapshot produced by UiManager and
// draws the Settings overlay (centered modal dialog + tab strip + the active
// tab's rows) into the shared CPU UiCompositor surface, which is then
// presented through the UiBlitter. It is deliberately NOT a generic
// widget/scene-graph/layout framework.
//
// Ownership model:
//   UiManager          : state, navigation, intents, Settings open/closed,
//                        selected row and tab, Settings values.
//   SettingsRenderer   : presentation only (layout + drawing into UiCompositor).
//
// This header exposes only project-owned types. No OpenOrbis SDK types appear here.
// =============================================================================

#ifndef UI_SETTINGS_RENDERER_H
#define UI_SETTINGS_RENDERER_H

#include <cstdint>
#include <string>
#include <vector>

#include "platform/ps4/UiCompositor.h"   // ps4::UiCompositor, ps4::Rect
#include "UiManager.h"                   // ui::SettingsRenderState, ui::SettingsRowRenderData
#include "UiStrings.h"                   // ui::UiStrings tab labels

namespace ps4 {
class FontRasterizer;
}

namespace ui {

// ---------------------------------------------------------------------------
// Settings tabs
// ---------------------------------------------------------------------------

/// Number of Settings tabs. One tab per former Settings section, in the same
/// order (Stream, Client, Host, Gamepad, Shortcuts).
constexpr int kSettingsTabCount = 5;

/// Global row range covered by one Settings tab. Rows are identified by the
/// global Settings row id space (0..24) that UiManager navigation and
/// `SettingsRenderState::selectedIndex` use; each tab shows a contiguous
/// slice of that space.
struct SettingsTabRange {
    int firstRow;  ///< First global row id on the tab.
    int rowCount;  ///< Number of rows (global ids firstRow..firstRow+rowCount-1).
};

/// One entry per tab, indexed by tab id (0 = Stream, 1 = Client, 2 = Host,
/// 3 = Gamepad, 4 = Shortcuts). Single source of truth for the tab ranges: both the
/// renderer's per-page geometry and UiManager's navigation bounds read this
/// table, so they can never disagree.
constexpr SettingsTabRange kSettingsTabRanges[kSettingsTabCount] = {
    {0, 6},    // Stream: Resolution .. Stream Statistics.
    {6, 4},    // Client: Presentation Style .. Auto Update Check.
    {10, 2},   // Host: Speakers, Game Optimization.
    {12, 5},   // Gamepad: Stick Deadzone .. Touchpad 2-Finger Guide.
    {17, 8},   // Shortcuts: Exit Shortcut .. Mouse Passthrough.
};

/// First global row id on Settings tab `tab`.
/// Precondition: 0 <= tab < kSettingsTabCount.
constexpr int settingsTabFirstRow(int tab) {
    return kSettingsTabRanges[tab].firstRow;
}

/// Number of rows on Settings tab `tab`.
/// Precondition: 0 <= tab < kSettingsTabCount.
constexpr int settingsTabRowCount(int tab) {
    return kSettingsTabRanges[tab].rowCount;
}

/// Title-case label drawn in the tab strip for Settings tab `tab`.
constexpr const char* kSettingsTabLabels[kSettingsTabCount] = {
    UiStrings::kTabStream,
    UiStrings::kTabClient,
    UiStrings::kTabHost,
    UiStrings::kTabGamepad,
    UiStrings::kTabShortcuts,
};

// ---------------------------------------------------------------------------
// SettingsRenderer
// ---------------------------------------------------------------------------

/// CPU Settings overlay renderer. Owns the Settings layout geometry and draws
/// the Settings overlay into a UiCompositor surface using only fillRect /
/// strokeRect / drawText / clipping.
///
/// This class is main-thread owned. It contains no OpenOrbis SDK calls.
class SettingsRenderer {
public:
    /// Constructor performs no fallible operations.
    SettingsRenderer();

    /// Destructor acts as a final safety net; orderly shutdown should be
    /// performed by calling shutdown() explicitly.
    ~SettingsRenderer();

    // Non-copyable, non-movable.
    SettingsRenderer(const SettingsRenderer&) = delete;
    SettingsRenderer& operator=(const SettingsRenderer&) = delete;
    SettingsRenderer(SettingsRenderer&&) = delete;
    SettingsRenderer& operator=(SettingsRenderer&&) = delete;

    /// Retain the FontRasterizer reference for text drawing. Returns true on
    /// success. On failure the object remains safe to shut down or destroy.
    bool initialize(ps4::FontRasterizer* fonts);

    /// Release retained resources. Safe after partial initialization, normal
    /// completion, or repeated calls (idempotent). Must not throw.
    void shutdown();

    /// Returns true once initialize() has succeeded and before shutdown().
    bool isInitialized() const;

    // --- Layout / visual bounds helpers ------------------------------------
    // These are the single source of Settings visual-bounds arithmetic, so
    // dirty-region invalidation and rendering never disagree. The panel is
    // one page per tab, so the panel height/position and the row positions
    // depend on the active tab.

    /// Screen-space bounds of the full-screen dim layer.
    ps4::Rect dimBounds() const;

    /// Screen-space bounds of the centered Settings modal panel for tab
    /// `tab`.
    ps4::Rect panelBounds(int tab) const;

    /// Screen-space bounds of the row at global id `rowIndex` on tab
    /// `tab`. A few pixels of conservative padding are included.
    ps4::Rect rowBounds(int rowIndex, int tab) const;

    // --- Rendering ----------------------------------------------------------

    /// Full-compose the Settings overlay (dim + panel + tab strip + the
    /// active tab's rows + legend + footer) for the given state into `comp`.
    void renderFull(const SettingsRenderState& state, ps4::UiCompositor& comp);

private:
    // --- Layout geometry ----------------------------------------------------
    float panelW() const { return 960.0f; }
    /// Per-page panel height: title block + tab strip + the tab's rows +
    /// legend + footer, plus the top/bottom margins.
    float panelH(int tab) const {
        return margin() + titleBlockHeight() + stripHeight() + stripGap() +
               settingsTabRowCount(tab) * rowHeight() + footerGap() +
               legendBlockHeight() + footerBlockHeight() + margin();
    }
    float panelX() const { return (1920.0f - panelW()) * 0.5f; }
    float panelY(int tab) const { return (1080.0f - panelH(tab)) * 0.5f; }
    float margin() const { return 24.0f; }
    float rowHeight() const { return 40.0f; }
    float titleBlockHeight() const { return 44.0f; }
    /// Tab strip band height under the title.
    float stripHeight() const { return 48.0f; }
    /// Gap between the tab strip and the first row.
    float stripGap() const { return 8.0f; }
    /// Gap between the last row and the legend line.
    float footerGap() const { return 12.0f; }
    /// Legend block height (one RegularSmall line + breathing room).
    float legendBlockHeight() const { return 30.0f; }
    /// Footer block height (two RegularSmall lines + breathing room).
    float footerBlockHeight() const { return 64.0f; }

    /// The Y position of the top of the row at global id `rowIndex` when
    /// tab `tab` is active: the rows stack directly under the tab strip,
    /// starting at the tab's first global row id.
    float rowTop(int rowIndex, int tab) const;

    /// Draw the tab strip (five equal slots under the title; the active tab
    /// gets a selection fill and an accent underline) into `comp`.
    void drawTabStrip(const SettingsRenderState& state, ps4::UiCompositor& comp);

    /// Draw a single row into `comp` at the given Y position.
    void drawRow(const SettingsRowRenderData& row, int rowIndex,
                 float rowY, ps4::UiCompositor& comp);

    // --- State --------------------------------------------------------------
    ps4::FontRasterizer* m_fonts = nullptr;
    bool m_initialized = false;
};

} // namespace ui

#endif // UI_SETTINGS_RENDERER_H
