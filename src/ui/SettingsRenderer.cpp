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

// === SettingsRenderer.cpp ===================================================
//
// OpenOrbis Moonlight client — CPU Settings overlay renderer.
//
// Implements the SettingsRenderer: draws the Settings overlay (centered modal
// dialog + tab strip + the active tab's rows) into the shared CPU UiCompositor
// surface using only fillRect / strokeRect / drawText / clipping. It consumes
// a plain SettingsRenderState snapshot and owns the Settings layout geometry.
//
// This translation unit contains no OpenOrbis SDK calls.
// =============================================================================

#include "SettingsRenderer.h"

#include "platform/ps4/FontRasterizer.h"
#include "UiTheme.h"
#include "UiStrings.h"
#include "UiRenderPrimitives.h"

#include <cstdio>    // printf, fflush

namespace ui {

// ---------------------------------------------------------------------------
// Diagnostics helper
// ---------------------------------------------------------------------------

static void settingsDiagPrint(const char* msg) {
    printf("%s\n", msg);
    fflush(stdout);
}

// ---------------------------------------------------------------------------
// Construction / Destruction
// ---------------------------------------------------------------------------

SettingsRenderer::SettingsRenderer() = default;

SettingsRenderer::~SettingsRenderer() {
    if (m_initialized) {
        shutdown();
    }
}

// ---------------------------------------------------------------------------
// Initialization / Shutdown
// ---------------------------------------------------------------------------

bool SettingsRenderer::initialize(ps4::FontRasterizer* fonts) {
    if (m_initialized) {
        return true;
    }
    if (!fonts) {
        return false;
    }
    m_fonts = fonts;
    m_initialized = true;
    return true;
}

void SettingsRenderer::shutdown() {
    m_fonts = nullptr;
    m_initialized = false;
}

bool SettingsRenderer::isInitialized() const {
    return m_initialized;
}

// ---------------------------------------------------------------------------
// Layout geometry
// ---------------------------------------------------------------------------

/// Clamp `tab` into the valid tab range so a malformed render snapshot can
/// never index the shared tab tables out of bounds.
static int clampSettingsTab(int tab) {
    if (tab < 0) {
        return 0;
    }
    if (tab >= kSettingsTabCount) {
        return kSettingsTabCount - 1;
    }
    return tab;
}

ps4::Rect SettingsRenderer::dimBounds() const {
    return ps4::Rect{0, 0, 1920, 1080};
}

ps4::Rect SettingsRenderer::panelBounds(int tab) const {
    const int t = clampSettingsTab(tab);
    return ps4::Rect{static_cast<int>(panelX()), static_cast<int>(panelY(t)),
                     static_cast<int>(panelW()), static_cast<int>(panelH(t))};
}

float SettingsRenderer::rowTop(int rowIndex, int tab) const {
    const int t = clampSettingsTab(tab);
    // The active tab's rows stack directly under the tab strip, starting at
    // the tab's first global row id.
    const float baseY = panelY(t) + margin() + titleBlockHeight() +
                        stripHeight() + stripGap();
    return baseY + (rowIndex - settingsTabFirstRow(t)) * rowHeight();
}

ps4::Rect SettingsRenderer::rowBounds(int rowIndex, int tab) const {
    const int t = clampSettingsTab(tab);
    const float y = rowTop(rowIndex, t);
    const int pad = 3;
    return ps4::Rect{static_cast<int>(panelX()) - pad,
                     static_cast<int>(y) - pad,
                     static_cast<int>(panelW()) + pad * 2,
                     static_cast<int>(rowHeight()) + pad * 2};
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

void SettingsRenderer::renderFull(const SettingsRenderState& state,
                                  ps4::UiCompositor& comp) {
    if (!m_fonts) {
        return;
    }

    const int tab = clampSettingsTab(state.selectedTab);

    // Centered modal panel (opaque/semi-opaque) with outline. The panel is
    // one page per tab: its height (and thus its vertical position) follows
    // the active tab's row count.
    const int px = static_cast<int>(panelX());
    const int py = static_cast<int>(panelY(tab));
    const int pw = static_cast<int>(panelW());
    const int ph = static_cast<int>(panelH(tab));
    comp.fillRect(px, py, pw, ph,
                  UiTheme::kPanelFillR, UiTheme::kPanelFillG, UiTheme::kPanelFillB, 250);
    comp.strokeRect(px, py, pw, ph, 2,
                    UiTheme::kPanelBorderR, UiTheme::kPanelBorderG, UiTheme::kPanelBorderB, 255);

    // Panel content.
    const float contentX = panelX() + margin();

    // Title "Settings" (Bold).
    float baselineY = 0.0f, lineHeight = 0.0f;
    m_fonts->getHorizontalLayout(ps4::FontRasterizer::FontFace::Bold,
                                 baselineY, lineHeight);
    comp.drawText(ps4::FontRasterizer::FontFace::Bold, UiStrings::kSettings,
                  contentX, panelY(tab) + margin() + baselineY,
                  UiTheme::kTextR, UiTheme::kTextG, UiTheme::kTextB);

    // Separator under the title.
    const float titleBottom = panelY(tab) + margin() + titleBlockHeight();
    comp.fillRect(px, static_cast<int>(titleBottom - 8.0f),
                  pw, 2, UiTheme::kSeparatorR, UiTheme::kSeparatorG, UiTheme::kSeparatorB, 255);

    // Tab strip under the title.
    drawTabStrip(state, comp);

    // The active tab's rows only (global row ids firstRow..lastRow-1).
    const int firstRow = settingsTabFirstRow(tab);
    const int lastRow = firstRow + settingsTabRowCount(tab);
    for (int i = firstRow; i < lastRow && i < static_cast<int>(state.rows.size()); ++i) {
        drawRow(state.rows[i], i, rowTop(i, tab), comp);
    }

    // --- Legend (input hints) -----------------------------------------------
    // One small muted line between the last row and the footer.
    float smallBaselineY = 0.0f, smallLineHeight = 0.0f;
    m_fonts->getHorizontalLayout(ps4::FontRasterizer::FontFace::RegularSmall,
                                 smallBaselineY, smallLineHeight);
    const float rowsBottom =
        rowTop(firstRow + settingsTabRowCount(tab) - 1, tab) + rowHeight();
    const float legendY = rowsBottom + footerGap();
    comp.drawText(ps4::FontRasterizer::FontFace::RegularSmall,
                  UiStrings::kSettingsTabLegend,
                  contentX, legendY + smallBaselineY,
                  UiTheme::kDisabledTextR, UiTheme::kDisabledTextG, UiTheme::kDisabledTextB);

    // --- Footer (app name + version) ---------------------------------------
    // Two small lines pinned to the bottom of the panel, using the
    // RegularSmall face.
    const float footerBottom = panelY(tab) + panelH(tab) - margin();
    const float footerLine1Y = footerBottom - smallLineHeight * 2.0f;
    const float footerLine2Y = footerBottom - smallLineHeight;
    comp.drawText(ps4::FontRasterizer::FontFace::RegularSmall, UiStrings::kAppName,
                  contentX, footerLine1Y + smallBaselineY,
                  UiTheme::kDisabledTextR, UiTheme::kDisabledTextG, UiTheme::kDisabledTextB);
    comp.drawText(ps4::FontRasterizer::FontFace::RegularSmall, UiStrings::kVersionLabel,
                  contentX, footerLine2Y + smallBaselineY,
                  UiTheme::kDisabledTextR, UiTheme::kDisabledTextG, UiTheme::kDisabledTextB);
    // Version number, right-aligned on the same line as the version label.
    drawRightAlignedText(comp, *m_fonts, ps4::FontRasterizer::FontFace::RegularSmall,
                         UiStrings::kVersionNumber,
                         panelX() + panelW() - margin(), footerLine2Y + smallBaselineY,
                         UiTheme::kDisabledTextR, UiTheme::kDisabledTextG, UiTheme::kDisabledTextB);
}

// ---------------------------------------------------------------------------
// Tab strip
// ---------------------------------------------------------------------------

void SettingsRenderer::drawTabStrip(const SettingsRenderState& state,
                                    ps4::UiCompositor& comp) {
    if (!m_fonts) {
        return;
    }

    const int tab = clampSettingsTab(state.selectedTab);
    const int stripTop = static_cast<int>(panelY(tab) + margin() +
                                          titleBlockHeight());
    const int stripW = static_cast<int>(panelW() - margin() * 2.0f);
    const int slotW = stripW / kSettingsTabCount;

    // Labels are vertically centered inside the strip (Regular face).
    float baselineY = 0.0f, lineHeight = 0.0f;
    m_fonts->getHorizontalLayout(ps4::FontRasterizer::FontFace::Regular,
                                 baselineY, lineHeight);
    const float labelBaseline = panelY(tab) + margin() + titleBlockHeight() +
                                (stripHeight() - lineHeight) * 0.5f +
                                baselineY;

    for (int t = 0; t < kSettingsTabCount; ++t) {
        const int slotX = static_cast<int>(panelX() + margin()) + t * slotW;
        const bool active = (t == tab);
        if (active) {
            // Selection fill across the active slot.
            comp.fillRect(slotX, stripTop, slotW, static_cast<int>(stripHeight()),
                          UiTheme::kSelectionR, UiTheme::kSelectionG,
                          UiTheme::kSelectionB, 255);
            // Accent underline across the active slot's bottom edge.
            comp.strokeRect(slotX, stripTop + static_cast<int>(stripHeight()) - 2,
                            slotW, 2, 2,
                            UiTheme::kAccentR, UiTheme::kAccentG,
                            UiTheme::kAccentB, 255);
        }
        // Active label in the primary text color; inactive labels dimmed.
        drawCenteredText(comp, *m_fonts, ps4::FontRasterizer::FontFace::Regular,
                         kSettingsTabLabels[t],
                         static_cast<float>(slotX), static_cast<float>(slotW),
                         labelBaseline,
                         active ? UiTheme::kTextR : UiTheme::kDisabledTextR,
                         active ? UiTheme::kTextG : UiTheme::kDisabledTextG,
                         active ? UiTheme::kTextB : UiTheme::kDisabledTextB);
    }
}

// ---------------------------------------------------------------------------
// Row drawing
// ---------------------------------------------------------------------------

void SettingsRenderer::drawRow(const SettingsRowRenderData& row, int rowIndex,
                               float rowY, ps4::UiCompositor& comp) {
    if (!m_fonts) {
        return;
    }

    const int px = static_cast<int>(panelX());
    const int pw = static_cast<int>(panelW());
    const int ry = static_cast<int>(rowY);
    const int rh = static_cast<int>(rowHeight());

    // Selection highlight (only for enabled selected rows).
    if (row.selected && row.enabled) {
        comp.fillRect(px, ry, pw, rh,
                      UiTheme::kSelectionR, UiTheme::kSelectionG, UiTheme::kSelectionB, 255);
        comp.strokeRect(px, ry, pw, rh, 2,
                        UiTheme::kAccentR, UiTheme::kAccentG, UiTheme::kAccentB, 255);
    }

    // Label and value.
    const float contentX = panelX() + margin();
    float baselineY = 0.0f, lineHeight = 0.0f;
    m_fonts->getHorizontalLayout(ps4::FontRasterizer::FontFace::Regular,
                                 baselineY, lineHeight);
    const float textBaseline = rowY + (rowHeight() - lineHeight) * 0.5f +
                               baselineY;

    const float valueRightX = panelX() + panelW() - margin();
    if (row.enabled) {
        comp.drawText(ps4::FontRasterizer::FontFace::Regular, row.label.c_str(),
                      contentX, textBaseline,
                      UiTheme::kTextR, UiTheme::kTextG, UiTheme::kTextB);
        // Value, right-aligned within the panel. A value that exceeds the
        // recommended value for the current stream specs is drawn emphasized
        // (orange, bold) to flag the over-recommendation.
        if (row.valueWarning) {
            drawRightAlignedText(comp, *m_fonts,
                                 ps4::FontRasterizer::FontFace::RegularBold,
                                 row.value.c_str(), valueRightX, textBaseline,
                                 UiTheme::kValueWarningR, UiTheme::kValueWarningG,
                                 UiTheme::kValueWarningB);
        } else {
            drawRightAlignedText(comp, *m_fonts, ps4::FontRasterizer::FontFace::Regular,
                                 row.value.c_str(), valueRightX, textBaseline,
                                 UiTheme::kTextR, UiTheme::kTextG, UiTheme::kTextB);
        }
    } else {
        // Disabled row: dimmed label and value.
        comp.drawText(ps4::FontRasterizer::FontFace::Regular, row.label.c_str(),
                      contentX, textBaseline,
                      UiTheme::kDisabledTextR, UiTheme::kDisabledTextG, UiTheme::kDisabledTextB);
        drawRightAlignedText(comp, *m_fonts, ps4::FontRasterizer::FontFace::Regular,
                             row.value.c_str(), valueRightX, textBaseline,
                             UiTheme::kDisabledTextR, UiTheme::kDisabledTextG, UiTheme::kDisabledTextB);
    }
}

} // namespace ui
