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

// === StreamExitHintRenderer.cpp ============================================
//
// OpenOrbis Moonlight client — CPU in-stream exit hint renderer.
//
// Implements the StreamExitHintRenderer: draws the short-lived in-stream exit
// hint overlay (a dark panel wrapping the single formatted exit line)
// into the shared CPU UiCompositor surface using only fillRect /
// drawImageSubRect / drawText. It consumes a plain StreamExitHintRenderState
// snapshot and owns the hint layout geometry and the retained CPU-decoded UI
// atlas.
//
// This translation unit contains no OpenOrbis SDK calls.
//
// OpenOrbis adaptation: the retained atlas is held as an owning ps4::CpuImage.
// The decoded CpuPngImage's buffer is adopted into the CpuImage member via
// adoptPng() (which transfers ownership of the malloc'd RGBA8 buffer and
// detaches it from the CpuPngImage so its destructor does not free it). The
// CpuImage does not own the buffer; the renderer frees it deterministically in
// shutdown(). This avoids the use-after-free that std::move(png.rgba) on a raw
// pointer previously caused.
// =============================================================================

#include "StreamExitHintRenderer.h"

#include "platform/ps4/FontRasterizer.h"
#include "platform/ps4/PngCpuDecode.h"
#include "UiTheme.h"
#include "UiRenderPrimitives.h"

#include <cstdio>    // printf, fflush
#include <cstdlib>   // free
#include <utility>   // std::move

namespace ui {

// ---------------------------------------------------------------------------
// Diagnostics helper
// ---------------------------------------------------------------------------

static void hintDiagPrint(const char* msg) {
    printf("%s\n", msg);
    fflush(stdout);
}

// ---------------------------------------------------------------------------
// OpenOrbis helper: adopt a decoded CpuPngImage buffer into a CpuImage.
// Transfers ownership of the malloc'd RGBA8 buffer and detaches it from the
// CpuPngImage so its destructor does not free it. The CpuImage does not own
// the buffer; the renderer frees it in shutdown().
// ---------------------------------------------------------------------------

static void adoptPng(ps4::CpuPngImage& png, ps4::CpuImage& img) {
    img.width = png.width;
    img.height = png.height;
    img.pitch = png.pitch;
    img.rgba = png.rgba;
    img.rgbaSize = png.rgbaSize;
    // Detach from the CpuPngImage so it does not free the buffer.
    png.rgba = nullptr;
    png.rgbaSize = 0;
    png.width = 0;
    png.height = 0;
    png.pitch = 0;
}

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

/// Framebuffer dimensions (fixed PS4 output).
static constexpr int kFramebufferWidth = 1920;
static constexpr int kFramebufferHeight = 1080;

/// Hint panel geometry. The panel wraps its single formatted line: the width
/// is measured at render time (clamped), the height fits one Regular text
/// line plus vertical padding. The panel is centered horizontally and sits
/// above the bottom legend area.
static constexpr int kPanelHPad = 48;
static constexpr int kPanelVPad = 28;
static constexpr int kPanelHeight = 104;   // one Regular line + 2 * kPanelVPad
static constexpr int kPanelMinWidth = 380;
static constexpr int kPanelMaxWidth = 1600;
static constexpr int kBottomInset = 120;

// ---------------------------------------------------------------------------
// Construction / Destruction
// ---------------------------------------------------------------------------

StreamExitHintRenderer::StreamExitHintRenderer() = default;

StreamExitHintRenderer::~StreamExitHintRenderer() {
    if (m_initialized) {
        shutdown();
    }
}

// ---------------------------------------------------------------------------
// Initialization / Shutdown
// ---------------------------------------------------------------------------

bool StreamExitHintRenderer::initialize(ps4::FontRasterizer* fonts) {
    if (m_initialized) {
        return true;
    }
    if (!fonts) {
        return false;
    }
    m_fonts = fonts;

    // Decode the retained CPU UI atlas once. Failure is non-fatal: the hint
    // falls back to textual button markers (no glyphs).
    {
        ps4::CpuPngImage atlasPng;
        if (ps4::decodePngToCpu("/app0/assets/images/ui_atlas.png", atlasPng)) {
            adoptPng(atlasPng, m_atlasImg);
        } else {
            hintDiagPrint("[hint] ui_atlas.png decode failed (hint uses textual markers)");
        }
    }

    m_initialized = true;
    return true;
}

void StreamExitHintRenderer::shutdown() {
    m_fonts = nullptr;
    if (m_atlasImg.rgba) {
        free(m_atlasImg.rgba);
    }
    m_atlasImg = ps4::CpuImage();
    m_initialized = false;
}

bool StreamExitHintRenderer::isInitialized() const {
    return m_initialized;
}

// ---------------------------------------------------------------------------
// Layout geometry
// ---------------------------------------------------------------------------

ps4::Rect StreamExitHintRenderer::bounds() const {
    // The drawn panel wraps its single text line (render measures the width
    // and clamps it). This returns the placement region every panel stays
    // inside: centered horizontally, above the bottom legend area.
    const int panelX = (kFramebufferWidth - kPanelMaxWidth) / 2;
    const int panelY = kFramebufferHeight - kBottomInset - kPanelHeight;
    return ps4::Rect{panelX, panelY, kPanelMaxWidth, kPanelHeight};
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

void StreamExitHintRenderer::render(const StreamExitHintRenderState& state,
                                    ps4::UiCompositor& comp) {
    if (!m_fonts) {
        return;
    }
    // The renderer draws only when the hint is visible. The caller (MoonlightApp)
    // invokes this only while the hint is active, so this is a defensive guard.
    if (!state.visible) {
        return;
    }

    // --- Measure the single formatted line. ---------------------------------
    float baselineY = 0.0f, lineHeight = 0.0f;
    m_fonts->getHorizontalLayout(ps4::FontRasterizer::FontFace::Regular,
                                 baselineY, lineHeight);
    const float textW = drawInlineGlyphText(comp, *m_fonts, m_atlasImg,
                                            ps4::FontRasterizer::FontFace::Regular,
                                            state.exitText, 0.0f, 0.0f, 0.0f,
                                            0, 0, 0, false);

    // --- Panel wraps the line: measured width (clamped), fixed height. ------
    int panelW = static_cast<int>(textW) + 2 * kPanelHPad;
    if (panelW < kPanelMinWidth) {
        panelW = kPanelMinWidth;
    }
    if (panelW > kPanelMaxWidth) {
        panelW = kPanelMaxWidth;
    }
    const int panelX = (kFramebufferWidth - panelW) / 2;
    const int panelY = kFramebufferHeight - kBottomInset - kPanelHeight;

    // --- Dark panel background (semi-transparent). --------------------------
    // The compositor surface is transparent; this fills only the panel region
    // with a dark translucent color so the decoded video shows through.
    comp.fillRect(panelX, panelY, panelW, kPanelHeight, 0, 0, 0,
                  UiTheme::kDimAlpha);

    // --- Draw the line, centered in the panel. ------------------------------
    const float leftX =
        panelX + (static_cast<float>(panelW) - textW) * 0.5f;
    const float topY =
        panelY + (static_cast<float>(kPanelHeight) - lineHeight) * 0.5f;
    drawInlineGlyphText(comp, *m_fonts, m_atlasImg,
                        ps4::FontRasterizer::FontFace::Regular,
                        state.exitText, leftX, topY + baselineY, 0.0f,
                        UiTheme::kTextR, UiTheme::kTextG, UiTheme::kTextB, true);
}

} // namespace ui
