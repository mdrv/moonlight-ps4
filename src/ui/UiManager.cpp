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

// === UiManager.cpp ===========================================================
//
// Moonlight client for PlayStation 4 — UI Manager / Basic UI Flow
//
// Implements the UiManager application-level UI component:
//   - Boot screen presentation state and timer.
//   - Host List screen fed by a read-only HostManager snapshot.
//   - Deterministic card grid navigation.
//   - HostId-based selection state ownership.
//   - User intent emission.
//   - Empty-list safety.
//   - CPU render snapshot generation for the dedicated renderers.
//
// This translation unit contains no OpenOrbis SDK calls, with one deliberate
// exception: sceKernelGetProcessTime (shortcut combo capture timing).
// Rendering is owned entirely by the dedicated CPU renderers, the
// UiCompositor, and the UiBlitter.
// ===============================================================================

#include "UiManager.h"

#include "UiStrings.h"
#include "StreamBitrateLut.h"   // ui::autoBitrateIndexFor / clampResolutionForCodec
#include "SettingsRenderer.h"   // ui::kSettingsTabCount / settingsTabFirstRow / settingsTabRowCount

#include <cstdio>    // printf, fflush, snprintf
#include <cstring>   // memset
#include <cstdlib>   // strtoul
#include <utility>   // std::move

#include <orbis/libkernel.h>   // sceKernelGetProcessTime

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

/// Boot screen duration (seconds). Presentation policy owned by UiManager.
static constexpr float kBootDurationSeconds = 2.0f;

/// Stream exit hint duration (milliseconds).
static constexpr uint64_t kStreamExitHintDurationMs = 3000;

/// Time (microseconds) an inline shortcut capture error lingers on its row.
static constexpr uint64_t kShortcutCaptureErrorLingerUs = 3000000;

/// Display names of the configurable shortcuts, indexed by ml::Shortcut
/// (used by shortcut capture errors and row rendering).
static const char* kShortcutActionNames[ml::kShortcutCount] = {
    "Exit", "Guide", "Stats", "Mouse"
};

// ---------------------------------------------------------------------------
// Diagnostics helper (minimal; consistent with the Application Shell)
// ---------------------------------------------------------------------------

static void uiDiagPrint(const char* msg) {
    printf("%s\n", msg);
    fflush(stdout);
}

// ---------------------------------------------------------------------------
// Add Host validation helpers
// ---------------------------------------------------------------------------

/// Validate a numeric IPv4 address (A.B.C.D, each octet 0..255).
static bool isValidIpv4(const std::string& text) {
    if (text.empty()) {
        return false;
    }

    int octets = 0;
    size_t i = 0;
    const size_t n = text.size();

    while (i < n) {
        // Parse one octet (1-3 decimal digits).
        int value = 0;
        int digits = 0;
        while (i < n && text[i] >= '0' && text[i] <= '9') {
            value = value * 10 + (text[i] - '0');
            ++i;
            ++digits;
            if (digits > 3) {
                return false;   // More than 3 digits in an octet.
            }
        }
        if (digits == 0) {
            return false;       // Expected a digit.
        }
        if (value > 255) {
            return false;       // Octet out of range.
        }
        ++octets;

        // After an octet, expect either a '.' (more octets) or end of string.
        if (i < n) {
            if (text[i] != '.') {
                return false;   // Unexpected character.
            }
            ++i;                // Consume the '.'.
            if (i >= n) {
                return false;   // Trailing dot.
            }
        }
    }

    return octets == 4;
}

/// Validate a decimal port (1..65535).
static bool isValidPort(const std::string& text, uint16_t& outPort) {
    if (text.empty()) {
        return false;
    }
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;       // Non-numeric character.
        }
    }
    unsigned long val = std::strtoul(text.c_str(), nullptr, 10);
    if (val < 1 || val > 65535) {
        return false;
    }
    outPort = static_cast<uint16_t>(val);
    return true;
}

/// Validate a hostname (RFC 1123 / standard FQDN or hostname label).
/// Also returns true if the text is a valid numeric IPv4.
static bool isValidHostname(const std::string& rawText) {
    if (rawText.empty() || rawText.size() > 253) {
        return false;
    }
    std::string text = rawText;
    if (text.size() > 1 && text.back() == '.') {
        text.pop_back();
    }
    if (isValidIpv4(text)) {
        return true;
    }
    bool lastLabelAllDigits = true;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('.', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        size_t len = end - start;
        if (len == 0 || len > 63) {
            return false;
        }
        if (text[start] == '-' || text[end - 1] == '-') {
            return false;
        }
        bool allDigits = true;
        for (size_t i = start; i < end; ++i) {
            char c = text[i];
            if (c < '0' || c > '9') {
                allDigits = false;
            }
            if (!((c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') ||
                  c == '-')) {
                return false;
            }
        }
        lastLabelAllDigits = allDigits;
        if (end == text.size()) {
            break;
        }
        start = end + 1;
    }
    // Per RFC 1123 / DNS rules, the final label (or single label) of a
    // non-IPv4 hostname must not be all-numeric (rejects e.g. "999.1.1.1").
    return !lastLabelAllDigits;
}

/// Validate the Add Host form.
static bool validateAddHost(const std::string& addressText,
                            const std::string& portText,
                            bool isHostnameMode,
                            std::string& error) {
    if (addressText.empty()) {
        error = isHostnameMode ? "Hostname cannot be empty" : "IP address cannot be empty";
        return false;
    }
    if (isHostnameMode) {
        if (!isValidHostname(addressText)) {
            error = "Invalid hostname";
            return false;
        }
    } else {
        if (!isValidIpv4(addressText)) {
            error = "Invalid IPv4 address";
            return false;
        }
    }
    uint16_t port = 0;
    if (!isValidPort(portText, port)) {
        error = "Port must be between 1 and 65535";
        return false;
    }
    error.clear();
    return true;
}

// ---------------------------------------------------------------------------
// Private implementation state
// ---------------------------------------------------------------------------

namespace ui {

/// Private implementation of UiManager. Holds all UI presentation state.
struct UiManager::Impl {
    // --- Lifecycle ----------------------------------------------------------
    bool initialized = false;

    // --- Screen state -------------------------------------------------------
    UiScreen screen = UiScreen::Boot;
    float    bootTimer = 0.0f;       ///< Elapsed Boot screen time (seconds).

    // --- Button assignment --------------------------------------------------
    bool crossIsAccept = true;
    uint8_t connectedControllersMask = 1;

    // --- Presentation style -------------------------------------------------
    ml::PresentationStyle presentationStyle = ml::PresentationStyle::PlayStation;

    // --- Quit-app dialog preference -----------------------------------------
    /// Whether the "Quit App" confirmation dialog is shown before quitting.
    /// When false, quitting proceeds immediately without a dialog.
    bool showQuitAppDialog = true;

    // --- Grid column counts (for navigation) --------------------------------
    int hostGridColumns = 1;
    int appGridColumns = 1;

    // --- Host List data (presentation snapshot) -----------------------------
    std::vector<ml::Host> hosts;     ///< Read-only presentation snapshot.

    // --- Host List selection ------------------------------------------------
    ml::HostId selectedHostId = 0;   ///< Stable selection (0 = none).
    int        selectedHostIndex = -1;  ///< Derived index into `hosts` (-1 = none).

    // --- Pending intent -----------------------------------------------------
    UiIntent pendingIntent;          ///< One-frame pending intent.
    /// Second intent slot: emitters that need two intents processed in order
    /// stage the second here (see pollIntent and the Settings "Check for
    /// Updates" path). Normally None.
    UiIntent followupIntent;

    // --- Pending UI sound intent -------------------------------------------
    UiSoundIntent pendingSoundIntent = UiSoundIntent::None;

    // --- Pairing screen data (presentation snapshot) ------------------------
    PairingViewState pairingView;    ///< Read-only presentation snapshot.

    // --- App List data (presentation snapshot) ------------------------------
    ApplicationListView appListView; ///< Read-only presentation snapshot.

    // --- App List launch-progress state -------------------------------------
    ApplicationLaunchViewState launchView; ///< Read-only presentation snapshot.

    // --- App List quit-progress state ---------------------------------------
    ApplicationQuitViewState quitView; ///< Read-only presentation snapshot.

    // --- Stream screen data (presentation snapshot) -------------------------
    StreamViewState streamView;  ///< Read-only presentation snapshot.

    // --- Stream presentation session state ----------------------------------
    bool streamSessionActive = false;
    float streamHintRemainingSeconds = 0.0f;
    bool streamStatsEnabledForSession = false;
    StreamStatisticsSnapshot streamStats;

    // --- Mouse emulation state overlay --------------------------------------
    /// Whether controller-assisted mouse emulation is currently enabled for
    /// the active stream session. Starts OFF and can be toggled in-stream.
    bool mouseEmulationEnabled = false;
    /// Remaining time (seconds) for the transient mouse emulation state
    /// overlay. > 0 while the overlay is active; 0 when it has expired.
    float mouseEmulationOverlayRemainingSeconds = 0.0f;
    /// Whether the active stream session currently reports a poor connection.
    bool streamConnectionPoor = false;

    // --- App List selection -------------------------------------------------
    ml::ApplicationId selectedAppId = 0;   ///< Stable selection (0 = none).
    int               selectedAppIndex = -1;  ///< Derived index into appListView.applications (-1 = none).

    // --- Settings overlay state ---------------------------------------------
    bool settingsOverlayOpen = false;   ///< Whether the Settings overlay is open.
    int  settingsSelectedRow = 0;       ///< Selected settings row (global id 0..24).
    int  settingsSelectedTab = 0;       ///< Active settings tab (0..kSettingsTabCount-1).
    SettingsViewState settingsView;     ///< Editable working copy.
    /// Whether a bitrate ImeDialog (numpad) entry is in progress for the
    /// Settings overlay. Mirrors addHostImeActive for the Settings context.
    bool settingsImeActive = false;
    /// Whether 4K output is available (current VideoOut resolution >1080p AND
    /// PS4 Pro build active). When false, the Resolution option cycles only
    /// 720p/1080p. Pushed from MoonlightApp via set4KAvailable().
    bool fourKAvailable = false;
    /// Whether HEVC/H.265 is available (PS4 Pro AND PS4 Pro build active).
    /// When false, the Codec option cycles only Auto/AVC and never offers
    /// HEVC. Pushed from MoonlightApp via setHevcAvailable().
    bool hevcAvailable = false;

    // --- Shortcut combo capture (Settings overlay) --------------------------
    // MoonlightApp feeds the combined held-button mask of all pads per frame
    // (InputManager::currentButtons); the ShortcutCapture state machine
    // validates and commits, and UiManager renders progress. The manager
    // never touches the pad itself.
    ml::ShortcutCapture capture;          ///< Capture state machine.
    int  shortcutCaptureAction = -1;      ///< ml::Shortcut index being captured.
    bool shortcutCaptureErrorValid = false;
    char shortcutCaptureError[64] = {0};  ///< Shown inline in the row value.
    /// Error lingers after capture ends; shortcutCaptureAction stays set to
    /// the captured action so the message renders on that action's row.
    uint64_t shortcutCaptureErrorUntilUs = 0;

    // --- Saved shortcut configuration ---------------------------------------
    /// Copy of the persisted shortcut combos (setShortcuts). The Help screen
    /// and the in-stream exit hint render from this so they always show the
    /// saved combos, independent of the Settings overlay's working copy.
    ml::ShortcutConfig shortcuts;

    // --- Help screen state --------------------------------------------------
    /// Whether the Help screen is currently open.
    bool helpOpen = false;
    /// The screen to return to when Help closes (the screen Help was opened
    /// from). Only HostList / AppList are valid return screens.
    UiScreen helpReturnScreen = UiScreen::HostList;

    // --- Delete-host confirmation dialog state ------------------------------
    bool        deleteConfirmOpen = false;
    bool        deleteConfirmYes = false;
    ml::HostId  deleteConfirmHostId = 0;
    std::string deleteConfirmHostName;

    // --- Reset Moonlight confirmation dialog state --------------------------
    bool        resetConfirmOpen = false;
    bool        resetConfirmYes = false;

    // --- Auto-update dialog state -------------------------------------------
    bool        updateAvailableOpen = false;
    bool        updateProgressOpen = false;
    bool        updateResultOpen = false;
    bool        updateYesSelected = true;
    std::string updateTitle;
    std::string updateMessage;
    std::string updateMessage2;
    float       updateProgress = 0.0f;
    std::string updateProgressText;

    // --- Add Host overlay state ---------------------------------------------
    enum class AddHostField : uint8_t {
        EntryType,
        Address,
        Port,
        Cancel,
        Add
    };
    bool        addHostOpen = false;
    bool        addHostIsHostname = false;
    AddHostField addHostSelected = AddHostField::Address;
    std::string addHostIpText;
    std::string addHostPortText;
    std::string addHostValidationError;
    bool        addHostImeActive = false;
    /// The console's own IPv4 address, used to prepopulate the IP field when
    /// the Add Host overlay is opened. Empty = no prepopulation.
    std::string localIpAddress;

    // --- Add Host status modal state ----------------------------------------
    enum class AddHostStatus : uint8_t {
        Checking,
        FoundNew,
        FoundExisting,
        NotFound
    };
    bool        addHostStatusOpen = false;
    AddHostStatus addHostStatus = AddHostStatus::Checking;
    std::string addHostStatusIp;
    uint16_t    addHostStatusPort = 0;

    // --- Quit-app confirmation dialog state ---------------------------------
    bool        quitConfirmOpen = false;
    bool        quitConfirmYes = false;
    ml::HostId  quitConfirmHostId = 0;
    ml::ApplicationId quitConfirmAppId = 0;        ///< App to quit.
    ml::ApplicationId quitConfirmLaunchAppId = 0;  ///< App to launch after quit (0 = quit only).
    std::string quitConfirmMessage;

    /// Returns true while the current screen is one of the stream presentation
    /// screens.
    bool isStreamScreen() const;

    /// Recompute the working-copy bitrate from the current codec / resolution
    /// / frame-rate selection so the auto-selected bitrate guarantees correct
    /// decoder level selection for the chosen stream specs. The user may still
    /// change the bitrate manually afterwards. No-op when the Settings working
    /// copy is not in use.
    void applyAutoBitrate();

    /// Clamp the working-copy resolution to a codec-valid value. When the codec
    /// resolves to HEVC, 720p is not a valid resolution (no HEVC 720p preset),
    /// so it is forced to 1080p. No-op otherwise.
    void clampResolutionForCodec();

    /// Apply one cycle step to the Settings row at `rowIndex` in the given
    /// `direction` (+1 = forward/up, -1 = backward/down). Multi-option rows
    /// (Resolution, Bitrate, Codec) roll over in both directions; two-option
    /// rows are simple toggles (direction is irrelevant). Used by both the
    /// Left/Right input and the Accept input (which always steps forward).
    void cycleSettingsRow(int rowIndex, int direction);

    /// Begin shortcut combo capture (Settings overlay) for the given
    /// ml::Shortcut index (0..ml::kShortcutCount-1). Re-entering while
    /// already capturing restarts the capture for the new action.
    void beginShortcutCapture(int action);

    /// Feed the combined ORBIS_PAD_BUTTON_* mask currently held across all
    /// pads (any frame while capture is active). See
    /// UiManager::updateShortcutCapture for the commit / error /
    /// idle-cancel semantics.
    void updateShortcutCapture(uint32_t heldButtons);

    /// Reset any shortcut combo capture state (fresh Settings open).
    void resetShortcutCapture();
};

// ---------------------------------------------------------------------------
// Construction / Destruction
// ---------------------------------------------------------------------------

UiManager::UiManager()
    : m_impl(new Impl())
{
}

UiManager::~UiManager() {
    if (m_impl) {
        shutdown();
        delete m_impl;
        m_impl = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Initialization
// ---------------------------------------------------------------------------

UiResult UiManager::initialize() {
    if (m_impl->initialized) {
        return UiResult(UiResultCategory::AlreadyInitialized);
    }

    uiDiagPrint("[ui] initialization start");

    // Initialize presentation state.
    m_impl->screen = UiScreen::Boot;
    m_impl->bootTimer = 0.0f;
    m_impl->hosts.clear();
    m_impl->selectedHostId = 0;
    m_impl->selectedHostIndex = -1;
    m_impl->appListView = ApplicationListView();
    m_impl->launchView = ApplicationLaunchViewState();
    m_impl->quitView = ApplicationQuitViewState();
    m_impl->streamView = StreamViewState();
    m_impl->streamSessionActive = false;
    m_impl->streamHintRemainingSeconds = 0.0f;
    m_impl->streamStatsEnabledForSession = false;
    m_impl->mouseEmulationEnabled = false;
    m_impl->mouseEmulationOverlayRemainingSeconds = 0.0f;
    m_impl->streamConnectionPoor = false;
    m_impl->selectedAppId = 0;
    m_impl->selectedAppIndex = -1;
    m_impl->pendingIntent = UiIntent();
    m_impl->pendingSoundIntent = UiSoundIntent::None;
    m_impl->addHostOpen = false;
    m_impl->addHostIsHostname = false;
    m_impl->addHostImeActive = false;
    m_impl->addHostSelected = Impl::AddHostField::Address;
    m_impl->addHostIpText.clear();
    m_impl->addHostPortText.clear();
    m_impl->addHostValidationError.clear();
    m_impl->helpOpen = false;
    m_impl->helpReturnScreen = UiScreen::HostList;
    m_impl->resetConfirmOpen = false;
    m_impl->resetConfirmYes = false;

    m_impl->initialized = true;
    uiDiagPrint("[ui] initialization success");
    return UiResult();
}

// ---------------------------------------------------------------------------
// Shutdown
// ---------------------------------------------------------------------------

void UiManager::shutdown() {
    if (!m_impl) {
        return;
    }

    m_impl->screen = UiScreen::Boot;
    m_impl->bootTimer = 0.0f;
    m_impl->hosts.clear();
    m_impl->selectedHostId = 0;
    m_impl->selectedHostIndex = -1;
    m_impl->appListView = ApplicationListView();
    m_impl->launchView = ApplicationLaunchViewState();
    m_impl->quitView = ApplicationQuitViewState();
    m_impl->streamView = StreamViewState();
    m_impl->streamSessionActive = false;
    m_impl->streamHintRemainingSeconds = 0.0f;
    m_impl->streamStatsEnabledForSession = false;
    m_impl->mouseEmulationEnabled = false;
    m_impl->mouseEmulationOverlayRemainingSeconds = 0.0f;
    m_impl->streamConnectionPoor = false;
    m_impl->selectedAppId = 0;
    m_impl->selectedAppIndex = -1;
    m_impl->pendingIntent = UiIntent();
    m_impl->pendingSoundIntent = UiSoundIntent::None;
    m_impl->addHostOpen = false;
    m_impl->addHostIsHostname = false;
    m_impl->addHostImeActive = false;
    m_impl->addHostSelected = Impl::AddHostField::Address;
    m_impl->addHostIpText.clear();
    m_impl->addHostPortText.clear();
    m_impl->addHostValidationError.clear();
    m_impl->helpOpen = false;
    m_impl->helpReturnScreen = UiScreen::HostList;
    m_impl->resetConfirmOpen = false;
    m_impl->resetConfirmYes = false;
    m_impl->initialized = false;
}

// ---------------------------------------------------------------------------
// State query
// ---------------------------------------------------------------------------

bool UiManager::isInitialized() const {
    return m_impl && m_impl->initialized;
}

// ---------------------------------------------------------------------------
// Host data
// ---------------------------------------------------------------------------

void UiManager::setHosts(const std::vector<ml::Host>& hosts) {
    if (!m_impl) {
        return;
    }

    // Copy the read-only presentation snapshot.
    m_impl->hosts = hosts;

    // Recompute the derived selection index from the stable selectedHostId.
    m_impl->selectedHostIndex = -1;
    for (size_t i = 0; i < m_impl->hosts.size(); ++i) {
        if (m_impl->hosts[i].id == m_impl->selectedHostId) {
            m_impl->selectedHostIndex = static_cast<int>(i);
            break;
        }
    }

    // If there is no current selection and hosts exist, select the first.
    if (m_impl->selectedHostId == 0 && !m_impl->hosts.empty()) {
        m_impl->selectedHostId = m_impl->hosts[0].id;
        m_impl->selectedHostIndex = 0;
    }

    // Defensive guard: do NOT change the screen while the Help screen is open.
    // Host status changes / new-host discovery call setHosts() while Help is
    // open; the host data is still updated above so it is ready when Help
    // closes and the Host List is re-entered. setHosts() currently performs no
    // screen transition, but this guard protects against future changes that
    // might add one (mirroring the setApplicationListView() guard).
    if (m_impl->helpOpen) {
        return;
    }
}

// ---------------------------------------------------------------------------
// Pairing view data
// ---------------------------------------------------------------------------

void UiManager::setPairingView(const PairingViewState& view) {
    if (!m_impl) {
        return;
    }
    // Preserve the existing PIN if the incoming view does not carry one.
    PairingViewState merged = view;
    if (merged.pin.empty()) {
        merged.pin = m_impl->pairingView.pin;
    }
    m_impl->pairingView = merged;

    switch (merged.state) {
    case PairingPresentationState::Cancelled:
        m_impl->screen = UiScreen::HostList;
        break;
    case PairingPresentationState::Failed:
    case PairingPresentationState::Succeeded:
    default:
        m_impl->screen = UiScreen::Pairing;
        break;
    }
}

// ---------------------------------------------------------------------------
// App List view data
// ---------------------------------------------------------------------------

void UiManager::setApplicationListView(const ApplicationListView& view) {
    if (!m_impl) {
        return;
    }

    m_impl->appListView = view;

    // Recompute the derived selection index from the stable selectedAppId.
    m_impl->selectedAppIndex = -1;
    for (size_t i = 0; i < m_impl->appListView.applications.size(); ++i) {
        if (m_impl->appListView.applications[i].id == m_impl->selectedAppId) {
            m_impl->selectedAppIndex = static_cast<int>(i);
            break;
        }
    }

    // If there is no current selection and apps exist, select the first.
    if (m_impl->selectedAppId == 0 && !m_impl->appListView.applications.empty()) {
        m_impl->selectedAppId = m_impl->appListView.applications[0].id;
        m_impl->selectedAppIndex = 0;
    }

    // Do NOT change the screen while a stream presentation screen is active.
    // During streaming, serverinfo updates for the App List host call
    // refreshAppListView() → setApplicationListView(), which would otherwise
    // reset the screen to AppList and prematurely dismiss the exit hint /
    // statistics overlay. The App List data is still updated so it is ready
    // when the stream ends and the App List is re-entered.
    if (m_impl->isStreamScreen()) {
        return;
    }

    // Do NOT change the screen while the Help screen is open. The App List
    // serverinfo polling cadence (~1 s) calls refreshAppListView() →
    // setApplicationListView() while Help is open; without this guard the
    // screen would be reset to AppList, prematurely dismissing Help. The App
    // List data is still updated so it is ready when Help closes and the App
    // List is re-entered.
    if (m_impl->helpOpen) {
        return;
    }

    switch (view.state) {
    case ml::ApplicationCatalogState::Loading:
        m_impl->launchView = ApplicationLaunchViewState();
        m_impl->screen = UiScreen::AppList;
        break;
    case ml::ApplicationCatalogState::Ready:
    case ml::ApplicationCatalogState::Failed:
        m_impl->screen = UiScreen::AppList;
        break;
    case ml::ApplicationCatalogState::Idle:
    default:
        m_impl->launchView = ApplicationLaunchViewState();
        m_impl->screen = UiScreen::HostList;
        break;
    }
}

// ---------------------------------------------------------------------------
// App List launch-progress view data
// ---------------------------------------------------------------------------

void UiManager::setApplicationLaunchView(const ApplicationLaunchViewState& view) {
    if (!m_impl) {
        return;
    }
    m_impl->launchView = view;
}

// ---------------------------------------------------------------------------
// App List quit-progress view data
// ---------------------------------------------------------------------------

void UiManager::setApplicationQuitView(const ApplicationQuitViewState& view) {
    if (!m_impl) {
        return;
    }
    m_impl->quitView = view;
}

// ---------------------------------------------------------------------------
// Stream view data
// ---------------------------------------------------------------------------

void UiManager::setStreamView(const StreamViewState& view) {
    if (!m_impl) {
        return;
    }
    m_impl->streamView = view;

    switch (view.state) {
    case StreamPresentationState::Connecting:
    case StreamPresentationState::Streaming:
        break;
    case StreamPresentationState::Stopping:
    case StreamPresentationState::Failed:
        m_impl->screen = UiScreen::AppList;
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Stream presentation session state
// ---------------------------------------------------------------------------

void UiManager::beginStreamSession(uint64_t nowMs, bool statsEnabledForSession) {
    if (!m_impl) {
        return;
    }
    m_impl->streamSessionActive = true;
    // The exit hint countdown is NOT started here. It is armed by
    // startStreamHintTimer() once the first decoded video frame is presented,
    // so the hint's 3-second timer begins only when the hint is actually
    // visible over video (not during the pre-first-frame window when no frame
    // is rendered underneath it).
    m_impl->streamHintRemainingSeconds = 0.0f;
    m_impl->streamStatsEnabledForSession = statsEnabledForSession;
    // Mouse emulation always starts OFF for a new stream session; the
    // transient state overlay is not active until the user toggles it.
    m_impl->mouseEmulationEnabled = false;
    m_impl->mouseEmulationOverlayRemainingSeconds = 0.0f;
    m_impl->streamConnectionPoor = false;
    m_impl->screen = UiScreen::StreamExitHint;
}

void UiManager::toggleStreamStatistics() {
    if (!m_impl || !m_impl->initialized || !m_impl->streamSessionActive) {
        return;
    }
    m_impl->screen = (m_impl->screen == UiScreen::StreamStatistics)
                         ? UiScreen::StreamEmpty
                         : UiScreen::StreamStatistics;
}

bool UiManager::streamStatisticsVisible() const {
    return m_impl && m_impl->initialized && m_impl->streamSessionActive &&
           m_impl->screen == UiScreen::StreamStatistics;
}

void UiManager::startStreamHintTimer() {
    if (!m_impl) {
        return;
    }
    // Start the countdown only if the exit hint screen is still active and
    // the timer has not already been started. Idempotent: repeated calls (or
    // a call after the hint has already begun counting) do not reset it.
    if (m_impl->screen == UiScreen::StreamExitHint &&
        m_impl->streamHintRemainingSeconds <= 0.0f) {
        m_impl->streamHintRemainingSeconds =
            static_cast<float>(kStreamExitHintDurationMs) / 1000.0f;
    }
}

void UiManager::endStreamSession() {
    if (!m_impl) {
        return;
    }
    m_impl->streamSessionActive = false;
    m_impl->streamHintRemainingSeconds = 0.0f;
    m_impl->streamStatsEnabledForSession = false;
    m_impl->mouseEmulationEnabled = false;
    m_impl->mouseEmulationOverlayRemainingSeconds = 0.0f;
    m_impl->streamConnectionPoor = false;
    m_impl->screen = UiScreen::AppList;
}

// ---------------------------------------------------------------------------
// Mouse emulation state overlay
// ---------------------------------------------------------------------------

void UiManager::setMouseEmulationState(bool enabled) {
    if (!m_impl) {
        return;
    }
    m_impl->mouseEmulationEnabled = enabled;
    // (Re)start the transient overlay timer using the same duration as the
    // stream exit hint.
    m_impl->mouseEmulationOverlayRemainingSeconds =
        static_cast<float>(kStreamExitHintDurationMs) / 1000.0f;
}

bool UiManager::isMouseEmulationOverlayActive() const {
    return m_impl && (m_impl->mouseEmulationOverlayRemainingSeconds > 0.0f ||
                      m_impl->streamConnectionPoor);
}

bool UiManager::mouseEmulationEnabled() const {
    return m_impl && m_impl->mouseEmulationEnabled;
}

void UiManager::setStreamConnectionPoor(bool poor) {
    if (m_impl) {
        m_impl->streamConnectionPoor = poor;
    }
}

// ---------------------------------------------------------------------------
// Settings view data
// ---------------------------------------------------------------------------

void UiManager::setSettingsView(const SettingsViewState& view) {
    if (!m_impl) {
        return;
    }
    m_impl->settingsView = view;
}

void UiManager::setShortcuts(const ml::ShortcutConfig& shortcuts) {
    if (m_impl) {
        m_impl->shortcuts = shortcuts;
    }
}

bool UiManager::isSettingsOpen() const {
    return m_impl && m_impl->settingsOverlayOpen;
}

bool UiManager::isHelpOpen() const {
    return m_impl && m_impl->helpOpen;
}

void UiManager::closeHelp() {
    if (!m_impl || !m_impl->helpOpen) {
        return;
    }
    m_impl->helpOpen = false;
    m_impl->screen = m_impl->helpReturnScreen;
    m_impl->resetConfirmOpen = false;
    m_impl->resetConfirmYes = false;
}

SettingsViewState UiManager::settingsViewSnapshot() const {
    if (m_impl) {
        return m_impl->settingsView;
    }
    return SettingsViewState();
}

bool UiManager::isDeleteConfirmOpen() const {
    return m_impl && m_impl->deleteConfirmOpen;
}

bool UiManager::isResetConfirmOpen() const {
    return m_impl && m_impl->resetConfirmOpen;
}

void UiManager::openResetConfirm() {
    if (!m_impl) {
        return;
    }
    m_impl->resetConfirmOpen = true;
    m_impl->resetConfirmYes = false;   // Default to No.
}

bool UiManager::isUpdateModalOpen() const {
    return m_impl && (m_impl->updateAvailableOpen ||
                      m_impl->updateProgressOpen ||
                      m_impl->updateResultOpen);
}

void UiManager::showUpdateAvailableModal(const std::string& latestVersion, uint64_t pkgSize) {
    if (!m_impl) return;
    m_impl->updateAvailableOpen = true;
    m_impl->updateProgressOpen = false;
    m_impl->updateResultOpen = false;
    m_impl->updateYesSelected = true;
    m_impl->updateTitle = UiStrings::kUpdateAvailableTitle;
    char msg[256];
    char msg2[256];
    snprintf(msg, sizeof(msg), "A new version (%s) of Moonlight MP is available.", latestVersion.c_str());
    if (pkgSize > 0) {
        float mb = static_cast<float>(pkgSize) / (1024.0f * 1024.0f);
        snprintf(msg2, sizeof(msg2), "Current: v%s  |  Download size: %.1f MB", UiStrings::kVersionNumber, mb);
    } else {
        snprintf(msg2, sizeof(msg2), "Current: v%s", UiStrings::kVersionNumber);
    }
    m_impl->updateMessage = msg;
    m_impl->updateMessage2 = msg2;
}

void UiManager::showUpdateProgressModal(const std::string& pkgName, float progress, const std::string& progressText) {
    if (!m_impl) return;
    m_impl->updateAvailableOpen = false;
    m_impl->updateProgressOpen = true;
    m_impl->updateResultOpen = false;
    m_impl->updateTitle = UiStrings::kUpdateDownloadingTitle;
    m_impl->updateMessage = pkgName;
    m_impl->updateProgress = progress;
    m_impl->updateProgressText = progressText;
}

void UiManager::updateDownloadProgress(float progress, const std::string& progressText) {
    if (!m_impl) return;
    m_impl->updateProgress = progress;
    m_impl->updateProgressText = progressText;
}

void UiManager::showUpdateResultModal(const std::string& title, const std::string& message) {
    if (!m_impl) return;
    m_impl->updateAvailableOpen = false;
    m_impl->updateProgressOpen = false;
    m_impl->updateResultOpen = true;
    m_impl->updateTitle = title;
    m_impl->updateMessage = message;
}

void UiManager::closeUpdateModal() {
    if (!m_impl) return;
    m_impl->updateAvailableOpen = false;
    m_impl->updateProgressOpen = false;
    m_impl->updateResultOpen = false;
}

void UiManager::setButtonAssignment(bool crossIsAccept) {
    if (m_impl) {
        m_impl->crossIsAccept = crossIsAccept;
    }
}

void UiManager::setConnectedControllers(uint8_t mask) {
    if (m_impl) {
        m_impl->connectedControllersMask = mask;
    }
}

void UiManager::setLocalIpAddress(const std::string& ip) {
    if (m_impl) {
        m_impl->localIpAddress = ip;
    }
}

void UiManager::setPresentationStyle(ml::PresentationStyle style) {
    if (m_impl) {
        m_impl->presentationStyle = style;
    }
}

ml::PresentationStyle UiManager::presentationStyle() const {
    if (m_impl) {
        return m_impl->presentationStyle;
    }
    return ml::PresentationStyle::PlayStation;
}

void UiManager::setShowQuitAppDialog(bool show) {
    if (m_impl) {
        m_impl->showQuitAppDialog = show;
    }
}

void UiManager::set4KAvailable(bool available) {
    if (!m_impl) {
        return;
    }
    m_impl->fourKAvailable = available;
    // If 4K is no longer available and the working copy is set to 4K, clamp it
    // back to 1080p so the Settings overlay never shows an unavailable value.
    if (!available && m_impl->settingsView.resolutionIndex == 2) {
        m_impl->settingsView.resolutionIndex = 1;
    }
}

void UiManager::setHevcAvailable(bool available) {
    if (!m_impl) {
        return;
    }
    m_impl->hevcAvailable = available;
    // If HEVC is no longer available and the working copy is set to HEVC,
    // clamp it back to Auto so the Settings overlay never shows an
    // unavailable value.
    if (!available && m_impl->settingsView.codecIndex == 2) {
        m_impl->settingsView.codecIndex = 0;
    }
}

void UiManager::setGridColumns(int hostColumns, int appColumns) {
    if (!m_impl) {
        return;
    }
    if (hostColumns < 1) {
        hostColumns = 1;
    }
    if (appColumns < 1) {
        appColumns = 1;
    }
    m_impl->hostGridColumns = hostColumns;
    m_impl->appGridColumns = appColumns;
}

ui::UiScreen UiManager::currentScreen() const {
    if (m_impl) {
        return m_impl->screen;
    }
    return ui::UiScreen::Boot;
}

// ---------------------------------------------------------------------------
// Boot render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildBootRenderState(BootRenderState& out) const {
    if (!m_impl || !m_impl->initialized || m_impl->screen != UiScreen::Boot) {
        return false;
    }

    BootRenderState state;
    state.elapsedSeconds = m_impl->bootTimer;
    state.title = "Moonlight for PS4";
    state.subtitle.clear();

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// Pairing render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildPairingRenderState(PairingRenderState& out) const {
    if (!m_impl || !m_impl->initialized || m_impl->screen != UiScreen::Pairing) {
        return false;
    }

    PairingRenderState state;
    switch (m_impl->pairingView.state) {
    case PairingPresentationState::Preparing:    state.state = PairingRenderState::State::Preparing; break;
    case PairingPresentationState::WaitingForUser: state.state = PairingRenderState::State::WaitingForPin; break;
    case PairingPresentationState::Pairing:      state.state = PairingRenderState::State::Pairing; break;
    case PairingPresentationState::Saving:       state.state = PairingRenderState::State::Saving; break;
    case PairingPresentationState::Confirming:   state.state = PairingRenderState::State::Confirming; break;
    case PairingPresentationState::Succeeded:    state.state = PairingRenderState::State::Succeeded; break;
    case PairingPresentationState::Failed:       state.state = PairingRenderState::State::Failed; break;
    case PairingPresentationState::Cancelled:    state.state = PairingRenderState::State::Cancelled; break;
    default:                                     state.state = PairingRenderState::State::Preparing; break;
    }
    state.hostName = m_impl->pairingView.hostName;
    state.pin = m_impl->pairingView.pin;
    state.message = m_impl->pairingView.statusText;
    state.crossIsAccept = m_impl->crossIsAccept;

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// Help render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildHelpRenderState(HelpRenderState& out) const {
    if (!m_impl || !m_impl->initialized || !m_impl->helpOpen) {
        return false;
    }

    HelpRenderState state;
    state.crossIsAccept = m_impl->crossIsAccept;

    // Dynamic lines render the saved shortcut combos (Shortcuts tab), not
    // the Settings overlay's editable working copy. A disabled shortcut
    // renders "Off (set in Settings)" instead of a combo.
    const ml::ShortcutConfig& sc = m_impl->shortcuts;
    auto formatComboLine = [](char* out, int cap, const char* prefix,
                              uint32_t mask, const char* suffix) {
        if (mask == 0) {
            snprintf(out, cap, "%sOff (set in Settings)", prefix);
            return;
        }
        char combo[128];   // 16 buttons = 110 display chars + NUL
        ml::formatShortcutMask(mask, combo, static_cast<int>(sizeof(combo)));
        snprintf(out, cap, "%s%s%s", prefix, combo, suffix);
    };
    formatComboLine(state.exitStreamLine, sizeof(state.exitStreamLine),
                    "Exit Stream: Hold ", sc.exitMask, " for 1 second");
    formatComboLine(state.guidePressLine, sizeof(state.guidePressLine),
                    "Host Guide / Steam Overlay: Press ", sc.guideMask, "");
    formatComboLine(state.guideHoldLine, sizeof(state.guideHoldLine),
                    "Host Guide: ", sc.guideMask,
                    "; Hold mode and 2-finger touchpad click (Settings)");
    formatComboLine(state.statsLine, sizeof(state.statsLine),
                    "Stats Overlay: Press ", sc.statsMask, "");
    formatComboLine(state.mouseLine, sizeof(state.mouseLine),
                    "Toggle Mouse Mode: Press ", sc.mouseMask, "");

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// Stream Exit Hint render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildStreamExitHintRenderState(StreamExitHintRenderState& out) const {
    if (!m_impl || !m_impl->initialized ||
        m_impl->screen != UiScreen::StreamExitHint) {
        return false;
    }

    StreamExitHintRenderState state;
    state.visible = true;
    state.crossIsAccept = m_impl->crossIsAccept;

    // One line rendered from the saved exit combo (setShortcuts), not the
    // Settings overlay's editable working copy.
    char combo[128];   // 16 buttons = 110 display chars + NUL
    ml::formatShortcutMask(m_impl->shortcuts.exitMask, combo,
                           static_cast<int>(sizeof(combo)));
    snprintf(state.exitText, sizeof(state.exitText), "Exit: %s (hold 1 s)",
             combo);

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// Stream Statistics render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildStreamStatisticsRenderState(StreamStatisticsRenderState& out) const {
    if (!m_impl || !m_impl->initialized ||
        m_impl->screen != UiScreen::StreamStatistics) {
        return false;
    }

    StreamStatisticsRenderState state;
    state.visible = true;

    const StreamStatisticsSnapshot& s = m_impl->streamStats;

    char buf[64];

    if (s.width > 0 && s.height > 0) {
        snprintf(buf, sizeof(buf), "%dx%d", s.width, s.height);
        state.resolution = buf;
    }
    if (s.fps > 0.0f) {
        snprintf(buf, sizeof(buf), "%.1f", s.fps);
        state.fps = buf;
    }
    if (s.bitrateMbps > 0.0f) {
        snprintf(buf, sizeof(buf), "%.1f Mbps", s.bitrateMbps);
        state.bitrate = buf;
    }
    // Codec display string (already formatted by MoonlightApp).
    state.codec = s.codec;
    if (s.decodeMs > 0.0f) {
        snprintf(buf, sizeof(buf), "%.1f ms", s.decodeMs);
        state.decodeTime = buf;
    }
    if (s.rttMs > 0.0f) {
        snprintf(buf, sizeof(buf), "%.1f ms", s.rttMs);
        state.networkLatency = buf;
    }
    if (s.jitterMs > 0.0f) {
        snprintf(buf, sizeof(buf), "%.1f ms", s.jitterMs);
        state.jitter = buf;
    }
    if (s.frameDecodeMs > 0.0f) {
        snprintf(buf, sizeof(buf), "%.1f ms", s.frameDecodeMs);
        state.frameDecodeTime = buf;
    }
    if (s.framePresentMs > 0.0f) {
        snprintf(buf, sizeof(buf), "%.1f ms", s.framePresentMs);
        state.framePresentTime = buf;
    }
    if (s.frameTotalMs > 0.0f) {
        snprintf(buf, sizeof(buf), "%.1f ms", s.frameTotalMs);
        state.frameTotalTime = buf;
    if (s.batteryValid) {
        snprintf(buf, sizeof(buf),
                 s.batteryCharging ? "Charging (%d%%)" : "%d%%",
                 s.batteryPercent);
        state.battery = buf;
    }
    }

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// Mouse Emulation state overlay render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildMouseEmulationRenderState(MouseEmulationRenderState& out) const {
    if (!m_impl || !m_impl->initialized) {
        return false;
    }

    MouseEmulationRenderState state;
    state.visible = m_impl->mouseEmulationOverlayRemainingSeconds > 0.0f;
    state.enabled = m_impl->mouseEmulationEnabled;
    state.poorConnection = m_impl->streamConnectionPoor;

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// Host List render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildHostListRenderState(HostListRenderState& out) const {
    if (!m_impl || !m_impl->initialized || m_impl->screen != UiScreen::HostList) {
        return false;
    }

    HostListRenderState state;
    state.selectedIndex = m_impl->selectedHostIndex;
    state.crossIsAccept = m_impl->crossIsAccept;
    state.connectedControllersMask = m_impl->connectedControllersMask;

    state.cards.reserve(m_impl->hosts.size());
    for (size_t i = 0; i < m_impl->hosts.size(); ++i) {
        const ml::Host& host = m_impl->hosts[i];
        HostListCardRenderData card;
        card.id = host.id;
        card.displayName = host.displayName;
        card.availability = host.availability;
        card.pairingState = host.pairingState;
        // App Running indicator: shown only while the host is positively
        // reachable (Online / Manually Added) and reports a running app.
        card.appRunning =
            (host.currentGame != 0) &&
            (host.availability == ml::HostAvailability::Online ||
             host.availability == ml::HostAvailability::ManuallyAdded);
        card.selected = (static_cast<int>(i) == m_impl->selectedHostIndex);
        state.cards.push_back(std::move(card));
    }

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// Host List Grid render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildHostGridRenderState(HostGridRenderState& out) const {
    if (!m_impl || !m_impl->initialized || m_impl->screen != UiScreen::HostList) {
        return false;
    }

    HostGridRenderState state;
    state.selectedIndex = m_impl->selectedHostIndex;
    state.crossIsAccept = m_impl->crossIsAccept;
    state.connectedControllersMask = m_impl->connectedControllersMask;

    state.hosts.reserve(m_impl->hosts.size());
    for (size_t i = 0; i < m_impl->hosts.size(); ++i) {
        const ml::Host& host = m_impl->hosts[i];
        HostGridCardRenderState card;
        card.name = host.displayName;
        card.paired = (host.pairingState == ml::HostPairingState::Paired);
        switch (host.availability) {
        case ml::HostAvailability::Online:        card.availability = HostGridAvailability::Online;        break;
        case ml::HostAvailability::Stale:         card.availability = HostGridAvailability::Stale;         break;
        case ml::HostAvailability::ManuallyAdded: card.availability = HostGridAvailability::ManuallyAdded; break;
        case ml::HostAvailability::Offline:
        default:                                  card.availability = HostGridAvailability::Offline;       break;
        }
        card.appRunning =
            (host.currentGame != 0) &&
            (host.availability == ml::HostAvailability::Online ||
             host.availability == ml::HostAvailability::ManuallyAdded);
        card.selected = (static_cast<int>(i) == m_impl->selectedHostIndex);
        state.hosts.push_back(std::move(card));
    }

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// App List render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildAppListRenderState(AppListRenderState& out) const {
    if (!m_impl || !m_impl->initialized || m_impl->screen != UiScreen::AppList) {
        return false;
    }

    AppListRenderState state;
    state.selectedIndex = m_impl->selectedAppIndex;
    state.hostName = m_impl->appListView.hostName;
    state.crossIsAccept = m_impl->crossIsAccept;
    state.connectedControllersMask = m_impl->connectedControllersMask;

    state.cards.reserve(m_impl->appListView.applications.size());
    for (size_t i = 0; i < m_impl->appListView.applications.size(); ++i) {
        const ml::ApplicationInfo& app = m_impl->appListView.applications[i];
        AppListCardRenderData card;
        card.id = app.id;
        card.title = app.name;
        card.running = app.running;
        card.connecting = app.connecting;
        card.waitingToLaunch = app.waitingToLaunch;
        card.quitting =
            m_impl->quitView.active && m_impl->quitView.applicationId == app.id;
        if (card.quitting) {
            card.quitStatusText = m_impl->quitView.statusText;
        } else if (m_impl->launchView.applicationId == app.id &&
                   !m_impl->launchView.statusText.empty() &&
                   (m_impl->launchView.state == LaunchPresentationState::Failed ||
                    m_impl->launchView.statusText.compare(0, 12, "Reconnecting") == 0)) {
            card.quitStatusText = m_impl->launchView.statusText;
        }
        card.selected = (static_cast<int>(i) == m_impl->selectedAppIndex);
        state.cards.push_back(std::move(card));
    }

    out = std::move(state);
    return true;
}

// ---------------------------------------------------------------------------
// App List Grid render snapshot
// ---------------------------------------------------------------------------

bool UiManager::buildAppGridRenderState(AppGridRenderState& out) const {
    if (!m_impl || !m_impl->initialized || m_impl->screen != UiScreen::AppList) {
        return false;
    }

    AppGridRenderState state;
    state.selectedIndex = m_impl->selectedAppIndex;
    state.hostName = m_impl->appListView.hostName;
    state.crossIsAccept = m_impl->crossIsAccept;
    state.connectedControllersMask = m_impl->connectedControllersMask;

    state.cards.reserve(m_impl->appListView.applications.size());
    for (size_t i = 0; i < m_impl->appListView.applications.size(); ++i) {
        const ml::ApplicationInfo& app = m_impl->appListView.applications[i];
        AppGridCardRenderState card;
        card.id = app.id;
        card.title = app.name;
        card.running = app.running;
        card.connecting = app.connecting;
        card.waitingToLaunch = app.waitingToLaunch;
        card.quitting =
            m_impl->quitView.active && m_impl->quitView.applicationId == app.id;
        if (card.quitting) {
            card.quitStatusText = m_impl->quitView.statusText;
        } else if (m_impl->launchView.applicationId == app.id &&
                   !m_impl->launchView.statusText.empty() &&
                   (m_impl->launchView.state == LaunchPresentationState::Failed ||
                    m_impl->launchView.statusText.compare(0, 12, "Reconnecting") == 0)) {
            card.quitStatusText = m_impl->launchView.statusText;
        }
        card.selected = (static_cast<int>(i) == m_impl->selectedAppIndex);
        state.cards.push_back(std::move(card));
    }

    out = std::move(state);
    return true;
}

void UiManager::setStreamStatistics(const StreamStatisticsSnapshot& snapshot) {
    if (m_impl) {
        m_impl->streamStats = snapshot;
    }
}

// ---------------------------------------------------------------------------
// Settings / Modal render snapshots
// ---------------------------------------------------------------------------

bool UiManager::buildSettingsRenderState(SettingsRenderState& out) const {
    if (!m_impl || !m_impl->initialized || !m_impl->settingsOverlayOpen) {
        return false;
    }

    SettingsRenderState state;
    state.selectedIndex = m_impl->settingsSelectedRow;
    state.selectedTab = m_impl->settingsSelectedTab;
    state.crossIsAccept = m_impl->crossIsAccept;

    auto addRow = [&](const char* label, const char* value, bool enabled,
                      int index, bool valueWarning = false) {
        SettingsRowRenderData row;
        row.label = label;
        row.value = value;
        row.enabled = enabled;
        row.selected = enabled && (index == m_impl->settingsSelectedRow);
        row.valueWarning = valueWarning;
        state.rows.push_back(std::move(row));
    };

    // Bitrate value string from the bitrate index (0=5, 1=10, 2=20, 3=40,
    // 4=60, 5=80, 6=Custom with the user-entered Mbps value).
    char bitrateValueBuf[32];
    if (ui::isCustomBitrateIndex(m_impl->settingsView.bitrateIndex)) {
        snprintf(bitrateValueBuf, sizeof(bitrateValueBuf), "Custom (%d Mbps)",
                 m_impl->settingsView.customBitrateMbps);
    } else {
        snprintf(bitrateValueBuf, sizeof(bitrateValueBuf), "%d Mbps",
                 ui::bitrateMbpsForIndex(m_impl->settingsView.bitrateIndex,
                                         m_impl->settingsView.customBitrateMbps));
    }
    const char* bitrateValue = bitrateValueBuf;

    // Codec value string from the codec index (0=Auto, 1=AVC, 2=HEVC).
    const char* codecValue =
        (m_impl->settingsView.codecIndex == 1) ? "AVC (H.264)" :
        (m_impl->settingsView.codecIndex == 2) ? "HEVC (H.265)" : "Auto";

    addRow("Resolution",
           m_impl->settingsView.resolutionIndex == 2 ? "4K" :
           (m_impl->settingsView.resolutionIndex == 0 ? "720p" : "1080p"),
           true, 0);
    addRow("Frame Rate",
           m_impl->settingsView.frameRateIndex == 0 ? "30 FPS" : "60 FPS",
           true, 1);
    // Flag the bitrate value when it exceeds the recommended bitrate for the
    // current codec / resolution / frame-rate (the standard Moonlight client
    // value for those specs). The renderer draws such values emphasized
    // (orange, bold). A value at or below the recommendation is left in the
    // normal style.
    const int recommendedBitrateIndex = ui::autoBitrateIndexFor(
        m_impl->settingsView.codecIndex,
        m_impl->settingsView.resolutionIndex,
        m_impl->settingsView.frameRateIndex,
        m_impl->hevcAvailable);
    const int currentBitrateMbps = ui::bitrateMbpsForIndex(
        m_impl->settingsView.bitrateIndex,
        m_impl->settingsView.customBitrateMbps);
    const int recommendedBitrateMbps =
        ui::bitrateMbpsForIndex(recommendedBitrateIndex, 0);
    const bool bitrateOverRecommended =
        currentBitrateMbps > recommendedBitrateMbps;
    addRow("Bitrate", bitrateValue, true, 2, bitrateOverRecommended);
    addRow("Codec", codecValue, true, 3);
    addRow("Quit App on Exit",
           m_impl->settingsView.quitAppOnStreamExit ? "On" : "Off",
           true, 4);
    addRow("Stream Statistics",
           m_impl->settingsView.streamStatisticsEnabled ? "On" : "Off",
           true, 5);
    addRow("Presentation Style",
           m_impl->settingsView.presentationStyleIndex == 0 ? "CrossBar" : "Grid",
           true, 6);
    addRow("Show Quit App Dialog",
           m_impl->settingsView.showQuitAppDialog ? "On" : "Off",
           true, 7);
    static const std::string kVerStr = std::string("v") + UiStrings::kVersionNumber;
    addRow("Check for Updates",
           kVerStr.c_str(),
           true, 8);
    addRow("Auto Update Check",
           m_impl->settingsView.autoUpdateCheck ? "On" : "Off",
           true, 9);
    addRow("Speakers",
           m_impl->settingsView.muteHostSpeakers ? "Muted" : "Unmuted",
           true, 10);
    addRow("Game Optimization",
           m_impl->settingsView.optimizeGameSettings ? "On" : "Off",
           true, 11);
    char deadzoneStr[16];
    snprintf(deadzoneStr, sizeof(deadzoneStr), "%d%%", m_impl->settingsView.stickDeadzonePercent);
    addRow("Stick Deadzone", deadzoneStr, true, 12);
    addRow("Swap Face Buttons",
           m_impl->settingsView.swapFaceButtons ? "On" : "Off",
           true, 13);
    addRow("Gyro Motion",
           m_impl->settingsView.gyroMotionEnabled ? "On" : "Off",
           true, 14);
    addRow(UiStrings::kSettingGuideChordMode,
           m_impl->settingsView.guideChordModeIndex == 0 ? "Pulse" : "Hold",
           true, 15);
    addRow(UiStrings::kSettingTwoFingerGuide,
           m_impl->settingsView.twoFingerGuide ? "On" : "Off",
           true, 16);
    // Shortcut rows (Shortcuts tab). Combo row values show a lingering
    // capture error, the live capture progress ("Hold buttons..." /
    // "Recording... (<mask>)"), or the formatted button mask. addRow copies
    // the string immediately, so one shared buffer serves all four combo
    // rows (same pattern as bitrateValueBuf above).
    char shortcutValueBuf[96];
    auto addShortcutComboRow = [&](const char* label, int action, int rowId) {
        const uint64_t nowUs =
            static_cast<uint64_t>(sceKernelGetProcessTime());
        const bool errorLingering =
            m_impl->shortcutCaptureErrorValid &&
            m_impl->shortcutCaptureAction == action &&
            nowUs < m_impl->shortcutCaptureErrorUntilUs;
        if (errorLingering) {
            addRow(label, m_impl->shortcutCaptureError, true, rowId, true);
            return;
        }
        if (m_impl->capture.active() &&
            m_impl->shortcutCaptureAction == action) {
            if (m_impl->capture.held() == 0) {
                snprintf(shortcutValueBuf, sizeof(shortcutValueBuf),
                         "Hold buttons...");
            } else {
                char heldBuf[64];
                ml::formatShortcutMask(m_impl->capture.held(), heldBuf,
                                       static_cast<int>(sizeof(heldBuf)));
                snprintf(shortcutValueBuf, sizeof(shortcutValueBuf),
                         "Recording... (%s)", heldBuf);
            }
            addRow(label, shortcutValueBuf, true, rowId);
            return;
        }
        ml::formatShortcutMask(m_impl->settingsView.shortcutMasks[action],
                               shortcutValueBuf,
                               static_cast<int>(sizeof(shortcutValueBuf)));
        addRow(label, shortcutValueBuf, true, rowId);
    };
    addShortcutComboRow("Exit Shortcut", 0, 17);
    addRow("Exit Passthrough",
           m_impl->settingsView.shortcutPassthrough[0] ? "Game-visible"
                                                       : "Masked",
           true, 18);
    addShortcutComboRow("Guide Shortcut", 1, 19);
    addRow("Guide Passthrough",
           m_impl->settingsView.shortcutPassthrough[1] ? "Game-visible"
                                                       : "Masked",
           true, 20);
    addShortcutComboRow("Stats Shortcut", 2, 21);
    addRow("Stats Passthrough",
           m_impl->settingsView.shortcutPassthrough[2] ? "Game-visible"
                                                       : "Masked",
           true, 22);
    addShortcutComboRow("Mouse Shortcut", 3, 23);
    addRow("Mouse Passthrough",
           m_impl->settingsView.shortcutPassthrough[3] ? "Game-visible"
                                                       : "Masked",
           true, 24);

    out = std::move(state);
    return true;
}

bool UiManager::buildModalRenderState(ModalRenderState& out) const {
    if (!m_impl || !m_impl->initialized) {
        return false;
    }

    if (m_impl->updateAvailableOpen) {
        ModalRenderState state;
        state.kind = ModalKind::UpdateAvailable;
        state.title = m_impl->updateTitle;
        state.message = m_impl->updateMessage;
        state.message2 = m_impl->updateMessage2;
        state.yesSelected = m_impl->updateYesSelected;
        state.crossIsAccept = m_impl->crossIsAccept;
        out = std::move(state);
        return true;
    }

    if (m_impl->updateProgressOpen) {
        ModalRenderState state;
        state.kind = ModalKind::UpdateProgress;
        state.title = m_impl->updateTitle;
        state.message = m_impl->updateMessage;
        state.progress = m_impl->updateProgress;
        state.progressText = m_impl->updateProgressText;
        state.crossIsAccept = m_impl->crossIsAccept;
        out = std::move(state);
        return true;
    }

    if (m_impl->updateResultOpen) {
        ModalRenderState state;
        state.kind = ModalKind::UpdateResult;
        state.title = m_impl->updateTitle;
        state.message = m_impl->updateMessage;
        state.crossIsAccept = m_impl->crossIsAccept;
        out = std::move(state);
        return true;
    }

    if (m_impl->deleteConfirmOpen) {
        ModalRenderState state;
        state.kind = ModalKind::DeleteHost;
        state.title = "Unpair Host?";
        state.message = "Remove saved pairing data?";
        state.hostName = m_impl->deleteConfirmHostName;
        state.yesSelected = m_impl->deleteConfirmYes;
        state.crossIsAccept = m_impl->crossIsAccept;
        out = std::move(state);
        return true;
    }

    if (m_impl->quitConfirmOpen) {
        ModalRenderState state;
        state.kind = ModalKind::QuitApp;
        state.title = "Quit App";
        state.message = m_impl->quitConfirmMessage;
        state.yesSelected = m_impl->quitConfirmYes;
        state.crossIsAccept = m_impl->crossIsAccept;
        out = std::move(state);
        return true;
    }

    if (m_impl->resetConfirmOpen) {
        ModalRenderState state;
        state.kind = ModalKind::ResetMoonlight;
        state.title = UiStrings::kResetMoonlight;
        state.message = UiStrings::kResetMoonlightWarning;
        state.message2 = UiStrings::kResetMoonlightConfirm;
        state.yesSelected = m_impl->resetConfirmYes;
        state.crossIsAccept = m_impl->crossIsAccept;
        out = std::move(state);
        return true;
    }

    return false;
}

bool UiManager::buildAddHostRenderState(AddHostRenderState& out) const {
    if (!m_impl || !m_impl->initialized) {
        return false;
    }

    AddHostRenderState state;
    state.crossIsAccept = m_impl->crossIsAccept;

    if (m_impl->addHostOpen) {
        state.state = AddHostPresentationState::Form;
        state.isHostnameMode = m_impl->addHostIsHostname;
        state.ipText = m_impl->addHostIpText;
        state.portText = m_impl->addHostPortText;
        state.validationError = m_impl->addHostValidationError;
        state.imeActive = m_impl->addHostImeActive;
        switch (m_impl->addHostSelected) {
        case Impl::AddHostField::EntryType: state.selectedField = 0; break;
        case Impl::AddHostField::Address:   state.selectedField = 1; break;
        case Impl::AddHostField::Port:      state.selectedField = 2; break;
        case Impl::AddHostField::Cancel:    state.selectedField = 3; break;
        case Impl::AddHostField::Add:       state.selectedField = 4; break;
        default:                            state.selectedField = 1; break;
        }
        out = std::move(state);
        return true;
    }

    if (m_impl->addHostStatusOpen) {
        state.hostAddress = m_impl->addHostStatusIp;
        state.hostPort = m_impl->addHostStatusPort;
        switch (m_impl->addHostStatus) {
        case Impl::AddHostStatus::Checking:
            state.state = AddHostPresentationState::Checking;
            state.message = "Checking...";
            break;
        case Impl::AddHostStatus::FoundNew:
            state.state = AddHostPresentationState::Found;
            state.message = "Host found and added to Host List.";
            break;
        case Impl::AddHostStatus::FoundExisting:
            state.state = AddHostPresentationState::Found;
            state.message = "Host is already in Host List";
            break;
        case Impl::AddHostStatus::NotFound:
        default:
            state.state = AddHostPresentationState::Failed;
            {
                char buf[256];
                snprintf(buf, sizeof(buf), "No host found at %s:%u",
                         m_impl->addHostStatusIp.c_str(),
                         static_cast<unsigned>(m_impl->addHostStatusPort));
                state.message = buf;
            }
            break;
        }
        out = std::move(state);
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// Add Host overlay state
// ---------------------------------------------------------------------------

bool UiManager::isAddHostOpen() const {
    return m_impl && m_impl->addHostOpen;
}

bool UiManager::isAddHostImeActive() const {
    return m_impl && m_impl->addHostOpen && m_impl->addHostImeActive;
}

bool UiManager::requestAddHostIme() {
    if (!m_impl || !m_impl->addHostOpen || m_impl->addHostImeActive) {
        return false;
    }
    // Only editable fields (Address / Port) open the ImeDialog.
    if (m_impl->addHostSelected != Impl::AddHostField::Address &&
        m_impl->addHostSelected != Impl::AddHostField::Port) {
        return false;
    }
    m_impl->addHostImeActive = true;
    return true;
}

bool UiManager::getAddHostImeRequest(bool& isPort, bool& isHostname, std::string& initialText) const {
    if (!m_impl || !m_impl->addHostOpen || !m_impl->addHostImeActive) {
        return false;
    }
    if (m_impl->addHostSelected == Impl::AddHostField::Port) {
        isPort = true;
        isHostname = false;
        initialText = m_impl->addHostPortText;
    } else {
        isPort = false;
        isHostname = m_impl->addHostIsHostname;
        initialText = m_impl->addHostIpText;
        if (!isHostname && initialText.size() > 15) {
            initialText.resize(15);
        }
    }
    return true;
}

void UiManager::setAddHostImeResult(bool accepted, const std::string& text) {
    if (!m_impl || !m_impl->addHostOpen || !m_impl->addHostImeActive) {
        return;
    }
    m_impl->addHostImeActive = false;

    // On cancel, leave the previous field value unchanged.
    if (!accepted) {
        return;
    }

    // Apply the returned text to the field that was being edited.
    if (m_impl->addHostSelected == Impl::AddHostField::Address) {
        std::string cleanedText = text;
        const size_t colonPos = text.rfind(':');
        if (colonPos != std::string::npos && colonPos + 1 < text.size()) {
            const std::string possiblePort = text.substr(colonPos + 1);
            bool allDigits = true;
            for (char c : possiblePort) {
                if (c < '0' || c > '9') {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits && !possiblePort.empty()) {
                unsigned long p = std::strtoul(possiblePort.c_str(), nullptr, 10);
                if (p >= 1 && p <= 65535) {
                    m_impl->addHostPortText = possiblePort;
                    cleanedText = text.substr(0, colonPos);
                }
            }
        }
        if (m_impl->addHostIsHostname && cleanedText.size() > 1 && cleanedText.back() == '.') {
            cleanedText.pop_back();
        }
        m_impl->addHostIpText = cleanedText;
    } else if (m_impl->addHostSelected == Impl::AddHostField::Port) {
        m_impl->addHostPortText = text;
    }

    // Clear any stale validation error so the user can re-submit.
    m_impl->addHostValidationError.clear();
}

// ---------------------------------------------------------------------------
// Settings overlay bitrate ImeDialog (numpad) state
// ---------------------------------------------------------------------------

bool UiManager::isSettingsImeActive() const {
    return m_impl && m_impl->settingsOverlayOpen && m_impl->settingsImeActive;
}

bool UiManager::requestSettingsBitrateIme() {
    if (!m_impl || !m_impl->settingsOverlayOpen || m_impl->settingsImeActive) {
        return false;
    }
    // Only the Bitrate row with the Custom option selected opens the dialog.
    if (m_impl->settingsSelectedRow != 2 ||
        !ui::isCustomBitrateIndex(m_impl->settingsView.bitrateIndex)) {
        return false;
    }
    m_impl->settingsImeActive = true;
    return true;
}

bool UiManager::getSettingsImeRequest(std::string& initialText) const {
    if (!m_impl || !m_impl->settingsOverlayOpen || !m_impl->settingsImeActive) {
        return false;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", m_impl->settingsView.customBitrateMbps);
    initialText = buf;
    return true;
}

void UiManager::setSettingsImeResult(bool accepted, const std::string& text) {
    if (!m_impl || !m_impl->settingsOverlayOpen || !m_impl->settingsImeActive) {
        return;
    }
    m_impl->settingsImeActive = false;

    // On cancel, leave the previous custom value unchanged.
    if (!accepted) {
        return;
    }

    // Validate: non-empty, all digits, 1..150 (the standard Moonlight client
    // range; also inside StreamSessionManager's 1..200000 kbps acceptance).
    // An invalid entry keeps the previous value.
    bool allDigits = !text.empty();
    for (char c : text) {
        if (c < '0' || c > '9') {
            allDigits = false;
            break;
        }
    }
    if (!allDigits) {
        return;
    }
    const long v = std::strtol(text.c_str(), nullptr, 10);
    if (v < 1 || v > 150) {
        return;
    }
    m_impl->settingsView.customBitrateMbps = static_cast<int>(v);
    m_impl->settingsView.bitrateIndex = ui::kBitrateCustom;
}

// ---------------------------------------------------------------------------
// Shortcut combo capture (Settings overlay)
// ---------------------------------------------------------------------------

void UiManager::beginShortcutCapture(int action) {
    if (m_impl) {
        m_impl->beginShortcutCapture(action);
    }
}

void UiManager::updateShortcutCapture(uint32_t heldButtons) {
    if (m_impl) {
        m_impl->updateShortcutCapture(heldButtons);
    }
}

bool UiManager::isCapturingShortcut() const {
    return m_impl && m_impl->capture.active();
}

void UiManager::openAddHostStatus(const std::string& ipv4, uint16_t port) {
    if (!m_impl) {
        return;
    }
    m_impl->addHostStatusOpen = true;
    m_impl->addHostStatus = Impl::AddHostStatus::Checking;
    m_impl->addHostStatusIp = ipv4;
    m_impl->addHostStatusPort = port;
}

void UiManager::setAddHostStatus(int status) {
    if (!m_impl || !m_impl->addHostStatusOpen) {
        return;
    }
    m_impl->addHostStatus = static_cast<Impl::AddHostStatus>(status);
}

bool UiManager::isAddHostStatusOpen() const {
    return m_impl && m_impl->addHostStatusOpen;
}

void UiManager::openQuitAppConfirm(ml::HostId hostId, ml::ApplicationId appId) {
    if (!m_impl) {
        return;
    }
    // When the "Show Quit App Dialog" setting is OFF, skip the confirmation
    // dialog and directly enter the "Yes" flow: emit the QuitApplication
    // intent immediately.
    if (!m_impl->showQuitAppDialog) {
        m_impl->pendingIntent = UiIntent(
            UiIntentType::QuitApplication, hostId, appId);
        m_impl->pendingSoundIntent = UiSoundIntent::Accept;
        return;
    }
    m_impl->quitConfirmOpen = true;
    m_impl->quitConfirmYes = false;
    m_impl->quitConfirmHostId = hostId;
    m_impl->quitConfirmAppId = appId;
    m_impl->quitConfirmLaunchAppId = 0;
    m_impl->quitConfirmMessage = UiStrings::kQuitCurrentApp;
}

void UiManager::openQuitAndLaunchConfirm(ml::HostId hostId,
                                         ml::ApplicationId quitAppId,
                                         ml::ApplicationId launchAppId) {
    if (!m_impl) {
        return;
    }
    // When the "Show Quit App Dialog" setting is OFF, skip the confirmation
    // dialog and directly enter the "Yes" flow: emit the
    // QuitAndLaunchApplication intent immediately.
    if (!m_impl->showQuitAppDialog) {
        UiIntent intent(UiIntentType::QuitAndLaunchApplication,
                        hostId, quitAppId);
        intent.launchApplicationId = launchAppId;
        m_impl->pendingIntent = intent;
        m_impl->pendingSoundIntent = UiSoundIntent::Accept;
        return;
    }
    m_impl->quitConfirmOpen = true;
    m_impl->quitConfirmYes = false;
    m_impl->quitConfirmHostId = hostId;
    m_impl->quitConfirmAppId = quitAppId;
    m_impl->quitConfirmLaunchAppId = launchAppId;
    m_impl->quitConfirmMessage = UiStrings::kQuitAndLaunch;
}

bool UiManager::isQuitAppConfirmOpen() const {
    return m_impl && m_impl->quitConfirmOpen;
}

// ---------------------------------------------------------------------------
// Input processing
// ---------------------------------------------------------------------------

void UiManager::processInput(const UiInput& input) {
    if (!m_impl->initialized) {
        return;
    }

    // Boot screen ignores normal navigation input.
    if (m_impl->screen == UiScreen::Boot) {
        return;
    }

    // --- Quit-app confirmation dialog: exclusive focus ----------------------
    if (m_impl->quitConfirmOpen) {
        const bool prevYes = m_impl->quitConfirmYes;
        if (input.leftPressed) {
            m_impl->quitConfirmYes = false;
        }
        if (input.rightPressed) {
            m_impl->quitConfirmYes = true;
        }
        if (m_impl->quitConfirmYes != prevYes) {
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        if (input.acceptPressed) {
            if (m_impl->quitConfirmYes) {
                if (m_impl->quitConfirmLaunchAppId != 0) {
                    // Quit the running app, then launch the focused app.
                    UiIntent intent(UiIntentType::QuitAndLaunchApplication,
                                    m_impl->quitConfirmHostId,
                                    m_impl->quitConfirmAppId);
                    intent.launchApplicationId = m_impl->quitConfirmLaunchAppId;
                    m_impl->pendingIntent = intent;
                } else {
                    // Quit the running app only.
                    m_impl->pendingIntent = UiIntent(
                        UiIntentType::QuitApplication,
                        m_impl->quitConfirmHostId,
                        m_impl->quitConfirmAppId);
                }
            }
            m_impl->quitConfirmOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
            return;
        }

        if (input.backPressed) {
            m_impl->quitConfirmOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
            return;
        }

        return;
    }

    // --- Add Host status modal: exclusive focus -----------------------------
    if (m_impl->addHostStatusOpen) {
        const bool isChecking =
            (m_impl->addHostStatus == Impl::AddHostStatus::Checking);

        if (input.acceptPressed) {
            if (isChecking) {
                m_impl->pendingIntent = UiIntent(UiIntentType::CancelAddHost);
            }
            m_impl->addHostStatusOpen = false;
            m_impl->screen = UiScreen::HostList;
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
            return;
        }
        if (input.backPressed) {
            if (isChecking) {
                m_impl->pendingIntent = UiIntent(UiIntentType::CancelAddHost);
            }
            m_impl->addHostStatusOpen = false;
            m_impl->screen = UiScreen::HostList;
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
            return;
        }
        return;
    }

    // --- Add Host overlay: exclusive focus ----------------------------------
    if (m_impl->addHostOpen) {
        if (m_impl->addHostImeActive) {
            return;
        }

        const Impl::AddHostField prevField = m_impl->addHostSelected;
        if (input.upPressed) {
            if (m_impl->addHostSelected == Impl::AddHostField::Address) {
                m_impl->addHostSelected = Impl::AddHostField::EntryType;
            } else if (m_impl->addHostSelected == Impl::AddHostField::Port) {
                m_impl->addHostSelected = Impl::AddHostField::Address;
            } else if (m_impl->addHostSelected == Impl::AddHostField::Cancel ||
                       m_impl->addHostSelected == Impl::AddHostField::Add) {
                m_impl->addHostSelected = Impl::AddHostField::Port;
            }
        }
        if (input.downPressed) {
            if (m_impl->addHostSelected == Impl::AddHostField::EntryType) {
                m_impl->addHostSelected = Impl::AddHostField::Address;
            } else if (m_impl->addHostSelected == Impl::AddHostField::Address) {
                m_impl->addHostSelected = Impl::AddHostField::Port;
            } else if (m_impl->addHostSelected == Impl::AddHostField::Port) {
                m_impl->addHostSelected = Impl::AddHostField::Cancel;
            }
        }
        auto toggleAddHostMode = [this]() {
            m_impl->addHostIsHostname = !m_impl->addHostIsHostname;
            m_impl->addHostValidationError.clear();
            if (!m_impl->addHostIsHostname) {
                // Switching back to numeric IPv4 mode: if the current text
                // exceeds the 15-char IPv4 OSK limit or contains non-IPv4
                // characters, reset it so the numeric OSK opens cleanly.
                bool validChars = (m_impl->addHostIpText.size() <= 15);
                for (char c : m_impl->addHostIpText) {
                    if ((c < '0' || c > '9') && c != '.') {
                        validChars = false;
                        break;
                    }
                }
                if (!validChars) {
                    m_impl->addHostIpText = m_impl->localIpAddress;
                }
            }
        };

        if (input.leftPressed) {
            if (m_impl->addHostSelected == Impl::AddHostField::EntryType) {
                toggleAddHostMode();
            } else if (m_impl->addHostSelected == Impl::AddHostField::Add) {
                m_impl->addHostSelected = Impl::AddHostField::Cancel;
            }
        }
        if (input.rightPressed) {
            if (m_impl->addHostSelected == Impl::AddHostField::EntryType) {
                toggleAddHostMode();
            } else if (m_impl->addHostSelected == Impl::AddHostField::Cancel) {
                m_impl->addHostSelected = Impl::AddHostField::Add;
            }
        }
        if (m_impl->addHostSelected != prevField) {
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        if (input.acceptPressed) {
            switch (m_impl->addHostSelected) {
            case Impl::AddHostField::EntryType:
                toggleAddHostMode();
                m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
                break;
            case Impl::AddHostField::Address:
            case Impl::AddHostField::Port:
                m_impl->addHostImeActive = true;
                break;
            case Impl::AddHostField::Cancel:
                m_impl->addHostOpen = false;
                m_impl->addHostImeActive = false;
                m_impl->addHostValidationError.clear();
                m_impl->pendingSoundIntent = UiSoundIntent::Accept;
                break;
            case Impl::AddHostField::Add:
                if (validateAddHost(m_impl->addHostIpText,
                                    m_impl->addHostPortText,
                                    m_impl->addHostIsHostname,
                                    m_impl->addHostValidationError)) {
                    UiIntent intent(UiIntentType::RequestAddHost);
                    intent.ipv4 = m_impl->addHostIpText;
                    intent.port = static_cast<uint16_t>(
                        std::strtoul(m_impl->addHostPortText.c_str(), nullptr, 10));
                    m_impl->pendingIntent = intent;
                    m_impl->addHostOpen = false;
                    m_impl->addHostImeActive = false;
                    m_impl->addHostValidationError.clear();
                    m_impl->addHostStatusOpen = true;
                    m_impl->addHostStatus = Impl::AddHostStatus::Checking;
                    m_impl->addHostStatusIp = intent.ipv4;
                    m_impl->addHostStatusPort = intent.port;
                    m_impl->pendingSoundIntent = UiSoundIntent::Accept;
                }
                break;
            }
            return;
        }

        if (input.backPressed) {
            m_impl->addHostOpen = false;
            m_impl->addHostImeActive = false;
            m_impl->addHostValidationError.clear();
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
            return;
        }

        return;
    }

    // --- Auto-update Available modal: exclusive focus -----------------------
    if (m_impl->updateAvailableOpen) {
        const bool prevYes = m_impl->updateYesSelected;
        if (input.leftPressed) {
            m_impl->updateYesSelected = false; // Later
        }
        if (input.rightPressed) {
            m_impl->updateYesSelected = true;  // Update
        }
        if (m_impl->updateYesSelected != prevYes) {
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        if (input.acceptPressed) {
            if (m_impl->updateYesSelected) {
                m_impl->pendingIntent = UiIntent(UiIntentType::RequestUpdateNow);
            }
            m_impl->updateAvailableOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
            return;
        }

        if (input.backPressed) {
            m_impl->updateAvailableOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
            return;
        }

        return;
    }

    // --- Auto-update Progress modal: exclusive focus ------------------------
    if (m_impl->updateProgressOpen) {
        if (input.backPressed || input.acceptPressed) {
            m_impl->pendingIntent = UiIntent(UiIntentType::CancelUpdate);
            m_impl->updateProgressOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
            return;
        }
        return;
    }

    // --- Auto-update Result modal: exclusive focus --------------------------
    if (m_impl->updateResultOpen) {
        if (input.acceptPressed || input.backPressed) {
            m_impl->updateResultOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
            return;
        }
        return;
    }

    // --- Delete-host confirmation dialog: exclusive focus -------------------
    if (m_impl->deleteConfirmOpen) {
        const bool prevYes = m_impl->deleteConfirmYes;
        if (input.leftPressed) {
            m_impl->deleteConfirmYes = false;
        }
        if (input.rightPressed) {
            m_impl->deleteConfirmYes = true;
        }
        if (m_impl->deleteConfirmYes != prevYes) {
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        if (input.acceptPressed) {
            if (m_impl->deleteConfirmYes) {
                m_impl->pendingIntent = UiIntent(
                    UiIntentType::RequestDeleteHost, m_impl->deleteConfirmHostId);
            }
            m_impl->deleteConfirmOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
            return;
        }

        if (input.backPressed) {
            m_impl->deleteConfirmOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
            return;
        }

        return;
    }

    // --- Reset Moonlight confirmation dialog: exclusive focus ---------------
    if (m_impl->resetConfirmOpen) {
        const bool prevYes = m_impl->resetConfirmYes;
        if (input.leftPressed) {
            m_impl->resetConfirmYes = false;
        }
        if (input.rightPressed) {
            m_impl->resetConfirmYes = true;
        }
        if (m_impl->resetConfirmYes != prevYes) {
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        if (input.acceptPressed) {
            if (m_impl->resetConfirmYes) {
                m_impl->pendingIntent = UiIntent(UiIntentType::RequestResetMoonlight);
            }
            m_impl->resetConfirmOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
            return;
        }

        if (input.backPressed) {
            m_impl->resetConfirmOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
            return;
        }

        return;
    }

    // --- Settings overlay: exclusive focus ----------------------------------
    if (m_impl->settingsOverlayOpen) {
        // Combo capture swallows everything: commits arrive through
        // updateShortcutCapture, cancellation through the 5 s idle.
        if (m_impl->capture.active()) {
            return;
        }
        // While the bitrate ImeDialog (numpad) is active, the system dialog
        // owns all input: swallow everything (including Back) so no overlay
        // state changes underneath it.
        if (m_impl->settingsImeActive) {
            return;
        }
        if (input.optionsPressed || input.backPressed) {
            UiIntent intent(UiIntentType::CloseSettings);
            intent.settings = m_impl->settingsView;
            m_impl->pendingIntent = intent;
            m_impl->settingsOverlayOpen = false;
            m_impl->pendingSoundIntent = UiSoundIntent::SettingsClose;
            return;
        }

        // L1 / R1 switch the Settings tab. The selected row jumps to the
        // target tab's first row so the navigation bounds below and the
        // renderer's per-page geometry stay in agreement. The ranges come
        // from the shared tables in SettingsRenderer.h.
        if (input.l1Pressed) {
            m_impl->settingsSelectedTab =
                (m_impl->settingsSelectedTab + kSettingsTabCount - 1) %
                kSettingsTabCount;
            m_impl->settingsSelectedRow =
                ui::settingsTabFirstRow(m_impl->settingsSelectedTab);
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }
        if (input.r1Pressed) {
            m_impl->settingsSelectedTab =
                (m_impl->settingsSelectedTab + 1) % kSettingsTabCount;
            m_impl->settingsSelectedRow =
                ui::settingsTabFirstRow(m_impl->settingsSelectedTab);
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        const int prevRow = m_impl->settingsSelectedRow;
        const int tabFirstRow =
            ui::settingsTabFirstRow(m_impl->settingsSelectedTab);
        const int tabLastRow =
            tabFirstRow + ui::settingsTabRowCount(m_impl->settingsSelectedTab) - 1;
        if (input.upPressed && m_impl->settingsSelectedRow > tabFirstRow) {
            m_impl->settingsSelectedRow--;
        }
        if (input.downPressed && m_impl->settingsSelectedRow < tabLastRow) {
            m_impl->settingsSelectedRow++;
        }
        if (m_impl->settingsSelectedRow != prevRow) {
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        if (input.leftPressed || input.rightPressed) {
            // Left cycles down (backward), Right cycles up (forward). For
            // multi-option rows (Resolution, Bitrate, Codec) this rolls over in
            // both directions; two-option rows are toggles.
            const int direction = input.leftPressed ? -1 : +1;
            m_impl->cycleSettingsRow(m_impl->settingsSelectedRow, direction);
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
        }

        if (input.acceptPressed) {
            if (m_impl->settingsSelectedRow == 8) {
                // Check for updates. Commit pending edits first: UiManager's
                // pending-intent slot is single, so the committing
                // CloseSettings intent (its handler persists the working
                // copy) goes in the primary slot and the CheckForUpdates
                // intent in the follow-up slot. pollIntent hands them out in
                // order and MoonlightApp drains both in the same frame (while
                // (pollIntent) loop), so the save lands before the update
                // check starts and the overlay closes.
                UiIntent closeIntent(UiIntentType::CloseSettings);
                closeIntent.settings = m_impl->settingsView;
                m_impl->pendingIntent = closeIntent;
                m_impl->followupIntent = UiIntent(UiIntentType::CheckForUpdates);
                m_impl->settingsOverlayOpen = false;
                m_impl->pendingSoundIntent = UiSoundIntent::Accept;
                return;
            }
            // Shortcut combo rows (Exit/Guide/Stats/Mouse Shortcut, odd
            // global ids 17..23) start combo capture on Accept. Capture then
            // swallows all input until the buttons are released or the 5 s
            // idle cancels it.
            if (m_impl->settingsSelectedRow >= 17 &&
                m_impl->settingsSelectedRow <= 23 &&
                (m_impl->settingsSelectedRow % 2) == 1) {
                m_impl->beginShortcutCapture(
                    (m_impl->settingsSelectedRow - 17) / 2);
                m_impl->pendingSoundIntent = UiSoundIntent::Accept;
                return;
            }
            // Cross on the Bitrate row while Custom is selected opens the
            // numpad (ImeDialog) to edit the user-entered Mbps value. The
            // request is routed through MoonlightApp (the platform ImeDialog
            // owner) via the settings IME request/result API.
            if (m_impl->settingsSelectedRow == 2 &&
                ui::isCustomBitrateIndex(m_impl->settingsView.bitrateIndex) &&
                requestSettingsBitrateIme()) {
                m_impl->pendingSoundIntent = UiSoundIntent::Accept;
                return;
            }
            // Accept always steps forward (same as Right).
            m_impl->cycleSettingsRow(m_impl->settingsSelectedRow, +1);
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
        }
        return;
    }

    // Pairing screen: Back cancels active pairing, or Back/Accept dismisses a Failed screen.
    if (m_impl->screen == UiScreen::Pairing) {
        if (m_impl->pairingView.state == PairingPresentationState::Failed) {
            if (input.backPressed || input.acceptPressed) {
                m_impl->screen = UiScreen::HostList;
                m_impl->pendingSoundIntent = UiSoundIntent::Back;
            }
            return;
        }
        if (input.backPressed) {
            m_impl->pendingIntent = UiIntent(UiIntentType::CancelPairing);
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
        }
        return;
    }

    // Help screen: OK (accept) or Back closes Help and returns to the screen
    // it was opened from. Triangle opens the Reset Moonlight confirmation.
    if (m_impl->screen == UiScreen::Help) {
        if (input.trianglePressed) {
            openResetConfirm();
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
            return;
        }
        if (input.acceptPressed || input.backPressed) {
            m_impl->helpOpen = false;
            m_impl->screen = m_impl->helpReturnScreen;
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
        }
        return;
    }

    // Stream presentation screens: no menu input.
    if (m_impl->isStreamScreen()) {
        return;
    }

    // App List navigation.
    if (m_impl->screen == UiScreen::AppList) {
        if (m_impl->launchView.active) {
            if (input.backPressed) {
                m_impl->pendingIntent = UiIntent(UiIntentType::Back);
                m_impl->pendingSoundIntent = UiSoundIntent::Back;
            }
            return;
        }

        const int itemCount = static_cast<int>(m_impl->appListView.applications.size());

        if (itemCount <= 0) {
            if (input.backPressed) {
                m_impl->pendingIntent = UiIntent(UiIntentType::Back);
                m_impl->pendingSoundIntent = UiSoundIntent::Back;
            }
            return;
        }

        if (m_impl->selectedAppIndex < 0 ||
            m_impl->selectedAppIndex >= itemCount) {
            m_impl->selectedAppIndex = 0;
            m_impl->selectedAppId = m_impl->appListView.applications[0].id;
        }

        int newIndex = m_impl->selectedAppIndex;

        if (m_impl->presentationStyle == ml::PresentationStyle::PlayStation) {
            if (input.leftPressed && newIndex > 0) {
                newIndex--;
            }
            if (input.rightPressed && newIndex + 1 < itemCount) {
                newIndex++;
            }
        } else {
            const int columns = m_impl->appGridColumns;
            const int col = m_impl->selectedAppIndex % columns;
            const int row = m_impl->selectedAppIndex / columns;
            const int rowCount = (itemCount + columns - 1) / columns;

            if (input.leftPressed && col > 0) {
                newIndex--;
            }
            if (input.rightPressed && col < columns - 1 &&
                newIndex + 1 < itemCount) {
                newIndex++;
            }
            if (input.upPressed && row > 0) {
                newIndex -= columns;
            }
            if (input.downPressed && row + 1 < rowCount) {
                int next = newIndex + columns;
                if (next >= itemCount) {
                    next = itemCount - 1;
                }
                newIndex = next;
            }
        }

        if (newIndex != m_impl->selectedAppIndex) {
            m_impl->selectedAppIndex = newIndex;
            m_impl->selectedAppId = m_impl->appListView.applications[newIndex].id;
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        if (input.acceptPressed &&
            m_impl->selectedAppIndex >= 0 &&
            m_impl->selectedAppIndex < itemCount) {
            m_impl->pendingIntent = UiIntent(
                UiIntentType::ActivateApplication,
                m_impl->appListView.hostId,
                m_impl->appListView.applications[m_impl->selectedAppIndex].id);
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
        }

        if (input.trianglePressed &&
            m_impl->selectedAppIndex >= 0 &&
            m_impl->selectedAppIndex < itemCount &&
            m_impl->appListView.applications[m_impl->selectedAppIndex].running) {
            // Open the "Quit current app?" confirmation dialog (or, when the
            // "Show Quit App Dialog" setting is OFF, emit the QuitApplication
            // intent directly). The actual QuitApplication intent is emitted
            // only when the user confirms (or immediately when the dialog is
            // disabled).
            openQuitAppConfirm(m_impl->appListView.hostId,
                               m_impl->appListView.applications[m_impl->selectedAppIndex].id);
        }

        if (input.backPressed) {
            m_impl->pendingIntent = UiIntent(UiIntentType::Back);
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
        }

        if (input.optionsPressed) {
            m_impl->settingsOverlayOpen = true;
            m_impl->settingsSelectedRow = 0;
            m_impl->settingsSelectedTab = 0;
            // A fresh Settings session never resumes a stale combo capture.
            m_impl->resetShortcutCapture();
            m_impl->pendingIntent = UiIntent(UiIntentType::OpenSettings);
            m_impl->pendingSoundIntent = UiSoundIntent::SettingsOpen;
        }

        // Touchpad Click opens the Help screen.
        if (input.touchpadPressed) {
            m_impl->helpOpen = true;
            m_impl->helpReturnScreen = UiScreen::AppList;
            m_impl->screen = UiScreen::Help;
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
        }
        return;
    }

    // Host List navigation.
    if (m_impl->screen == UiScreen::HostList) {
        const int itemCount = static_cast<int>(m_impl->hosts.size());

        // --- Global actions (do not require a selected host) ----------------
        // These must work even when the list is empty (e.g. a fresh install
        // with no persisted paired hosts and no mDNS hosts), so the user can
        // still Add Host Manually, open Settings, open Help, or Back out.
        if (input.squarePressed) {
            m_impl->addHostOpen = true;
            m_impl->addHostImeActive = false;
            m_impl->addHostSelected = Impl::AddHostField::Address;
            m_impl->addHostValidationError.clear();
            // Prepopulate the IP field with the console's own address so
            // entering a host on the same network is easier. Only set it when
            // the field is empty (don't clobber a previously entered value).
            if (m_impl->addHostIpText.empty() &&
                !m_impl->localIpAddress.empty()) {
                m_impl->addHostIpText = m_impl->localIpAddress;
            }
            if (m_impl->addHostPortText.empty()) {
                m_impl->addHostPortText = "47989";
            }
            return;
        }

        if (input.backPressed) {
            m_impl->pendingIntent = UiIntent(UiIntentType::Back);
            m_impl->pendingSoundIntent = UiSoundIntent::Back;
            return;
        }

        if (input.optionsPressed) {
            m_impl->settingsOverlayOpen = true;
            m_impl->settingsSelectedRow = 0;
            m_impl->settingsSelectedTab = 0;
            // A fresh Settings session never resumes a stale combo capture.
            m_impl->resetShortcutCapture();
            m_impl->pendingIntent = UiIntent(UiIntentType::OpenSettings);
            m_impl->pendingSoundIntent = UiSoundIntent::SettingsOpen;
            return;
        }

        // Touchpad Click opens the Help screen.
        if (input.touchpadPressed) {
            m_impl->helpOpen = true;
            m_impl->helpReturnScreen = UiScreen::HostList;
            m_impl->screen = UiScreen::Help;
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
            return;
        }

        // --- Host-selection-dependent actions (require a non-empty list) ----
        if (itemCount <= 0) {
            return;
        }

        if (m_impl->selectedHostIndex < 0 ||
            m_impl->selectedHostIndex >= itemCount) {
            m_impl->selectedHostIndex = 0;
            m_impl->selectedHostId = m_impl->hosts[0].id;
        }

        int newIndex = m_impl->selectedHostIndex;

        if (m_impl->presentationStyle == ml::PresentationStyle::PlayStation) {
            if (input.leftPressed && newIndex > 0) {
                newIndex--;
            }
            if (input.rightPressed && newIndex + 1 < itemCount) {
                newIndex++;
            }
        } else {
            const int columns = m_impl->hostGridColumns;
            const int col = m_impl->selectedHostIndex % columns;
            const int row = m_impl->selectedHostIndex / columns;
            const int rowCount = (itemCount + columns - 1) / columns;

            if (input.leftPressed && col > 0) {
                newIndex--;
            }
            if (input.rightPressed && col < columns - 1 &&
                newIndex + 1 < itemCount) {
                newIndex++;
            }
            if (input.upPressed && row > 0) {
                newIndex -= columns;
            }
            if (input.downPressed && row + 1 < rowCount) {
                int next = newIndex + columns;
                if (next >= itemCount) {
                    next = itemCount - 1;
                }
                newIndex = next;
            }
        }

        if (newIndex != m_impl->selectedHostIndex) {
            m_impl->selectedHostIndex = newIndex;
            m_impl->selectedHostId = m_impl->hosts[newIndex].id;
            m_impl->pendingSoundIntent = UiSoundIntent::Cursor;
        }

        if (input.acceptPressed &&
            m_impl->selectedHostIndex >= 0 &&
            m_impl->selectedHostIndex < itemCount) {
            m_impl->pendingIntent = UiIntent(
                UiIntentType::ActivateHost,
                m_impl->hosts[m_impl->selectedHostIndex].id);
            m_impl->pendingSoundIntent = UiSoundIntent::Accept;
        }

        if (input.trianglePressed &&
            m_impl->selectedHostIndex >= 0 &&
            m_impl->selectedHostIndex < itemCount) {
            const ml::Host& host = m_impl->hosts[m_impl->selectedHostIndex];
            m_impl->deleteConfirmOpen = true;
            m_impl->deleteConfirmYes = false;
            m_impl->deleteConfirmHostId = host.id;
            m_impl->deleteConfirmHostName = host.displayName;
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Update
// ---------------------------------------------------------------------------

void UiManager::update(float deltaSeconds) {
    if (!m_impl->initialized) {
        return;
    }

    // Boot screen timer: transition to Host List after the fixed duration.
    if (m_impl->screen == UiScreen::Boot) {
        m_impl->bootTimer += deltaSeconds;
        if (m_impl->bootTimer >= kBootDurationSeconds) {
            m_impl->bootTimer = kBootDurationSeconds;
            m_impl->screen = UiScreen::HostList;
            uiDiagPrint("[ui] boot -> host list transition");
        }
    }

    // Stream exit hint timeout: transition from StreamExitHint to
    // StreamEmpty or StreamStatistics based on the session statistics
    // snapshot. The countdown only runs once startStreamHintTimer() has armed
    // it (streamHintRemainingSeconds > 0), i.e. after the first decoded video
    // frame is presented. Before that, the hint screen stays put without
    // counting down.
    if (m_impl->screen == UiScreen::StreamExitHint &&
        m_impl->streamHintRemainingSeconds > 0.0f) {
        m_impl->streamHintRemainingSeconds -= deltaSeconds;
        if (m_impl->streamHintRemainingSeconds <= 0.0f) {
            m_impl->streamHintRemainingSeconds = 0.0f;
            m_impl->screen = m_impl->streamStatsEnabledForSession
                                 ? UiScreen::StreamStatistics
                                 : UiScreen::StreamEmpty;
        }
    }

    // Mouse emulation state overlay timeout: decrement the remaining time and
    // clamp at 0. The overlay is active only while this timer is > 0.
    if (m_impl->mouseEmulationOverlayRemainingSeconds > 0.0f) {
        m_impl->mouseEmulationOverlayRemainingSeconds -= deltaSeconds;
        if (m_impl->mouseEmulationOverlayRemainingSeconds < 0.0f) {
            m_impl->mouseEmulationOverlayRemainingSeconds = 0.0f;
        }
    }
}

// ---------------------------------------------------------------------------
// Intent polling
// ---------------------------------------------------------------------------

bool UiManager::pollIntent(UiIntent& outIntent) {
    if (!m_impl->initialized) {
        return false;
    }

    if (m_impl->pendingIntent.type != UiIntentType::None) {
        outIntent = m_impl->pendingIntent;
        // Promote the follow-up intent (normally None) so an emitter that
        // needs two intents processed in order (Settings "Check for
        // Updates": commit via CloseSettings, then CheckForUpdates) is
        // delivered across consecutive polls.
        m_impl->pendingIntent = m_impl->followupIntent;
        m_impl->followupIntent = UiIntent();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// UI sound intent polling
// ---------------------------------------------------------------------------

UiSoundIntent UiManager::pollSoundIntent() {
    if (!m_impl->initialized) {
        return UiSoundIntent::None;
    }

    const UiSoundIntent intent = m_impl->pendingSoundIntent;
    m_impl->pendingSoundIntent = UiSoundIntent::None;
    return intent;
}

// ---------------------------------------------------------------------------
// Stream presentation screen helper
// ---------------------------------------------------------------------------

/// Returns true while the current screen is one of the stream presentation
/// screens (StreamExitHint / StreamEmpty / StreamStatistics).
bool UiManager::Impl::isStreamScreen() const {
    return screen == UiScreen::StreamExitHint ||
           screen == UiScreen::StreamEmpty ||
           screen == UiScreen::StreamStatistics;
}

// ---------------------------------------------------------------------------
// Settings auto-bitrate helpers
// ---------------------------------------------------------------------------

/// Recompute the working-copy bitrate from the current codec / resolution /
/// frame-rate selection. The auto-selected bitrate is the standard Moonlight
/// client value for the chosen specs (see StreamBitrateLut.h); the decoder
/// level is selected independently as the max of the resolution floor and the
/// bitrate requirement, so the configured level always covers the stream. The
/// user may still change the bitrate manually afterwards. An explicit
/// Custom selection is preserved across spec changes (the user picked a
/// specific value); the over-recommended warning still guides back.
void UiManager::Impl::applyAutoBitrate() {
    if (ui::isCustomBitrateIndex(settingsView.bitrateIndex)) {
        return;
    }
    settingsView.bitrateIndex = ui::autoBitrateIndexFor(
        settingsView.codecIndex,
        settingsView.resolutionIndex,
        settingsView.frameRateIndex,
        hevcAvailable);
}

/// Clamp the working-copy resolution to a codec-valid value. When the codec
/// resolves to HEVC, 720p is not a valid resolution (the SDK HEVC presets
/// start at 1080p), so it is forced to 1080p.
void UiManager::Impl::clampResolutionForCodec() {
    settingsView.resolutionIndex = ui::clampResolutionForCodec(
        settingsView.codecIndex,
        settingsView.resolutionIndex,
        hevcAvailable);
}

/// Apply one cycle step to the Settings row at `rowIndex` in the given
/// `direction` (+1 = forward/up, -1 = backward/down). Multi-option rows
/// (Resolution, Bitrate, Codec) roll over in both directions; two-option rows
/// are simple toggles (direction is irrelevant).
void UiManager::Impl::cycleSettingsRow(int rowIndex, int direction) {
    // Normalize the direction to exactly +1 or -1.
    const int step = (direction < 0) ? -1 : +1;

    switch (rowIndex) {
    case 0: {
        // Cycle resolution. 720p is skipped when the codec resolves to HEVC
        // (no HEVC 720p preset): the cycle is then 1080p <-> (4K if
        // available). Otherwise it is 720p -> 1080p -> (4K if available) ->
        // 720p. Left steps backward, Right steps forward; both roll over.
        if (!ui::resolution720AllowedForCodec(settingsView.codecIndex,
                                              hevcAvailable)) {
            // HEVC: 1080p <-> (4K if available). Two options: a toggle.
            if (fourKAvailable) {
                settingsView.resolutionIndex =
                    (settingsView.resolutionIndex == 2) ? 1 : 2;
            } else {
                settingsView.resolutionIndex = 1;
            }
        } else if (fourKAvailable) {
            // Three options: 720p(0) / 1080p(1) / 4K(2), roll over both ways.
            settingsView.resolutionIndex =
                (settingsView.resolutionIndex + step + 3) % 3;
        } else {
            // Two options: 720p(0) / 1080p(1). A toggle.
            settingsView.resolutionIndex =
                (settingsView.resolutionIndex == 0) ? 1 : 0;
        }
        // Auto-select the bitrate for the new resolution.
        applyAutoBitrate();
        break;
    }
    case 1:
        // Two options: 30 / 60 FPS. A toggle.
        settingsView.frameRateIndex =
            (settingsView.frameRateIndex == 0) ? 1 : 0;
        // Auto-select the bitrate for the new frame rate.
        applyAutoBitrate();
        break;
    case 2:
        // Cycle bitrate: 5 -> 10 -> 20 -> 40 -> 60 -> 80 -> Custom -> 5
        // (forward), and the reverse for backward. Manual override: the user
        // may pick any preset; selecting Custom and pressing Cross opens the
        // numpad to edit the Mbps value (see processInput).
        settingsView.bitrateIndex =
            (settingsView.bitrateIndex + step + 7) % 7;
        break;
    case 3:
        // Cycle codec: Auto -> AVC -> (HEVC if available) -> Auto (forward),
        // and the reverse for backward.
        if (hevcAvailable) {
            settingsView.codecIndex =
                (settingsView.codecIndex + step + 3) % 3;
        } else {
            // Two options: Auto / AVC. A toggle.
            settingsView.codecIndex =
                (settingsView.codecIndex == 0) ? 1 : 0;
        }
        // If the new codec resolves to HEVC, 720p is no longer valid: clamp
        // the resolution to 1080p, then auto-select the bitrate.
        clampResolutionForCodec();
        applyAutoBitrate();
        break;
    case 4:
        settingsView.quitAppOnStreamExit = !settingsView.quitAppOnStreamExit;
        break;
    case 5:
        settingsView.streamStatisticsEnabled = !settingsView.streamStatisticsEnabled;
        break;
    case 6:
        settingsView.presentationStyleIndex =
            (settingsView.presentationStyleIndex == 0) ? 1 : 0;
        presentationStyle =
            (settingsView.presentationStyleIndex == 0)
                ? ml::PresentationStyle::PlayStation
                : ml::PresentationStyle::Grid;
        break;
    case 7:
        settingsView.showQuitAppDialog = !settingsView.showQuitAppDialog;
        break;
    case 8:
        // Row 8 is "Check for Updates" (action handled on accept)
        break;
    case 9:
        settingsView.autoUpdateCheck = !settingsView.autoUpdateCheck;
        break;
    case 10:
        settingsView.muteHostSpeakers = !settingsView.muteHostSpeakers;
        break;
    case 11:
        settingsView.optimizeGameSettings = !settingsView.optimizeGameSettings;
        break;
    case 12: {
        static const int kDeadzones[] = { 0, 5, 8, 10, 15, 20 };
        const int numDeadzones = static_cast<int>(sizeof(kDeadzones) / sizeof(kDeadzones[0]));
        int currentIndex = 2; // Default 8%
        for (int i = 0; i < numDeadzones; ++i) {
            if (kDeadzones[i] == settingsView.stickDeadzonePercent) {
                currentIndex = i;
                break;
            }
        }
        currentIndex = (currentIndex + step + numDeadzones) % numDeadzones;
        settingsView.stickDeadzonePercent = kDeadzones[currentIndex];
        break;
    }
    case 13:
        settingsView.swapFaceButtons = !settingsView.swapFaceButtons;
        break;
    case 14:
        settingsView.gyroMotionEnabled = !settingsView.gyroMotionEnabled;
        break;
    case 15:
        // Two options: Pulse (one 80 ms Guide press per chord) / Hold
        // (Guide held while L1 + R1 + Options are held). A toggle.
        settingsView.guideChordModeIndex =
            (settingsView.guideChordModeIndex == 0) ? 1 : 0;
        break;
    case 16:
        settingsView.twoFingerGuide = !settingsView.twoFingerGuide;
        break;
    case 17:
    case 19:
    case 21:
    case 23:
        // Shortcut combo rows: capture starts on Accept; Left/Right do
        // nothing (the value is a held-button mask, not a cycle).
        break;
    case 18:
        // Exit passthrough: the host game sees the combo buttons too.
        settingsView.shortcutPassthrough[0] =
            !settingsView.shortcutPassthrough[0];
        break;
    case 20:
        // Guide passthrough.
        settingsView.shortcutPassthrough[1] =
            !settingsView.shortcutPassthrough[1];
        break;
    case 22:
        // Stats passthrough.
        settingsView.shortcutPassthrough[2] =
            !settingsView.shortcutPassthrough[2];
        break;
    case 24:
        // Mouse passthrough.
        settingsView.shortcutPassthrough[3] =
            !settingsView.shortcutPassthrough[3];
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Shortcut combo capture (Settings overlay)
// ---------------------------------------------------------------------------

void UiManager::Impl::resetShortcutCapture() {
    capture.reset();
    shortcutCaptureAction = -1;
    shortcutCaptureErrorValid = false;
}

void UiManager::Impl::beginShortcutCapture(int action) {
    if (action < 0 || action >= ml::kShortcutCount) {
        return;
    }
    capture.begin(static_cast<uint64_t>(sceKernelGetProcessTime()));
    shortcutCaptureAction = action;
    shortcutCaptureErrorValid = false;
}

void UiManager::Impl::updateShortcutCapture(uint32_t heldButtons) {
    if (!capture.active()) {
        return;
    }

    const uint64_t nowUs =
        static_cast<uint64_t>(sceKernelGetProcessTime());
    const uint32_t heldBefore = capture.held();
    const int action = shortcutCaptureAction;
    const ml::ShortcutCaptureStep step =
        capture.feed(heldButtons, nowUs, action,
                     settingsView.shortcutMasks);

    switch (step) {
    case ml::ShortcutCaptureStep::IdleCancel:
        // No button change for 5 s: full reset, no error.
        resetShortcutCapture();
        break;
    case ml::ShortcutCaptureStep::TooFew:
        // Too small: inline error, keep capturing (the state machine stays
        // armed and restarts its idle window from now).
        snprintf(shortcutCaptureError, sizeof(shortcutCaptureError),
                 "Hold at least 2 buttons");
        shortcutCaptureErrorValid = true;
        shortcutCaptureErrorUntilUs = nowUs + kShortcutCaptureErrorLingerUs;
        break;
    case ml::ShortcutCaptureStep::Duplicate: {
        // A combo identical to another action's is rejected; the captured
        // action keeps its old combo. shortcutCaptureAction stays set while
        // the error lingers so the message renders on that action's row.
        const int other = capture.duplicateOf();
        snprintf(shortcutCaptureError, sizeof(shortcutCaptureError),
                 "Already used by %s",
                 (other >= 0 && other < ml::kShortcutCount)
                     ? kShortcutActionNames[other]
                     : "?");
        shortcutCaptureErrorValid = true;
        shortcutCaptureErrorUntilUs = nowUs + kShortcutCaptureErrorLingerUs;
        break;
    }
    case ml::ShortcutCaptureStep::Commit:
        // Commit the released combo into the Settings working copy.
        settingsView.shortcutMasks[action] = capture.mask();
        resetShortcutCapture();
        break;
    case ml::ShortcutCaptureStep::None:
    default:
        // Still holding buttons: any change clears a stale error.
        if (capture.held() != heldBefore) {
            shortcutCaptureErrorValid = false;
        }
        break;
    }
}

} // namespace ui
