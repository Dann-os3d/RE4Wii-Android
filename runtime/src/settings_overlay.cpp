#include "netplay/game_layout.h"
#include "netplay_session.h"
#include "netplay_lobby.h"
#include "netplay_ui.h"
#include "settings_overlay.h"
#include "audio_backend.h"
#include "auto_save.h"
#include "aurora_events.h"
#include "controller_button_names.h"
#include "controller_mapping_wizard.h"
#include "input_bindings.h"
#include "keybinds.h"
#include "game_graphics_options.h"
#include "cheats.h"
#include "custom_cheats.h"
#include "game_tweaks.h"
#include "gecko/gecko_gate.h"
#include "macro/macro_gate.h"
#include "macro/macro_player.h"
#include "music_attenuation.h"
#include "runtime_config.h"
#include "display_settings.h"
#include <dolphin/gx/GXAurora.h>
#include "runtime_log.h"
#include "wii_remote_input.h"
#include "abi_bridge.h"
#include "det_clock.h"
#include "guest_interrupt_context.h"
#include "memory.h"
#include "remake_gate.h"
#include "minimap.h"
#include "crosshair.h"
#include "system_stats.h"
#include "host_suspend.h"
#include "netplay_start.h"
#include "virtual_remote.h"

#include <imgui.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_scancode.h>
#include <SDL3/SDL_timer.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <iostream>
#include <string>
#include <iterator>
#include <unordered_map>
#include <vector>
#include <string_view>
#include <utility>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <shellapi.h>
#endif

double VI_HLE_LockedDisplayPeriodMs();  // vi.cpp
void VI_HLE_SetOverlayTiming(bool enabled);
uint32_t VI_HLE_PresentedFramesTotal();
uint64_t VI_HLE_IdleNanosTotal();
void VI_HLE_PresentFrame(bool presentedXfb, bool paceToRetrace);
extern std::atomic_bool g_auroraFrameActive;  // vi.cpp

#include <dolphin/pad.h>

extern "C" void PAD_HLE_SetRumbleEnabled(bool enabled);
extern "C" void WPAD_HLE_SetRumbleEnabled(bool enabled);
extern "C" void WPAD_HLE_StopAllMotors();
#include <dolphin/vi.h>
#include <aurora/aurora.h>
#include <aurora/gfx.h>

extern "C" int g_gxFrameCount;

// Defined in runtime/src/hle/audio/ax_mix.cpp. That header is private to the HLE
// directory and is not on this target's include path.
namespace AxDspHle {
void SetMixWorkerEnabled(bool enabled);
}

namespace settings_overlay {
namespace {

const char* GraphicsApiDisplayName() {
    switch (aurora_get_backend()) {
    case BACKEND_D3D11: return "Direct3D 11";
    case BACKEND_D3D12: return "Direct3D 12";
    case BACKEND_METAL: return "Metal";
    case BACKEND_VULKAN: return "Vulkan";
    case BACKEND_OPENGL: return "OpenGL";
    case BACKEND_OPENGLES: return "OpenGL ES";
    case BACKEND_WEBGPU: return "WebGPU";
    case BACKEND_NULL: return "Null";
    case BACKEND_AUTO: return "Automatic";
    }
    return "Unknown";
}

bool g_topBarVisible = false;
bool g_exitPromptOpen = false;
bool g_rumbleEnabled = RuntimeConfigFile::RumbleEnabled(true);
int g_controllerPort = 0;
float g_resolutionScale = RuntimeConfigFile::ResolutionMultiplier(1.0f);
int g_audioVolumePercent = static_cast<int>(std::lround(RuntimeConfigFile::AudioVolume(1.0f) * 100.0f));
int g_musicVolumePercent = static_cast<int>(std::lround(RuntimeConfigFile::MusicVolume(1.0f) * 100.0f));
int g_soundEffectsVolumePercent =
    static_cast<int>(std::lround(RuntimeConfigFile::SoundEffectsVolume(1.0f) * 100.0f));
int g_uiVolumePercent = static_cast<int>(std::lround(RuntimeConfigFile::UiVolume(1.0f) * 100.0f));
int g_voicesVolumePercent = static_cast<int>(std::lround(RuntimeConfigFile::VoicesVolume(1.0f) * 100.0f));
bool g_audioMuted = RuntimeConfigFile::AudioMuted(false);
int32_t g_muteHotkey = RuntimeConfigFile::MuteHotkey(SDL_SCANCODE_BACKSLASH);
bool g_audioMixWorker = RuntimeConfigFile::AudioMixWorkerEnabled(true);
bool g_attenuateMusicWhenMediaPlays = RuntimeConfigFile::AttenuateMusicWhenMediaPlays(false);
int g_frameInterpolationMode = [] {
    // RE4_60FPS=1 (the launcher's 60 FPS switch): the game keeps its 30 fps logic and aurora draws
    // the frame between two game frames, so nothing that counts frames runs faster.
    if (const char* v = std::getenv("RE4_60FPS"); v != nullptr && (v[0] == '1' || v[0] == '2' || v[0] == '3')) {
        return 1;
    }
    switch (RuntimeConfigFile::FrameInterpolationFps(0)) {
    case 60:
        return 1;
    case 120:
        return 2;
    case 180:
        return 3;
    default:
        return 0;
    }
}();
int g_displayMode = [] {
    const std::string mode = RuntimeConfigFile::DisplayMode("windowed");
    if (mode == "borderless") {
        return static_cast<int>(AURORA_DISPLAY_MODE_BORDERLESS);
    }
    if (mode == "exclusive") {
        return static_cast<int>(AURORA_DISPLAY_MODE_EXCLUSIVE);
    }
    return static_cast<int>(AURORA_DISPLAY_MODE_WINDOWED);
}();
bool g_skipUnreadyPipelines = RuntimeConfigFile::SkipUnreadyPipelines(true);
bool g_disableCopyFilter = RuntimeConfigFile::DisableCopyFilter(true);
bool g_showFps = RuntimeConfigFile::ShowFps(false);  // off unless turned on
bool g_frameGraph = RuntimeConfigFile::FrameGraph(false);
std::atomic<uint32_t> g_overlayItems{RuntimeConfigFile::OverlayItems(settings_overlay::kOverlayDefault)};
// On unless Config.toml turns it off: without it a 30 fps game on a 60 Hz monitor shows frames for
// 1 or 3 refreshes instead of 2 (cutscene judder in a Windows recording, 2026-11-12).
std::atomic<bool> g_vsync{RuntimeConfigFile::VSync(true)};
#if defined(__APPLE__)
bool g_metalFxSpatialUpscaling = RuntimeConfigFile::MetalFxSpatialUpscaling(false);
#endif
uint32_t g_disabledPostProcessingPaths = RuntimeConfigFile::DisabledPostProcessingPaths(0);
std::array<int32_t, PAD_MAX_CONTROLLERS> g_configuredControllerIndices = [] {
    std::array<int32_t, PAD_MAX_CONTROLLERS> indices{};
    indices.fill(std::numeric_limits<int32_t>::min());
    return indices;
}();

using ControllerNames::kNativeButtons;
using ControllerNames::NativeButtonItem;
constexpr const auto& kControllerButtons = ControllerNames::kGameCubeButtons;

// Classic Controller Pro layout, indexed like kControllerButtons: the SNES-style
// diamond (A right, B bottom, X top, Y left) with digital bumpers driving the GC
// triggers and Z on Back/Select (the same home the NSO GC default gives it).
constexpr std::array<const char*, PAD_BUTTON_COUNT> kClassicProPreset = {
    "east",           // A
    "south",          // B
    "north",          // X
    "west",           // Y
    "start",          // Start
    "back",           // Z
    "left_shoulder",  // L
    "right_shoulder", // R
    "dpad_up", "dpad_down", "dpad_left", "dpad_right",
};

// PlayStation layout: bumpers drive the GC triggers, Z moves to Create/Share.
constexpr std::array<const char*, PAD_BUTTON_COUNT> kPlayStationPreset = {
    "south", "east", "west", "north", "start", "back",
    "left_shoulder", "right_shoulder",
    "dpad_up", "dpad_down", "dpad_left", "dpad_right",
};

struct ResolutionItem {
    const char* label;
    float scale;
};

using Clock = std::chrono::steady_clock;

constexpr auto kCursorAutoHideDelay = std::chrono::seconds(5);
Clock::time_point g_lastMouseActivity{Clock::now()};
bool g_cursorHidden = false;

constexpr std::array<std::string_view, 3> kDisplayModeConfigNames = {
    "windowed", "borderless", "exclusive",
};

uint64_t g_presentedFrame = 0;
std::atomic_bool g_strapInputAccepted = false;
std::atomic_uint64_t g_startupDismissFrame = UINT64_MAX;
constexpr uint64_t kStrapTransitionCoverFrames = 60;
std::atomic_bool g_bootShadersReady = false;
bool g_bootShaderNotice = false;
Clock::time_point g_bootShaderWaitStart{};
constexpr uint32_t kBootShaderNoticeThreshold = 100;
constexpr auto kBootShaderWaitLimit = std::chrono::minutes(3);

// Render heights: 1x is 480 lines in every aspect (DisplaySettings), the width follows the aspect.
constexpr std::array<ResolutionItem, 10> kResolutions = {{
    {"Auto (window size)", 0.0f}, {"0.5x (240p)", 0.5f}, {"0.75x (360p)", 0.75f}, {"1x (480p)", 1.0f},
    {"1.5x (720p)", 1.5f}, {"2x (960p)", 2.0f}, {"3x (1440p)", 3.0f}, {"4x (1920p)", 4.0f},
    {"6x (2880p)", 6.0f}, {"8x (3840p)", 8.0f},
}};

struct AspectItem {
    const char* label;
    int32_t mode;
};
constexpr std::array<AspectItem, 3> kAspects = {{
    {"Original 4:3", DisplaySettings::kAspect4x3},
    {"16:9", DisplaySettings::kAspect16x9},
    {"Fill Window", DisplaySettings::kAspectFill},
}};

constexpr std::array<uint32_t, 4> kFrameInterpolationTargetFps{0, 60, 120, 180};

bool IsHighResolutionScale(float scale) {
    return std::fabs(scale - 6.0f) < 0.001f || std::fabs(scale - 8.0f) < 0.001f;
}

bool IsHighFrameRateMode() {
    return kFrameInterpolationTargetFps[static_cast<size_t>(g_frameInterpolationMode)] > 60;
}

void SetResolutionScale(float scale) {
    g_resolutionScale = scale;
    DisplaySettings::Settings settings = DisplaySettings::Latest();
    settings.renderScale = scale;
    DisplaySettings::Request(settings);
    RuntimeConfigFile::SetResolutionMultiplier(scale);
}

void SetAspectMode(int32_t mode) {
    DisplaySettings::Settings settings = DisplaySettings::Latest();
    settings.aspect = mode;
    DisplaySettings::Request(settings);
    RuntimeConfigFile::SetAspectMode(mode);
}

void LimitResolutionForFrameRate() {
    if (IsHighFrameRateMode() && IsHighResolutionScale(g_resolutionScale)) {
        SetResolutionScale(4.0f);
    }
}

using ControllerNames::FindNativeButton;

uint32_t ConfiguredNativeButton(const NativeButtonItem& item, const std::string& token) {
    if (!PADIsAxisButton(item.nativeButton)) return item.nativeButton;
    const size_t separator = token.find('@');
    if (separator == std::string::npos) return item.nativeButton;
    uint32_t threshold = 0;
    const char* end = token.data() + token.size();
    const auto parsed = std::from_chars(token.data() + separator + 1, end, threshold);
    if (parsed.ec != std::errc{} || parsed.ptr != end || threshold < 1 || threshold > 100)
        return item.nativeButton;
    return PADAxisButtonIdentity(item.nativeButton) | (threshold << 8);
}

struct ControllerBindingPair {
    std::string primary;
    std::string secondary;
};


// Config values hold up to two comma-separated button names ("dpad_up" or
// "dpad_up,left_shoulder"); pressing either one counts as the GC button.
ControllerBindingPair SplitControllerBinding(const std::string& value) {
    const size_t comma = value.find(',');
    if (comma == std::string::npos) {
        return {ControllerNames::TrimToken(value), {}};
    }
    return {ControllerNames::TrimToken(value.substr(0, comma)), ControllerNames::TrimToken(value.substr(comma + 1))};
}

using ControllerNames::NativeButtonForValue;

std::string NativeBindingConfig(uint32_t binding) {
    std::string value = NativeButtonForValue(binding).configName;
    if (PADIsAxisButton(binding)) value += '@' + std::to_string(PADAxisButtonThreshold(binding));
    return value;
}


void PausedTick();
void PersistDisplayModeIfChanged();
std::atomic<bool> g_pausedByF10{false};  // the app's thread reads it too (OverlayHoldsPause)

// Android Settings' "Open" rows: packed (tab << 8) | subTab F10 opens on next (RequestPage), -1 = where it was.
std::atomic<int> g_requestedPage{-1};
// The app's old keyboard / mouse settings, moved once into Config.toml on the game thread (HandleEvents).
std::mutex g_importMutex;
std::optional<KeyboardMouseImport> g_pendingImport;

// F10 Settings open pauses the game: the game thread then only pumps events and draws the window
// (PausedTick). Not in network play, whose clock never stops, nor before the game shows.
void SetTopBarVisible(bool visible) {
    if (g_topBarVisible == visible) {
        return;
    }
    g_topBarVisible = visible;
    if (visible) VirtualRemote::ReleaseMouse();  // the pointer is needed in the window
    if (visible && !DetClock::Enabled() && !StartupScreenVisible()) {
        HostSuspend::RequestPauseWithTick(&PausedTick);
        g_pausedByF10 = true;
    } else if (!visible && g_pausedByF10) {
        g_pausedByF10 = false;
        HostSuspend::RequestResume();
    }
}

void ApplyConfiguredMappings() {
    for (uint32_t port = 0; port < PAD_MAX_CONTROLLERS; ++port) {
        const int32_t controllerIndex = PADGetIndexForPort(port);
        if (controllerIndex == g_configuredControllerIndices[port]) {
            continue;
        }
        g_configuredControllerIndices[port] = controllerIndex;
        if (controllerIndex < 0) {
            continue;
        }
        // The [controller] bindings are positional and shared by every port, so
        // they describe whatever pad the user set them up with (usually an Xbox
        // layout: a = south). A Wii U Pro Controller has a fixed, known layout
        // (A on the east position) that aurora already maps by name; applying
        // the shared bindings on top swaps A/B and X/Y. (Wii Remotes with any
        // extension never reach the PAD layer: the game reads them through KPAD.)
        if (WiiRemoteInput::KindForPort(port) == WiiRemoteInput::Kind::WiiUPro) {
            continue;
        }

        uint32_t count = 0;
        if (PADGetButtonMappings(port, &count) == nullptr || count != PAD_BUTTON_COUNT) {
            continue;
        }
        for (size_t i = 0; i < kControllerButtons.size(); ++i) {
            const auto& configured = RuntimeConfigFile::ControllerButton(i);
            if (!configured) {
                continue;
            }
            const ControllerBindingPair binding = SplitControllerBinding(*configured);
            if (const NativeButtonItem* native = FindNativeButton(binding.primary)) {
                PADSetButtonMapping(port, PADButtonMapping{ConfiguredNativeButton(*native, binding.primary), kControllerButtons[i].padButton});
            } else {
                RT_LOG(RT_TAG_CONFIG) << "Unknown controller." << kControllerButtons[i].configKey
                          << " button '" << binding.primary << "'" << std::endl;
            }
            uint32_t altNative = PAD_NATIVE_BUTTON_INVALID;
            if (!binding.secondary.empty()) {
                if (const NativeButtonItem* native = FindNativeButton(binding.secondary)) {
                    altNative = ConfiguredNativeButton(*native, binding.secondary);
                } else {
                    RT_LOG(RT_TAG_CONFIG) << "Unknown controller." << kControllerButtons[i].configKey
                              << " secondary button '" << binding.secondary << "'" << std::endl;
                }
            }
            PADSetAltButtonMapping(port, PADButtonMapping{altNative, kControllerButtons[i].padButton});
        }
    }
}

bool g_wiiRemotesEnabled = RuntimeConfigFile::WiiRemotesEnabled(true);
bool g_wiiContinuousScan = RuntimeConfigFile::WiiContinuousScanEnabled(false);

// Accelerometer readout and zero-point calibration for a bare remote / remote + Nunchuk.
void DrawWiiRemoteAccelerometer(uint32_t port) {
    ImGui::SeparatorText("Accelerometer");
    float sdlG[3] = {};
    float kpad[3] = {};
    if (WiiRemoteInput::ReadAccelDebug(port, sdlG, kpad)) {
        ImGui::Text("KPAD acc: x %+.2f  y %+.2f  z %+.2f g", kpad[0], kpad[1], kpad[2]);
        ImGui::TextDisabled("Flat, buttons up: (0, -1, 0). Sideways as a wheel: (1, 0, 0); z follows the turn.");
    } else {
        ImGui::TextDisabled("No accelerometer data yet.");
    }
    // SDL's read of the remote's calibration block often times out over Bluetooth
    // and it falls back to a nominal zero point, leaving a small per-axis bias;
    // measured here with the remote at rest.
    if (WiiRemoteInput::IsAccelCalibrating()) {
        ImGui::ProgressBar(WiiRemoteInput::AccelCalibrationProgress(), ImVec2(220.0f, 0.0f), "Hold still...");
    } else if (ImGui::Button("Calibrate (remote lying flat, buttons up)")) {
        WiiRemoteInput::StartAccelCalibration(port);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Put the remote down on a flat surface with the buttons facing up and do not touch it\n"
                          "for about two seconds. Corrects the steering offset of a remote held sideways.");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!RuntimeConfigFile::HasWiiAccelOffset() || WiiRemoteInput::IsAccelCalibrating());
    if (ImGui::Button("Clear calibration")) {
        WiiRemoteInput::ClearAccelCalibration();
    }
    ImGui::EndDisabled();
    if (const char* message = WiiRemoteInput::AccelCalibrationMessage()) {
        ImGui::TextWrapped("%s", message);
    } else if (RuntimeConfigFile::HasWiiAccelOffset()) {
        const std::array<double, 3> offset = RuntimeConfigFile::WiiAccelOffset();
        ImGui::TextDisabled("Stored offset: x %+.3f  y %+.3f  z %+.3f g", offset[0], offset[1], offset[2]);
    } else {
        ImGui::TextDisabled("Not calibrated (using SDL's zero point; see console.log for \"fallback accelerometer calibration\").");
    }
}

// Wii Remotes (Bluetooth) menu: driver switch, pairing help, continuous scanning and the port's controller kind.
void DrawWiiRemoteSettings(uint32_t selectedGamePort) {
    if (!ImGui::BeginMenu("Wii Remotes (Bluetooth)")) {
        return;
    }
    if (ImGui::Checkbox("Use Wii Remotes / Wii U Pro Controllers", &g_wiiRemotesEnabled)) {
        RuntimeConfigFile::SetWiiRemotesEnabled(g_wiiRemotesEnabled);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Takes effect on the next launch. Turn this off if you use a Mayflash DolphinBar.");
    }
    ImGui::TextDisabled("Pairing: Windows Settings > Bluetooth > Add device, then press 1+2");
    ImGui::TextDisabled("(or the red SYNC button) on the remote. Leave the PIN empty.");
    ImGui::TextDisabled("A remote that was paired before also needs to be turned on with 1+2/SYNC.");
    if (ImGui::Checkbox("Keep scanning for Wii Remotes (like Dolphin's Continuous Scanning)",
                        &g_wiiContinuousScan)) {
        RuntimeConfigFile::SetWiiContinuousScanEnabled(g_wiiContinuousScan);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("While no Wii controller is connected, re-check Bluetooth every 2 seconds so a\n"
                          "remote that dropped out (\"Communications with the controller have been\n"
                          "interrupted\") or was turned on after launch comes back by itself.");
    }
    // The driver hint is only read at launch, so a rescan after the user turned
    // the setting off would still re-enumerate Wii devices in this session.
    ImGui::BeginDisabled(!g_wiiRemotesEnabled);
    if (ImGui::Button("Rescan now")) {
        WiiRemoteInput::RescanNow();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (WiiRemoteInput::IsScanning()) {
        ImGui::TextDisabled("Scanning... (%u so far) - press 1+2 on the remote", WiiRemoteInput::ScanCount());
    } else {
        ImGui::TextDisabled("Not scanning");
    }
    ImGui::Separator();

    const WiiRemoteInput::Kind kind = WiiRemoteInput::KindForPort(selectedGamePort);
    ImGui::Text("Port %u: %s", static_cast<unsigned>(selectedGamePort + 1), WiiRemoteInput::KindLabel(kind));
    if (kind == WiiRemoteInput::Kind::RemoteWithClassic) {
        WiiRemoteInput::KpadSample sample;
        if (WiiRemoteInput::ReadKpadSample(selectedGamePort, sample)) {
            // WPAD_CL_BUTTON_* bits, in the game's own layout (no mapping involved).
            const auto held = [&](uint32_t bit, const char* on, const char* off) { return (sample.clHold & bit) ? on : off; };
            ImGui::Text("Classic: %s %s %s %s  %s %s  %s %s  %s %s  %s %s %s %s", held(0x0010, "A", "a"),
                        held(0x0040, "B", "b"), held(0x0008, "X", "x"), held(0x0020, "Y", "y"), held(0x2000, "L", "l"),
                        held(0x0200, "R", "r"), held(0x0080, "ZL", "zl"), held(0x0004, "ZR", "zr"),
                        held(0x0400, "PLUS", "plus"), held(0x1000, "MINUS", "minus"), held(0x0001, "UP", "up"),
                        held(0x4000, "DOWN", "down"), held(0x0002, "LEFT", "left"), held(0x8000, "RIGHT", "right"));
            ImGui::Text("Sticks: L %+.2f %+.2f (WPAD %+d %+d)  R %+.2f %+.2f (WPAD %+d %+d)", sample.clLStick[0],
                        sample.clLStick[1], static_cast<int>(sample.clLStickRaw[0]),
                        static_cast<int>(sample.clLStickRaw[1]), sample.clRStick[0], sample.clRStick[1],
                        static_cast<int>(sample.clRStickRaw[0]), static_cast<int>(sample.clRStickRaw[1]));
            ImGui::TextDisabled("Capitals = held. The game reads this Classic Controller through KPAD, as on the");
            ImGui::TextDisabled("console: its buttons mean what the game says they mean, no mapping applies.");
        }
    }
    if (kind == WiiRemoteInput::Kind::WiiUPro) {
        if (SDL_Gamepad* gamepad = SDL_GetGamepadFromPlayerIndex(static_cast<int>(selectedGamePort))) {
            // SDL's Wii driver posts the D-pad as joystick buttons 11-14 (the
            // SDL_GAMEPAD_BUTTON_DPAD_* values) while its default HIDAPI mapping
            // expects a hat, so SDL_GetGamepadButton never sees them; read the
            // joystick directly, like the fallback in aurora's PADRead does.
            SDL_Joystick* joystick = SDL_GetGamepadJoystick(gamepad);
            const auto rawButton = [&](int index) {
                return joystick != nullptr && SDL_GetJoystickButton(joystick, index);
            };
            ImGui::Text("Raw D-pad: %s %s %s %s", rawButton(SDL_GAMEPAD_BUTTON_DPAD_UP) ? "UP" : "up",
                        rawButton(SDL_GAMEPAD_BUTTON_DPAD_DOWN) ? "DOWN" : "down",
                        rawButton(SDL_GAMEPAD_BUTTON_DPAD_LEFT) ? "LEFT" : "left",
                        rawButton(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) ? "RIGHT" : "right");
            ImGui::Text("Raw face buttons: %s %s %s %s", rawButton(SDL_GAMEPAD_BUTTON_EAST) ? "A" : "a",
                        rawButton(SDL_GAMEPAD_BUTTON_SOUTH) ? "B" : "b", rawButton(SDL_GAMEPAD_BUTTON_NORTH) ? "X" : "x",
                        rawButton(SDL_GAMEPAD_BUTTON_WEST) ? "Y" : "y");
            ImGui::Text("Raw ZL/ZR: %d / %d (pressed above 0)",
                        SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER),
                        SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
            ImGui::TextDisabled("Capitals = held. If a button never turns to capitals while physically held,");
            ImGui::TextDisabled("that press is not reaching SDL at all (a driver-level issue, not a mapping one).");
            ImGui::TextDisabled("This pad uses Nintendo's own layout (a/b/x/y as labelled); the shared");
            ImGui::TextDisabled("button mapping above does not apply to it.");
        }
    }
    if (kind == WiiRemoteInput::Kind::Remote || kind == WiiRemoteInput::Kind::RemoteWithNunchuk ||
        kind == WiiRemoteInput::Kind::RemoteWithClassic) {
        DrawWiiRemoteAccelerometer(selectedGamePort);
    }

    ImGui::EndMenu();
}

const char* KeyBindingName(int scancode) {
    switch (scancode) {
    case PAD_KEY_MOUSE_LEFT: return "Mouse left";
    case PAD_KEY_MOUSE_RIGHT: return "Mouse right";
    case PAD_KEY_MOUSE_MIDDLE: return "Mouse middle";
    case PAD_KEY_MOUSE_X1: return "Mouse side 1";
    case PAD_KEY_MOUSE_X2: return "Mouse side 2";
    case PAD_KEY_INVALID: return "Unmapped";
    default:
        return scancode >= 0 && scancode < SDL_SCANCODE_COUNT
            ? SDL_GetScancodeName(static_cast<SDL_Scancode>(scancode)) : "Unknown";
    }
}

enum class RebindKind { KeyboardButton, KeyboardAxis, Controller, MuteHotkey, ClassicKey };
struct RebindState {
    bool active = false;
    bool openPopup = false;
    RebindKind kind{};
    uint32_t port = 0;
    uint16_t target = 0;
    bool secondary = false;
    SDL_JoystickID instance = 0;
    Clock::time_point deadline{};
    std::string label;
    std::array<bool, SDL_SCANCODE_COUNT> keys{};
    uint32_t mouse = 0;
    std::array<bool, SDL_GAMEPAD_BUTTON_COUNT> buttons{};
    std::array<bool, SDL_GAMEPAD_AXIS_COUNT> axesReady{};
} g_rebind;
std::string g_classicKeyNotice;  // says which action a key just left

// SDL's mouse buttons (bit 0 left, 1 middle, 2 right, 3 X1, 4 X2). Keyboard Keys also count the
// buttons Keybinds got from SetMouseButtons (0 left, 1 right, 2 middle): on Android the captured mouse
// reaches the runtime only that way.
uint32_t RebindMouseMask(RebindKind kind) {
    uint32_t mouse = SDL_GetMouseState(nullptr, nullptr);
    if (kind == RebindKind::ClassicKey) {
        const uint32_t held = Keybinds::MouseButtons();
        mouse |= ((held & 1u) ? SDL_BUTTON_LMASK : 0u) | ((held & 2u) ? SDL_BUTTON_RMASK : 0u) |
                 ((held & 4u) ? SDL_BUTTON_MMASK : 0u) | ((held & 8u) ? SDL_BUTTON_X1MASK : 0u) |
                 ((held & 16u) ? SDL_BUTTON_X2MASK : 0u);
    }
    return mouse;
}

void BeginRebind(RebindKind kind, uint16_t target, const char* label, bool secondary = false) {
    g_rebind = {};
    g_rebind.active = true;
    g_rebind.openPopup = true;
    g_rebind.kind = kind;
    g_rebind.port = static_cast<uint32_t>(g_controllerPort);
    g_rebind.target = target;
    g_rebind.secondary = secondary;
    g_rebind.label = label;
    g_rebind.deadline = Clock::now() + std::chrono::seconds(10);
    int count = 0;
    const bool* keys = SDL_GetKeyboardState(&count);
    std::copy_n(keys, std::min(count, static_cast<int>(g_rebind.keys.size())), g_rebind.keys.begin());
    g_rebind.mouse = RebindMouseMask(kind);
    const int index = PADGetIndexForPort(g_rebind.port);
    if (kind == RebindKind::Controller && index >= 0) {
        if (auto* pad = PADGetSDLGamepadForIndex(index)) {
            g_rebind.instance = SDL_GetGamepadID(pad);
            for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; ++i)
                g_rebind.buttons[i] = SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(i));
            for (int i = 0; i < SDL_GAMEPAD_AXIS_COUNT; ++i)
                g_rebind.axesReady[i] = std::abs(static_cast<int>(SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(i)))) < 8000;
        }
    }
}

void CompleteRebind(uint32_t value) {
    const auto& capture = g_rebind;
    if (capture.kind == RebindKind::Controller) {
        const int index = PADGetIndexForPort(capture.port);
        auto* pad = index >= 0 ? PADGetSDLGamepadForIndex(index) : nullptr;
        if (pad == nullptr || SDL_GetGamepadID(pad) != capture.instance) {
            g_rebind.active = false;
            return;
        }
        if (capture.secondary) PADSetAltButtonMapping(capture.port, {value, capture.target});
        else PADSetButtonMapping(capture.port, {value, capture.target});
        uint32_t count = 0, altCount = 0;
        auto* primary = PADGetButtonMappings(capture.port, &count);
        auto* alternate = PADGetAltButtonMappings(capture.port, &altCount);
        uint32_t primaryValue = PAD_NATIVE_BUTTON_INVALID, alternateValue = PAD_NATIVE_BUTTON_INVALID;
        for (uint32_t i = 0; i < count; ++i)
            if (primary[i].padButton == capture.target) primaryValue = primary[i].nativeButton;
        for (uint32_t i = 0; i < altCount; ++i)
            if (alternate[i].padButton == capture.target) alternateValue = alternate[i].nativeButton;
        std::string config = NativeBindingConfig(primaryValue);
        if (alternateValue != PAD_NATIVE_BUTTON_INVALID) config += ',' + NativeBindingConfig(alternateValue);
        for (size_t i = 0; i < kControllerButtons.size(); ++i)
            if (kControllerButtons[i].padButton == capture.target) RuntimeConfigFile::SetControllerButton(i, config);
    } else if (capture.kind == RebindKind::MuteHotkey) {
        g_muteHotkey = static_cast<int32_t>(value);
        RuntimeConfigFile::SetMuteHotkey(g_muteHotkey);
        g_rebind.active = false;
        return;
    } else if (capture.kind == RebindKind::ClassicKey) {
        const int scancode = static_cast<int32_t>(value) == PAD_KEY_INVALID ? 0 : static_cast<int>(value);
        const int slot = capture.secondary ? 1 : 0;
        const int moved = Keybinds::Bind(capture.target, slot, scancode);
        // CodeLabel, not SDL_GetScancodeName: mouse buttons are codes past SDL's scancodes.
        g_classicKeyNotice = moved < 0 ? std::string()
                                       : Keybinds::CodeLabel(scancode) + " moved from " +
                                             Keybinds::ActionName(moved) + " to " + capture.label + ".";
        g_rebind.active = false;
        return;
    } else if (capture.kind == RebindKind::KeyboardButton) {
        PADSetKeyButtonBinding(capture.port, {static_cast<int32_t>(value), capture.target});
    } else {
        PADSetKeyAxisBinding(capture.port, {static_cast<int32_t>(value), capture.target, 1});
    }
    PADSerializeMappings();
    g_rebind.active = false;
}

void DrawRebindPrompt() {
    if (g_rebind.openPopup) {
        ImGui::OpenPopup("Rebind input");
        g_rebind.openPopup = false;
    }
    if (!ImGui::BeginPopupModal("Rebind input", &g_rebind.active, ImGuiWindowFlags_AlwaysAutoResize)) {
        g_rebind.active = false;
        return;
    }
    if (g_rebind.active) {
        ImGui::Text("Rebind: %s", g_rebind.label.c_str());
        ImGui::TextUnformatted(g_rebind.kind == RebindKind::Controller
            ? "Press a controller button, pull a trigger, or move a stick."
            : g_rebind.kind == RebindKind::MuteHotkey
                ? "Press a keyboard key."
                : "Press a keyboard key or click a mouse button.");
        ImGui::TextUnformatted("Release any held input first. Backspace or Delete clears the mapping.");
        ImGui::TextUnformatted(g_rebind.kind == RebindKind::ClassicKey
            ? "Escape can be bound. F10, F11 and the mute key are reserved."
            : "Escape can be bound. F10 is reserved for settings.");
        const float remaining = std::chrono::duration<float>(g_rebind.deadline - Clock::now()).count();
        ImGui::Text("Unmapped in %d seconds", std::max(0, static_cast<int>(std::ceil(remaining))));
        const bool clear = ImGui::Button("Clear mapping");
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) g_rebind.active = false;
        // UI clicks must not become mouse bindings (buttons activate on release).
        const bool overControl = ImGui::IsAnyItemHovered();
        if (g_rebind.active && (clear || remaining <= 0.0f)) {
            CompleteRebind(g_rebind.kind == RebindKind::Controller ? PAD_NATIVE_BUTTON_DISABLED
                                                                  : static_cast<uint32_t>(PAD_KEY_INVALID));
        } else if (g_rebind.active && SDL_GetKeyboardFocus() != nullptr && g_rebind.kind != RebindKind::Controller) {
            int count = 0;
            const bool* keys = SDL_GetKeyboardState(&count);
            for (int i = 1; i < std::min(count, static_cast<int>(SDL_SCANCODE_COUNT)) && g_rebind.active; ++i) {
                const bool reserved = i == SDL_SCANCODE_F10 ||
                    (g_rebind.kind == RebindKind::ClassicKey && (i == SDL_SCANCODE_F11 || i == g_muteHotkey));
                if (keys[i] && !g_rebind.keys[i] && !reserved) CompleteRebind(i);
                g_rebind.keys[i] = keys[i];
            }
            // Keyboard Keys take mouse buttons too (Keybinds "Mouse Left" ...), as 1.2's Java Keyboard
            // Keys did (KBM report 11-26).
            const uint32_t mouse = RebindMouseMask(g_rebind.kind);
            for (int i = 1; i <= 5 && g_rebind.active; ++i) {
                if (overControl || g_rebind.kind == RebindKind::MuteHotkey ||
                    (mouse & ~g_rebind.mouse & (1u << (i - 1))) == 0) {
                    continue;
                }
                if (g_rebind.kind == RebindKind::ClassicKey) {
                    // SDL button i: 1 left, 2 middle, 3 right, 4 X1, 5 X2.
                    static constexpr int kKeybindsButton[6] = {0, 0, 2, 1, 3, 4};
                    CompleteRebind(static_cast<uint32_t>(Keybinds::MouseCode(kKeybindsButton[i])));
                } else {
                    CompleteRebind(static_cast<uint32_t>(-i - 1));
                }
            }
            g_rebind.mouse = mouse;
        } else if (g_rebind.active && SDL_GetKeyboardFocus() != nullptr && g_rebind.kind == RebindKind::Controller) {
            auto* pad = SDL_GetGamepadFromID(g_rebind.instance);
            if (pad != nullptr) {
                for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT && g_rebind.active; ++i) {
                    const bool pressed = SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(i));
                    if (pressed && !g_rebind.buttons[i]) CompleteRebind(i);
                    g_rebind.buttons[i] = pressed;
                }
                for (int i = 0; i < SDL_GAMEPAD_AXIS_COUNT && g_rebind.active; ++i) {
                    const int value = SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(i));
                    if (std::abs(value) < 8000) g_rebind.axesReady[i] = true;
                    if (g_rebind.axesReady[i] && std::abs(value) >= 16384)
                        CompleteRebind(PADEncodeAxisButton(i, value < 0));
                }
            }
        }
    }
    if (!g_rebind.active) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void DrawKeyBinding(const char* label, int scancode, RebindKind kind, uint16_t target,
                    float width = 220.0f) {
    const std::string caption = std::string(KeyBindingName(scancode)) + "##binding";
    if (ImGui::Button(caption.c_str(), ImVec2(width, 0.0f))) BeginRebind(kind, target, label);
    ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::TextUnformatted(label);

}

bool DrawKeyboardSettings(uint32_t port) {
    uint32_t count = 0;
    auto* buttons = PADGetKeyButtonBindings(port, &count);
    bool enabled = buttons != nullptr;
    bool usePreset = false;
    if (ImGui::Checkbox("Keyboard and mouse", &enabled)) {
        PADSetKeyboardActive(port, enabled);
        PADSerializeMappings();
        buttons = PADGetKeyButtonBindings(port, &count);
        usePreset = enabled && std::all_of(buttons, buttons + count, [](const auto& binding) {
            return binding.scancode == PAD_KEY_INVALID;
        });
    }
    if (!enabled) return false;
    ImGui::TextDisabled("Replaces the gamepad on this port. F10 opens settings.");
    if (ImGui::Button("Use WASD + mouse preset") || usePreset) {
        const std::array<int, PAD_BUTTON_COUNT> keys = {
            PAD_KEY_MOUSE_LEFT, SDL_SCANCODE_SPACE, SDL_SCANCODE_E, SDL_SCANCODE_Q,
            SDL_SCANCODE_RETURN, PAD_KEY_MOUSE_MIDDLE, SDL_SCANCODE_LSHIFT, PAD_KEY_MOUSE_RIGHT,
            SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
        };
        for (size_t i = 0; i < keys.size(); ++i)
            PADSetKeyButtonBinding(port, {keys[i], kControllerButtons[i].padButton});
        const std::array<int, PAD_AXIS_COUNT> axes = {
            SDL_SCANCODE_D, SDL_SCANCODE_A, SDL_SCANCODE_W, SDL_SCANCODE_S,
            SDL_SCANCODE_L, SDL_SCANCODE_J, SDL_SCANCODE_I, SDL_SCANCODE_K,
            SDL_SCANCODE_LSHIFT, PAD_KEY_MOUSE_RIGHT,
        };
        uint32_t axisCount = 0;
        auto* mappings = PADGetKeyAxisBindings(port, &axisCount);
        for (uint32_t i = 0; i < axisCount; ++i)
            PADSetKeyAxisBinding(port, {axes[i], mappings[i].padAxis, 1});
        PADSerializeMappings();
    }
    ImGui::SeparatorText("Button mapping");
    for (uint32_t i = 0; i < count; ++i) {
        int key = buttons[i].scancode;
        ImGui::PushID(static_cast<int>(i));
        ImGui::SetNextItemWidth(220.0f);
        DrawKeyBinding(PADGetButtonName(buttons[i].padButton), key, RebindKind::KeyboardButton, buttons[i].padButton);
        ImGui::PopID();
    }
    ImGui::SeparatorText("Stick and trigger mapping");
    uint32_t axisCount = 0;
    auto* axes = PADGetKeyAxisBindings(port, &axisCount);
    for (uint32_t i = 0; i < axisCount; ++i) {
        int key = axes[i].scancode;
        ImGui::PushID(static_cast<int>(count + i));
        const char* direction = PADGetAxisDirectionLabel(axes[i].padAxis);
        const std::string label = std::string(PADGetAxisName(axes[i].padAxis)) + " " +
                                  (direction != nullptr ? direction : "");
        ImGui::SetNextItemWidth(220.0f);
        DrawKeyBinding(label.c_str(), key, RebindKind::KeyboardAxis, axes[i].padAxis);
        ImGui::PopID();
    }
    return true;
}

// The keyboard's Classic Controller for player 1 (virtual_remote), which stands aside while a
// port has "Keyboard and mouse" on.
void DrawClassicKeyboardSettings() {
    ImGui::SeparatorText("Keyboard (Classic Controller)");
    bool keyboardOnAPort = false;
    for (uint32_t port = 0; port < PAD_MAX_CONTROLLERS; ++port) {
        uint32_t count = 0;
        keyboardOnAPort = keyboardOnAPort || PADGetKeyButtonBindings(port, &count) != nullptr;
    }
    if (keyboardOnAPort) {
        ImGui::TextDisabled("Keyboard and mouse is on, so these keys apply once it is off.");
        if (ImGui::Button("Turn off Keyboard and mouse")) {
            for (uint32_t port = 0; port < PAD_MAX_CONTROLLERS; ++port) {
                PADSetKeyboardActive(port, false);
            }
            PADSerializeMappings();
        }
    }
    ImGui::TextDisabled("Click a binding, then press a key. No key for 10 seconds clears it.");
    if (ImGui::Button("Reset to defaults")) {
        Keybinds::ResetDefaults();
        g_classicKeyNotice.clear();
    }
    // Always one line, so the rows below stay where they are when a notice comes and goes.
    ImGui::TextDisabled("%s", g_classicKeyNotice.empty() ? " " : g_classicKeyNotice.c_str());
    const ImGuiStyle& style = ImGui::GetStyle();
    const float bindingWidth = ImGui::CalcTextSize("Keypad Enter").x + style.FramePadding.x * 2.0f;
    const float orWidth = ImGui::CalcTextSize("or").x + style.ItemSpacing.x * 2.0f;
    const float labelX = ImGui::GetCursorPosX() + bindingWidth * 2.0f + orWidth + style.ItemInnerSpacing.x;
    for (int action = 0; action < Keybinds::kActionCount; ++action) {
        const char* name = Keybinds::ActionName(action);
        const auto target = static_cast<uint16_t>(action);
        ImGui::PushID(action + 3000);
        const std::string primary = Keybinds::KeyName(action, 0) + "##primary";
        if (ImGui::Button(primary.c_str(), ImVec2(bindingWidth, 0.0f))) {
            BeginRebind(RebindKind::ClassicKey, target, name);
        }
        ImGui::SameLine();
        const std::string secondKey = Keybinds::KeyName(action, 1);
        if (secondKey == "None") {
            if (ImGui::SmallButton("+")) {
                BeginRebind(RebindKind::ClassicKey, target, name, true);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Add a second key; pressing either one works");
            }
        } else {
            ImGui::TextUnformatted("or");
            ImGui::SameLine();
            const std::string alternate = secondKey + "##alt";
            if (ImGui::Button(alternate.c_str(), ImVec2(bindingWidth, 0.0f))) {
                BeginRebind(RebindKind::ClassicKey, target, name, true);
            }
        }
        ImGui::SameLine(labelX);
        ImGui::TextUnformatted(name);
        ImGui::PopID();
    }
}

// Controller settings menu: port selection, controller assignment and button mapping.
int ExpressionResizeCallback(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* text = static_cast<std::string*>(data->UserData);
        text->resize(static_cast<size_t>(data->BufTextLen));
        data->Buf = text->data();
    }
    return 0;
}

void DrawExpressionSettings() {
    ImGui::SeparatorText("Expressions (Dolphin syntax)");
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 440.0f);
    ImGui::TextDisabled(
        "Optional. An expression overrides nothing: its result is combined with the "
        "button mapping above. Operators ! & | ^ and functions if, min, max, clamp, "
        "timer, toggle, hold, tap, pulse, smooth, deadzone behave as they do in Dolphin.");
    ImGui::PopTextWrapPos();

    static std::array<std::string, InputBindings::kControls.size()> errors;
    static std::array<std::string, InputBindings::kControls.size()> buffers;
    static std::string importStatus;
    static int loadedPort = -1;
    static bool reloadBuffers = true;
    const auto port = static_cast<uint32_t>(g_controllerPort);

    if (loadedPort != g_controllerPort || reloadBuffers) {
        for (size_t i = 0; i < buffers.size(); ++i) {
            buffers[i] = InputBindings::GetExpression(port, i);
        }
        errors.fill(std::string());
        loadedPort = g_controllerPort;
        reloadBuffers = false;
    }

    if (ImGui::Button("Import from Dolphin")) {
        const std::string path = InputBindings::DefaultDolphinConfigPath();
        std::string summary;
        std::string error;
        if (InputBindings::ImportDolphinConfig(path, g_controllerPort + 1, port, summary, error) < 0) {
            importStatus = error;
        } else {
            importStatus = summary;
            errors.fill(std::string());
            reloadBuffers = true;
        }
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Reads [GCPad%d] from %%APPDATA%%\\Dolphin Emulator\\Config\\GCPadNew.ini,\n"
                          "or GCPadNew.ini next to the executable.", g_controllerPort + 1);
    }
    if (!importStatus.empty()) {
        ImGui::TextDisabled("%s", importStatus.c_str());
    }

    for (size_t i = 0; i < InputBindings::kControls.size(); ++i) {
        ImGui::PushID(static_cast<int>(i) + 2000);
        std::string& text = buffers[i];
        ImGui::SetNextItemWidth(300.0f);
        if (ImGui::InputText(InputBindings::kControls[i].label, text.data(), text.capacity() + 1,
                             ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackResize,
                             ExpressionResizeCallback, &text)) {
            std::string error;
            errors[i] = InputBindings::SetExpression(port, i, text, error) ? std::string() : error;
        }
        if (InputBindings::IsActive(port, i)) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "active");
        }
        if (!errors[i].empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.3f, 1.0f), "%s", errors[i].c_str());
        }
        ImGui::PopID();
    }
}

void DrawControllerSettings(bool classicKeyboard = true) {
    for (int port = 0; port < PAD_MAX_CONTROLLERS; ++port) {
        const std::string label = "Port " + std::to_string(port + 1);
        ImGui::RadioButton(label.c_str(), &g_controllerPort, port);
        if (port + 1 < PAD_MAX_CONTROLLERS) {
            ImGui::SameLine();
        }
    }

    ImGui::Separator();
    const uint32_t selectedGamePort = static_cast<uint32_t>(g_controllerPort);
    const bool keyboardOnPort = DrawKeyboardSettings(selectedGamePort);
    if (classicKeyboard && selectedGamePort == 0) {
        DrawClassicKeyboardSettings();
    }
    if (keyboardOnPort) {
        return;
    }
    ImGui::Separator();
    const char* currentName = PADGetName(selectedGamePort);
    ImGui::Text("Assigned: %s", currentName != nullptr ? currentName : "None");
    if (ImGui::MenuItem("Unassign controller")) {
        PADClearPort(selectedGamePort);
        g_configuredControllerIndices.fill(std::numeric_limits<int32_t>::min());
    }
    ImGui::Separator();
    controller_mapping_wizard::DrawSetupList();
    DrawWiiRemoteSettings(selectedGamePort);
    const uint32_t controllerCount = PADCount();
    if (controllerCount == 0) {
        ImGui::TextDisabled("No controller connected");
        return;
    }

    if (ImGui::BeginMenu("Assign connected controller")) {
        for (uint32_t index = 0; index < controllerCount; ++index) {
            const char* name = PADGetNameForControllerIndex(index);
            ImGui::PushID(static_cast<int>(index));
            if (ImGui::MenuItem(name != nullptr ? name : "Unknown controller")) {
                PADSetPortForIndex(index, selectedGamePort);
                g_configuredControllerIndices.fill(std::numeric_limits<int32_t>::min());
                ApplyConfiguredMappings();
            }
            ImGui::PopID();
        }
        ImGui::EndMenu();
    }

    uint32_t mappingCount = 0;
    PADButtonMapping* mappings = PADGetButtonMappings(static_cast<uint32_t>(g_controllerPort), &mappingCount);
    if (mappings == nullptr || mappingCount != PAD_BUTTON_COUNT) {
        ImGui::TextDisabled("Assign a controller to edit its buttons");
        return;
    }

    uint32_t altMappingCount = 0;
    PADButtonMapping* altMappings =
        PADGetAltButtonMappings(static_cast<uint32_t>(g_controllerPort), &altMappingCount);

    const auto writeBinding = [](size_t index, uint32_t primaryNative, uint32_t altNative) {
        std::string value = NativeBindingConfig(primaryNative);
        if (altNative != PAD_NATIVE_BUTTON_INVALID) {
            value += ',';
            value += NativeBindingConfig(altNative);
        }
        RuntimeConfigFile::SetControllerButton(index, value);
    };

    // Which rows show the second-binding combo without one being bound yet;
    // reset when the user switches ports so a stale "+" click doesn't linger.
    static std::array<bool, PAD_BUTTON_COUNT> altRowExpanded{};
    static int altRowExpandedPort = -1;
    if (altRowExpandedPort != g_controllerPort) {
        altRowExpandedPort = g_controllerPort;
        altRowExpanded.fill(false);
    }

    ImGui::SeparatorText("Presets");
    if (ImGui::Button("GameCube")) {
        const uint32_t port = static_cast<uint32_t>(g_controllerPort);
        PADRestoreDefaultMapping(port);
        uint32_t restoredCount = 0;
        if (PADButtonMapping* restored = PADGetButtonMappings(port, &restoredCount)) {
            for (size_t i = 0; i < kControllerButtons.size(); ++i) {
                const auto it = std::find_if(restored, restored + restoredCount, [&](const PADButtonMapping& mapping) {
                    return mapping.padButton == kControllerButtons[i].padButton;
                });
                if (it != restored + restoredCount) {
                    RuntimeConfigFile::SetControllerButton(i, NativeButtonForValue(it->nativeButton).configName);
                }
            }
        }
        altRowExpanded.fill(false);
        PADSerializeMappings();
        mappings = PADGetButtonMappings(port, &mappingCount);
    }
    const auto applyPreset = [&](const std::array<const char*, PAD_BUTTON_COUNT>& preset) {
        const uint32_t port = static_cast<uint32_t>(g_controllerPort);
        for (size_t i = 0; i < kControllerButtons.size(); ++i) {
            if (const NativeButtonItem* native = FindNativeButton(preset[i])) {
                PADSetButtonMapping(port, PADButtonMapping{native->nativeButton, kControllerButtons[i].padButton});
                PADSetAltButtonMapping(port,
                                       PADButtonMapping{PAD_NATIVE_BUTTON_INVALID, kControllerButtons[i].padButton});
                RuntimeConfigFile::SetControllerButton(i, preset[i]);
            }
        }
        altRowExpanded.fill(false);
        PADSerializeMappings();
        mappings = PADGetButtonMappings(port, &mappingCount);
    };

    ImGui::SameLine();
    if (ImGui::Button("Classic Controller Pro")) {
        applyPreset(kClassicProPreset);
    }
    ImGui::SameLine();
    if (ImGui::Button("PlayStation")) {
        applyPreset(kPlayStationPreset);
    }

    ImGui::SeparatorText("Button mapping");
    ImGui::TextDisabled("LT / L2 = left trigger. RT / R2 = right trigger.");
    ImGui::TextDisabled("LB / L1 = left shoulder. RB / R1 = right shoulder.");
    ImGui::TextDisabled("Click a binding, then press an input. No input for 10 seconds clears it.");
    const float bindingWidth = ImGui::CalcTextSize("Right shoulder (RB / R1)").x +
                               ImGui::GetFrameHeight() + ImGui::GetStyle().FramePadding.x * 2.0f;
    for (size_t i = 0; i < kControllerButtons.size(); ++i) {
        auto mappingIt = std::find_if(mappings, mappings + mappingCount, [&](const PADButtonMapping& mapping) {
            return mapping.padButton == kControllerButtons[i].padButton;
        });
        if (mappingIt == mappings + mappingCount) {
            continue;
        }
        PADButtonMapping* altIt = nullptr;
        if (altMappings != nullptr && altMappingCount == PAD_BUTTON_COUNT) {
            const auto it = std::find_if(altMappings, altMappings + altMappingCount, [&](const PADButtonMapping& mapping) {
                return mapping.padButton == kControllerButtons[i].padButton;
            });
            if (it != altMappings + altMappingCount) {
                altIt = it;
            }
        }

        const NativeButtonItem& current = NativeButtonForValue(mappingIt->nativeButton);
        ImGui::PushID(static_cast<int>(i));
        const auto drawThreshold = [&](PADButtonMapping* mapping, bool secondary) {
            if (!PADIsAxisButton(mapping->nativeButton)) return;
            int threshold = static_cast<int>(PADAxisButtonThreshold(mapping->nativeButton));
            ImGui::SetNextItemWidth(bindingWidth);
            if (ImGui::SliderInt(secondary ? "##altThreshold" : "##primaryThreshold", &threshold,
                                 1, 100, "Threshold: %d%%", ImGuiSliderFlags_AlwaysClamp)) {
                const PADButtonMapping updated = {
                    PADAxisButtonIdentity(mapping->nativeButton) | (static_cast<uint32_t>(threshold) << 8),
                    mapping->padButton,
                };
                if (secondary) PADSetAltButtonMapping(selectedGamePort, updated);
                else PADSetButtonMapping(selectedGamePort, updated);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                writeBinding(i, mappingIt->nativeButton,
                             altIt != nullptr ? altIt->nativeButton : PAD_NATIVE_BUTTON_INVALID);
                PADSerializeMappings();
            }
        };
        ImGui::BeginGroup();
        ImGui::SetNextItemWidth(bindingWidth);
        const std::string primaryCaption = std::string(current.label) + "##primary";
        if (ImGui::Button(primaryCaption.c_str(), ImVec2(bindingWidth, 0.0f))) {
            BeginRebind(RebindKind::Controller, kControllerButtons[i].padButton, kControllerButtons[i].label);
        }
        drawThreshold(mappingIt, false);
        ImGui::EndGroup();
        if (altIt != nullptr) {
            const bool altBound = altIt->nativeButton != PAD_NATIVE_BUTTON_INVALID;
            if (!altBound && !altRowExpanded[i]) {
                ImGui::SameLine();
                if (ImGui::SmallButton("+")) {
                    altRowExpanded[i] = true;
                    BeginRebind(RebindKind::Controller, kControllerButtons[i].padButton, kControllerButtons[i].label, true);
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Add a second binding; pressing either one works");
                }
            } else {
                ImGui::SameLine();
                ImGui::TextUnformatted("or");
                ImGui::SameLine();
                ImGui::BeginGroup();
                const char* altLabel = altBound ? NativeButtonForValue(altIt->nativeButton).label : "None";
                ImGui::SetNextItemWidth(bindingWidth);
                const std::string altCaption = std::string(altLabel) + "##alt";
                if (ImGui::Button(altCaption.c_str(), ImVec2(bindingWidth, 0.0f))) {
                    BeginRebind(RebindKind::Controller, kControllerButtons[i].padButton, kControllerButtons[i].label, true);
                }
                drawThreshold(altIt, true);
                ImGui::EndGroup();
            }
        }
        ImGui::SameLine();
        ImGui::TextUnformatted(kControllerButtons[i].label);
        ImGui::PopID();
    }
    DrawExpressionSettings();
}

// LAN Play: this PC's addresses for other players, and the devices asked for rooms directly
// (Tailscale doesn't carry broadcasts; netplay_lobby.h). Peers from `tailscale status` are asked
// anyway; this is for typing in a device's Tailscale name or address by hand.
void DrawLanPlaySettings() {
    static std::vector<std::string> ownAddresses;
    static uint64_t ownAddressesAt = 0;
    if (ownAddressesAt == 0 || SDL_GetTicks() - ownAddressesAt > 2000) {
        ownAddresses = NetplayLobby::OwnAddresses();
        ownAddressesAt = SDL_GetTicks();
    }
    ImGui::TextUnformatted("Rooms are found on your Wi-Fi by themselves, and over Tailscale through");
    ImGui::TextUnformatted("the devices in `tailscale status` and the ones below.");
    ImGui::Separator();
    ImGui::TextUnformatted("This PC (tell other players one of these):");
    for (const auto& address : ownAddresses) {
        ImGui::BulletText("%s%s", address.c_str(), address.rfind("100.", 0) == 0 ? "  (Tailscale)" : "");
    }
    ImGui::Separator();
    ImGui::TextUnformatted("Devices asked for rooms directly:");
    const auto known = NetplayLobby::KnownDevices();
    if (known.empty()) {
        ImGui::TextDisabled("none yet: playing together adds them");
    }
    for (const auto& device : known) {
        ImGui::PushID(device.c_str());
        if (ImGui::SmallButton("Remove")) {
            NetplayLobby::RemoveKnownDevice(device);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted(device.c_str());
        ImGui::PopID();
    }
    static char entry[128] = {};
    static std::string result;
    ImGui::SetNextItemWidth(260.0f);
    const bool submitted = ImGui::InputTextWithHint("##add-device", "Tailscale name or address", entry, sizeof(entry),
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if ((ImGui::Button("Add") || submitted) && entry[0] != '\0') {
        result = NetplayLobby::AddKnownDevice(entry) ? std::string("Added ") + entry : "Already in the list, or not a name";
        entry[0] = '\0';
    }
    if (!result.empty()) {
        ImGui::TextDisabled("%s", result.c_str());
    }
}

void DrawGraphicsSettings() {
    g_displayMode = static_cast<int>(aurora_get_display_mode());
    // The aspect (original 4:3, 16:9, fill) lives in the Aspect menu (DisplaySettings).
    struct EffectFlag {
        const char* label;
        uint32_t flag;
    };
    static constexpr std::array<EffectFlag, 1> kEffectFlags = {{
        {"Disable bloom", 0x10u},
    }};

    for (const auto& effect : kEffectFlags) {
        bool disabled = (g_disabledPostProcessingPaths & effect.flag) != 0;
        if (ImGui::Checkbox(effect.label, &disabled)) {
            if (disabled) {
                g_disabledPostProcessingPaths |= effect.flag;
            } else {
                g_disabledPostProcessingPaths &= ~effect.flag;
            }
            RuntimeGameGraphicsOptions::SetDisabledPostProcessingPaths(g_disabledPostProcessingPaths);
            RuntimeConfigFile::SetDisabledPostProcessingPaths(g_disabledPostProcessingPaths);
        }
    }
    ImGui::TextDisabled("Applied when the next scene renderer is created.");
    ImGui::Separator();
    static constexpr const char* kDisplayModes[] = {
        "Windowed",
        "Borderless fullscreen",
        "Exclusive fullscreen",
    };
    if (ImGui::Combo("Display mode", &g_displayMode, kDisplayModes, static_cast<int>(std::size(kDisplayModes)))) {
        const auto mode = static_cast<AuroraDisplayMode>(g_displayMode);
        aurora_set_display_mode(mode);
        const AuroraDisplayMode activeMode = aurora_get_display_mode();
        if (activeMode == mode) {
            RuntimeConfigFile::SetDisplayMode(std::string(kDisplayModeConfigNames[static_cast<size_t>(g_displayMode)]));
        } else {
            g_displayMode = static_cast<int>(activeMode);
        }
    }
    if (g_displayMode == AURORA_DISPLAY_MODE_EXCLUSIVE) {
        ImGui::TextDisabled(
            "Requests the closest native-resolution display mode to the output frame "
            "rate (60 Hz, or the frame interpolation target).");
    }
    constexpr std::array<const char*, 4> kFrameInterpolationModes{
        "Off", "60 FPS", "120 FPS", "180 FPS",
    };
    const char* currentFrameInterpolationMode =
        kFrameInterpolationModes[static_cast<size_t>(g_frameInterpolationMode)];
    bool frameInterpolationModeChanged = false;
    if (ImGui::BeginCombo("Frame interpolation (experimental)", currentFrameInterpolationMode)) {
        for (int mode = 0; mode < static_cast<int>(kFrameInterpolationModes.size()); ++mode) {
            const bool selected = g_frameInterpolationMode == mode;
            if (ImGui::Selectable(kFrameInterpolationModes[static_cast<size_t>(mode)], selected)) {
                g_frameInterpolationMode = mode;
                frameInterpolationModeChanged = true;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (frameInterpolationModeChanged) {
        const uint32_t targetFps = kFrameInterpolationTargetFps[static_cast<size_t>(g_frameInterpolationMode)];
        aurora_set_frame_interpolation_fps(targetFps);
        RuntimeConfigFile::SetFrameInterpolationFps(targetFps);
        LimitResolutionForFrameRate();
        if (aurora_get_display_mode() == AURORA_DISPLAY_MODE_EXCLUSIVE) {
            // Re-apply exclusive mode so the display refresh tracks the new target.
            aurora_set_display_mode(AURORA_DISPLAY_MODE_EXCLUSIVE);
        }
    }
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 380.0f);
    ImGui::TextDisabled("Frame interpolation is experimental, you might find visual artifacts");
    ImGui::PopTextWrapPos();
#if defined(__APPLE__)
    const bool metalFxSupported = aurora_is_metalfx_spatial_supported();
    ImGui::BeginDisabled(!metalFxSupported);
    if (ImGui::Checkbox("MetalFX spatial upscaling", &g_metalFxSpatialUpscaling)) {
        aurora_set_metalfx_spatial(g_metalFxSpatialUpscaling);
        RuntimeConfigFile::SetMetalFxSpatialUpscaling(g_metalFxSpatialUpscaling);
    }
    ImGui::EndDisabled();
    switch (aurora_get_metalfx_status()) {
    case AURORA_METALFX_ACTIVE:
        ImGui::TextDisabled("Active: upscaling the game image before the overlay.");
        break;
    case AURORA_METALFX_NOT_UPSCALING:
        ImGui::TextDisabled("Choose a lower internal resolution to use MetalFX.");
        break;
    case AURORA_METALFX_UNSUPPORTED:
        ImGui::TextDisabled("Requires macOS 13+, Metal, and a MetalFX-capable GPU.");
        break;
    case AURORA_METALFX_ERROR:
        ImGui::TextDisabled("Unavailable after a renderer error; toggle off and on to retry.");
        break;
    case AURORA_METALFX_DISABLED:
        if (metalFxSupported) {
            ImGui::TextDisabled("Render below output resolution for sharper lower-cost output.");
        } else {
            ImGui::TextDisabled("MetalFX spatial upscaling is unavailable on this device.");
        }
        break;
    }
#endif
    {
        // Upscaling on or off; on keeps the chosen mode (1 Light, 2 Full, 3 SGSR).
        const int currentFsr = aurora_get_fsr();
        static int s_fsrQuality = (currentFsr >= 1 && currentFsr <= 3) ? currentFsr : 1;
        if (currentFsr >= 1 && currentFsr <= 3) {
            s_fsrQuality = currentFsr;
        }
        bool fsrOn = currentFsr != 0;
        if (ImGui::Checkbox("FSR1 upscaling", &fsrOn)) {
            aurora_set_fsr(fsrOn ? s_fsrQuality : 0);
            RuntimeConfigFile::SetFsr(aurora_get_fsr());
        }
        ImGui::BeginDisabled(!fsrOn);
        static constexpr std::array<const char*, 3> kUpscalerLabels{"Light", "Full", "SGSR"};
        for (int mode = 1; mode <= 3; ++mode) {
            ImGui::SameLine();
            if (ImGui::RadioButton(kUpscalerLabels[static_cast<size_t>(mode - 1)], s_fsrQuality == mode)) {
                s_fsrQuality = mode;
                aurora_set_fsr(s_fsrQuality);
                RuntimeConfigFile::SetFsr(s_fsrQuality);
            }
        }
        ImGui::EndDisabled();
    }
    if (ImGui::Checkbox("Disable copy filter", &g_disableCopyFilter)) {
        aurora_set_disable_copy_filter(g_disableCopyFilter);
        RuntimeConfigFile::SetDisableCopyFilter(g_disableCopyFilter);
    }
    if (ImGui::Checkbox("Skip draws while shaders compile", &g_skipUnreadyPipelines)) {
        aurora_set_skip_unready_pipelines(g_skipUnreadyPipelines);
        RuntimeConfigFile::SetSkipUnreadyPipelines(g_skipUnreadyPipelines);
    }
    if (ImGui::Checkbox("Show FPS", &g_showFps)) {
        RuntimeConfigFile::SetShowFps(g_showFps);
    }
    ImGui::Separator();
    ImGui::Text("Graphics API: %s", GraphicsApiDisplayName());
}

// The last frames' times (the UI's frame is the presented one), for the graph.
constexpr int kFrameTimeCount = 180;
float g_frameTimes[kFrameTimeCount] = {};
int g_frameTimeNext = 0;

// The overlay's fonts, added by aurora's imgui.cpp from the app's fonts/Roboto-Medium.ttf and baked
// large: drawn scaled down they stay sharp, unlike the 13 px default font blown up 2-3x. Without the
// file (as on Windows) the default font stands in.
ImFont* FindOverlayFont(const char* name) {
    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    for (ImFont* font : atlas->Fonts) {
        if (std::strcmp(font->GetDebugName(), name) == 0) return font;
    }
    return atlas->Fonts[0];  // the default font, added first
}

ImFont* OverlayTextFont() {
    static ImFont* const font = FindOverlayFont("OverlayFont");
    return font;
}

ImFont* OverlayDigitFont() {
    static ImFont* const font = FindOverlayFont("OverlayDigits");
    return font;
}

// Selects a font at a height in pixels for what follows in the current window; PopOverlayFonts
// before the window ends.
int s_overlayFontsPushed = 0;

void UseOverlayFont(ImFont* font, float pixels) {
    ImGui::PushFont(font);
    ++s_overlayFontsPushed;
    ImGui::SetWindowFontScale(pixels / font->FontSize);
}

void PopOverlayFonts() {
    for (; s_overlayFontsPushed > 0; --s_overlayFontsPushed) ImGui::PopFont();
    ImGui::SetWindowFontScale(1.0f);
}

// Text drawn twice a pixel apart, a heavier stroke that reads at a glance; with a shadow under it when
// it has no background behind it (the Minimal style).
void BoldText(const ImVec4& color, const char* text, bool shadow = false) {
    ImDrawList* list = ImGui::GetWindowDrawList();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize();
    const float o = std::max(1.0f, size / 30.0f);
    if (shadow) {
        const ImU32 dark = IM_COL32(0, 0, 0, static_cast<int>(190 * color.w));
        list->AddText(font, size, ImVec2(pos.x + o * 1.8f, pos.y + o * 1.8f), dark, text);
        list->AddText(font, size, ImVec2(pos.x + o * 2.6f, pos.y + o * 1.8f), dark, text);
    }
    list->AddText(font, size, ImVec2(pos.x + o, pos.y), ImGui::GetColorU32(color), text);
    ImGui::TextColored(color, "%s", text);
}

// Settings > Display > Overlay Style (kOverlayMinimal): Minimal draws no bar, the FPS large in the
// top left and every other item a line of its own under it.
bool s_minimalLayout = false;
float s_rowPixels = 13.0f;
float s_bigPixels = 30.0f;

// One item of the stats bar: a dim label (if any) and its value, after a dim divider.
void StatItem(bool& first, const char* label, const ImVec4& color, const char* value) {
    static const ImVec4 kDim(0.70f, 0.74f, 0.80f, 1.0f);
    const float gap = ImGui::GetFontSize() * 0.5f;
    if (!first) {
        ImGui::SameLine(0.0f, gap);
        ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 0.22f), "|");
        ImGui::SameLine(0.0f, gap);
    }
    first = false;
    if (label != nullptr) {
        BoldText(kDim, label, s_minimalLayout);
        ImGui::SameLine(0.0f, gap * 0.6f);
    }
    BoldText(color, value, s_minimalLayout);
}

// The frame graph as an item of the stats bar: the last frame's time, then the recent frames as a
// strip of bars one line tall (0 to 33.3 ms, more when a frame took longer).
void DrawFrameGraph(bool& first) {
    const float last = g_frameTimes[(g_frameTimeNext + kFrameTimeCount - 1) % kFrameTimeCount];
    float peak = 0.0f;
    for (float t : g_frameTimes) peak = std::max(peak, t);
    char v[32];
    std::snprintf(v, sizeof(v), "%.1f ms", last);
    StatItem(first, nullptr, ImVec4(0.93f, 0.95f, 0.97f, 1.0f), v);
    ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.4f);
    const float scale = ImGui::GetFontSize() / 13.0f;
    const ImVec2 size(kFrameTimeCount * 0.6f * scale, ImGui::GetTextLineHeight());
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::Dummy(size);
    ImDrawList* list = ImGui::GetWindowDrawList();
    const float top = std::max(100.0f / 3.0f, peak * 1.1f);
    const auto yOf = [&](float ms) { return origin.y + size.y - std::min(ms / top, 1.0f) * size.y; };
    list->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + size.y), IM_COL32(0, 0, 0, 70), 3.0f);
    const float target = 1000.0f / 60.0f;
    list->AddLine(ImVec2(origin.x, yOf(target)), ImVec2(origin.x + size.x, yOf(target)), IM_COL32(255, 255, 255, 50));
    const float w = size.x / kFrameTimeCount;
    for (int i = 0; i < kFrameTimeCount; ++i) {
        const float t = g_frameTimes[(g_frameTimeNext + i) % kFrameTimeCount];
        if (t <= 0.0f) continue;
        const ImU32 color = t < 1000.0f / 55.0f ? IM_COL32(90, 220, 90, 230)
                            : t < 1000.0f / 28.0f ? IM_COL32(240, 200, 60, 230)
                                                  : IM_COL32(240, 80, 70, 240);
        const float x = origin.x + i * w;
        list->AddRectFilled(ImVec2(x, yOf(t)), ImVec2(x + std::max(w, 1.0f), origin.y + size.y), color);
    }
}

// The game's side of the performance overlay over one second: its own frames (the presented
// count above includes interpolated ones), the emulation thread's busy time a frame (everything but
// the scheduler's idle wait and waiting for the renderer), of which GX command processing, and draws.
// The renderer's side: the frame worker's time a cycle, of which preparing the next frame (a GPU that
// is behind holds it there), and how long a game frame waited for it. Together they say which of
// game thread, renderer thread and GPU limits a slow device.
struct GameFrameStats {
    float fps = -1.0f;
    float busyMs = 0.0f;
    float gxMs = 0.0f;
    float loadPercent = 0.0f;
    uint32_t draws = 0;
    float renderMs = 0.0f;
    float prepareMs = 0.0f;
    float waitMs = 0.0f;
    // Share of wall time the frame worker was busy (recording plus waiting on the GPU). Stands in for
    // GPU load where the driver's own counter is unreadable (Mali/MediaTek sysfs is denied to apps).
    float renderLoadPercent = -1.0f;
};

const GameFrameStats& SampleGameFrameStats() {
    using Clock = std::chrono::steady_clock;
    static GameFrameStats s_stats;
    static Clock::time_point s_last{};
    static uint32_t s_lastFrames = 0;
    static uint64_t s_lastIdle = 0, s_lastGx = 0, s_lastDraws = 0;
    static AuroraFrameWorkerTotals s_lastWorker{};
    const Clock::time_point now = Clock::now();
    if (s_last != Clock::time_point{} && now - s_last < std::chrono::seconds(1)) {
        return s_stats;
    }
    const uint32_t frames = VI_HLE_PresentedFramesTotal();
    const uint64_t idle = VI_HLE_IdleNanosTotal();
    const uint64_t gx = AuroraGxProcessNanosTotal();
    const uint64_t draws = AuroraGxDrawsTotal();
    AuroraFrameWorkerTotals worker{};
    aurora_get_frame_worker_totals(&worker);
    if (s_last != Clock::time_point{}) {
        const double wallNs = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - s_last).count());
        const double waitNs = static_cast<double>(worker.producerWaitNanos - s_lastWorker.producerWaitNanos);
        const double busyNs = std::max(0.0, wallNs - static_cast<double>(idle - s_lastIdle) - waitNs);
        const uint32_t n = frames - s_lastFrames;
        const uint64_t cycles = worker.cycles - s_lastWorker.cycles;
        s_stats.fps = static_cast<float>(n * 1e9 / wallNs);
        s_stats.loadPercent = static_cast<float>(busyNs * 100.0 / wallNs);
        s_stats.busyMs = n ? static_cast<float>(busyNs / 1e6 / n) : 0.0f;
        s_stats.gxMs = n ? static_cast<float>((gx - s_lastGx) / 1e6 / n) : 0.0f;
        s_stats.draws = n ? static_cast<uint32_t>((draws - s_lastDraws) / n) : 0;
        s_stats.waitMs = n ? static_cast<float>(waitNs / 1e6 / n) : 0.0f;
        s_stats.renderMs = cycles ? static_cast<float>((worker.busyNanos - s_lastWorker.busyNanos) / 1e6 / cycles) : 0.0f;
        s_stats.prepareMs =
            cycles ? static_cast<float>((worker.prepareNanos - s_lastWorker.prepareNanos) / 1e6 / cycles) : 0.0f;
        // GPU timestamps (the queue's busy time) when the driver gives plausible ones; the frame
        // worker's busy share undercounts a GPU that renders while the worker records the next frame.
        const uint64_t gpuNs = worker.gpuNanos - s_lastWorker.gpuNanos;
        const double loadNs = worker.gpuFrames != s_lastWorker.gpuFrames
                                  ? static_cast<double>(gpuNs)
                                  : static_cast<double>(worker.busyNanos - s_lastWorker.busyNanos);
        s_stats.renderLoadPercent = static_cast<float>(std::min(100.0, loadNs * 100.0 / wallNs));
    }
    s_last = now;
    s_lastFrames = frames;
    s_lastIdle = idle;
    s_lastGx = gx;
    s_lastDraws = draws;
    s_lastWorker = worker;
    return s_stats;
}

ImVec4 FpsColor(double fps) {
    if (fps >= 55.0) return ImVec4(0.45f, 1.0f, 0.45f, 1.0f);
    if (fps >= 30.0) return ImVec4(1.0f, 0.85f, 0.3f, 1.0f);
    return ImVec4(1.0f, 0.4f, 0.4f, 1.0f);
}

// One coloured group of the stats bar: a tinted label, then its value (and an optional second value,
// a temperature, coloured by how hot it is).
// In the Minimal style each group is a line of its own, and FPS is the large number at the top.
void StatGroup(bool& first, const char* label, const ImVec4& labelColor, const ImVec4& valueColor,
               const char* value, float tempC = -1.0f) {
    const bool minimal = s_minimalLayout;
    if (minimal && std::strcmp(label, "FPS") == 0) {
        first = false;
        ImFont* digits = OverlayDigitFont();
        UseOverlayFont(digits, s_bigPixels);
        const float top = ImGui::GetCursorPosY();
        BoldText(valueColor, value, true);
        // "FPS" after the number, on the same baseline.
        const float bigAscent = digits->Ascent * s_bigPixels / digits->FontSize;
        ImGui::SameLine(0.0f, s_rowPixels * 0.3f);
        ImFont* text = OverlayTextFont();
        UseOverlayFont(text, s_rowPixels);
        ImGui::SetCursorPosY(top + bigAscent - text->Ascent * s_rowPixels / text->FontSize);
        BoldText(valueColor, "FPS", true);
        return;
    }
    if (minimal) UseOverlayFont(OverlayTextFont(), s_rowPixels);
    const float gap = ImGui::GetFontSize() * 0.45f;
    if (!first && !minimal) ImGui::SameLine(0.0f, gap * 2.2f);
    first = false;
    BoldText(labelColor, label, minimal);
    ImGui::SameLine(0.0f, gap);
    BoldText(valueColor, value, minimal);
    if (tempC >= 0.0f) {
        char t[16];
        std::snprintf(t, sizeof(t), "%.0f\xC2\xB0" "C", tempC);
        const ImVec4 heat = tempC >= 75.0f   ? ImVec4(1.0f, 0.42f, 0.38f, 1.0f)
                            : tempC >= 60.0f ? ImVec4(1.0f, 0.78f, 0.35f, 1.0f)
                                             : ImVec4(0.80f, 0.85f, 0.90f, 1.0f);
        ImGui::SameLine(0.0f, gap);
        BoldText(heat, t, minimal);
    }
}

ImVec4 LoadColor(float percent) {
    if (percent >= 90.0f) return ImVec4(1.0f, 0.45f, 0.40f, 1.0f);
    if (percent >= 70.0f) return ImVec4(1.0f, 0.82f, 0.38f, 1.0f);
    return ImVec4(0.95f, 0.96f, 0.98f, 1.0f);
}

// The stats bar, one line, each group shown when its bit is on (Settings > Performance Overlay):
// FPS = the game's own frames drawn a second (what the player sees move; repeated presents and
// skipped draws don't count), CPU = how busy the game thread is (100% = the CPU limits the game),
// GPU = the GPU's busy share, then battery, and the details for diagnosis.
// The FPS shown: frames with new motion that reached the screen, counted over a fixed one-second
// window and shown once per window (as RTSS and Dolphin do), so the number holds still for a second
// and is that second's exact rate (count / elapsed), not a sliding count that flickers by one every
// frame. Capped by the game's own frames in the same window: after a frameskip the presenter repeats
// the last picture as a fresh present, which the present count alone would take for new motion.
// MAX is the longest gap between two new pictures in that same second.
struct ShownFps {
    float fps = -1.0f;
    float worstMs = 0.0f;
};

// Slots the interpolator inserts after each game frame: target over the game's rate, at most 3.
double MaxInterpolatedSlots() {
    AuroraFrameInterpolationDiagnostics d{};
    aurora_get_frame_interpolation_diagnostics(&d);
    return d.targetSamples;
}

const ShownFps& SampleShownFps(const AuroraPresentTiming& timing) {
    using Clock = std::chrono::steady_clock;
    static ShownFps s_shown;
    static Clock::time_point s_start{};
    static uint64_t s_startMotion = 0;
    static uint32_t s_startGame = 0;
    const Clock::time_point now = Clock::now();
    const uint32_t game = VI_HLE_PresentedFramesTotal();
    if (s_start == Clock::time_point{} || now - s_start > std::chrono::seconds(3)) {
        // First call, or the overlay was hidden or the app paused: start a fresh window.
        s_start = now;
        s_startMotion = timing.totalNewMotionCount;
        s_startGame = game;
        return s_shown;
    }
    if (now - s_start < std::chrono::seconds(1)) {
        return s_shown;
    }
    const double secs = std::chrono::duration<double>(now - s_start).count();
    const double gameFps = (game - s_startGame) / secs;
    const double motionFps = static_cast<double>(timing.totalNewMotionCount - s_startMotion) / secs;
    // No presents counted (a backend without present timing): the game's frames alone.
    // With frame interpolation the presenter adds real in-between pictures, so the cap is the
    // game's frames times the slots each one fills.
    const double cap = aurora_get_frame_interpolation_fps() != 0 ? gameFps * (1 + MaxInterpolatedSlots()) : gameFps;
    s_shown.fps = static_cast<float>(timing.totalNewMotionCount == 0 ? gameFps : std::min(cap, motionFps));
    s_shown.worstMs = static_cast<float>(timing.worstFrameTimeMs);
    s_start = now;
    s_startMotion = timing.totalNewMotionCount;
    s_startGame = game;
    return s_shown;
}

void DrawPerformanceStats(bool& first, const AuroraPresentTiming& presentTiming) {
    static const ImVec4 kValue(0.95f, 0.96f, 0.98f, 1.0f);
    static const ImVec4 kSoft(0.72f, 0.77f, 0.84f, 1.0f);
    static const ImVec4 kFpsLabel(0.55f, 0.95f, 0.60f, 1.0f);
    static const ImVec4 kCpuLabel(0.40f, 0.78f, 1.0f, 1.0f);
    static const ImVec4 kGpuLabel(0.78f, 0.58f, 1.0f, 1.0f);
    static const ImVec4 kBatLabel(1.0f, 0.80f, 0.35f, 1.0f);
    const uint32_t items = g_overlayItems.load(std::memory_order_relaxed);
    const bool temps = (items & kOverlayTemps) != 0;
    char v[64];
    const GameFrameStats& game = SampleGameFrameStats();
    const SystemStats sys = SampleSystemStats();
    if (items & kOverlayFps) {
        // SampleShownFps: exact rate over a fixed second; MAX 33+ ms is a visible hitch at any FPS.
        const ShownFps& shown = SampleShownFps(presentTiming);
        const float fps = shown.fps;
        const float worstFrameMs = shown.worstMs;
        if (fps >= 0.0f) std::snprintf(v, sizeof(v), "%.0f", fps);
        else std::snprintf(v, sizeof(v), "--");
        StatGroup(first, "FPS", kFpsLabel, fps >= 0.0f ? FpsColor(fps) : kSoft, v);
        if (worstFrameMs > 0.0f) {
            std::snprintf(v, sizeof(v), "%.0f ms", worstFrameMs);
            const ImVec4 hitch = worstFrameMs > 50.0f   ? ImVec4(1.0f, 0.4f, 0.4f, 1.0f)
                                 : worstFrameMs > 25.0f ? ImVec4(1.0f, 0.85f, 0.3f, 1.0f)
                                                        : ImVec4(0.45f, 1.0f, 0.45f, 1.0f);
            StatGroup(first, "MAX", kSoft, hitch, v);
        }
    }
    if (items & kOverlayCpu) {
        const float cpu = game.fps >= 0.0f ? std::min(game.loadPercent, 100.0f) : sys.processCpuPercent;
        if (cpu >= 0.0f) std::snprintf(v, sizeof(v), "%.0f%%", cpu);
        else std::snprintf(v, sizeof(v), "--");
        StatGroup(first, "CPU", kCpuLabel, cpu >= 0.0f ? LoadColor(cpu) : kSoft, v, temps ? sys.cpuTempC : -1.0f);
    }
    if (items & kOverlayGpu) {
        // "~" marks the frame worker's estimate when the driver's counter is unreadable.
        float gpu = -1.0f;
        if (sys.gpuBusyPercent >= 0) {
            gpu = static_cast<float>(sys.gpuBusyPercent);
            std::snprintf(v, sizeof(v), "%d%%", sys.gpuBusyPercent);
        } else if (game.renderLoadPercent >= 0.0f) {
            gpu = game.renderLoadPercent;
            std::snprintf(v, sizeof(v), "~%.0f%%", gpu);
        } else {
            std::snprintf(v, sizeof(v), "--");
        }
        StatGroup(first, "GPU", kGpuLabel, gpu >= 0.0f ? LoadColor(gpu) : kSoft, v, temps ? sys.gpuTempC : -1.0f);
    }
    if ((items & kOverlayBattery) && sys.batteryPercent >= 0) {
        std::snprintf(v, sizeof(v), "%d%%", sys.batteryPercent);
        const ImVec4 level = sys.batteryPercent <= 15 ? ImVec4(1.0f, 0.45f, 0.40f, 1.0f) : kValue;
        StatGroup(first, "BAT", kBatLabel, level, v, temps ? sys.batteryTempC : -1.0f);
    }
    if ((items & kOverlayDetails) && game.fps >= 0.0f) {
        std::snprintf(v, sizeof(v), "%.1f/%.1f/%.1f ms", game.busyMs, game.gxMs, game.renderMs);
        StatGroup(first, "MS", kSoft, kSoft, v);
        if (game.draws >= 1000) std::snprintf(v, sizeof(v), "%.1fk", game.draws / 1000.0);
        else std::snprintf(v, sizeof(v), "%u", game.draws);
        StatGroup(first, "DRAW", kSoft, kSoft, v);
        if (sys.appRamBytes != 0) {
            std::snprintf(v, sizeof(v), "%.0f MB", sys.appRamBytes / 1048576.0);
            StatGroup(first, "RAM", kSoft, kSoft, v);
        }
    }
}

void DrawFpsOverlay() {
    // GX timing and the scheduler's idle time are measured only while the stats show (a phone pays
    // for every clock read otherwise).
    AuroraSetGxStatTiming(g_showFps);
    VI_HLE_SetOverlayTiming(g_showFps);
    AuroraPresentTiming presentTiming{};
    aurora_get_present_timing(&presentTiming);
    {
        float dt = ImGui::GetIO().DeltaTime;
        // With V-Sync locked to the display, frames queue ahead of it and each one is shown for a
        // whole number of refreshes: this thread waking a millisecond or two late or early changes
        // nothing on screen, so the graph shows the refreshes a frame was up for (one 18 ms wake-up
        // is 16.7 ms; a frame held for two refreshes is 33.3 ms, as on the display).
        if (const double period = VI_HLE_LockedDisplayPeriodMs(); period > 0.0 && dt > 0.0f && dt < 1.0f) {
            const double refreshes = std::max(1.0, std::round(dt * 1000.0 / period));
            dt = static_cast<float>(refreshes * period / 1000.0);
        }
        g_frameTimes[g_frameTimeNext] = dt > 0.0f && dt < 1.0f ? dt * 1000.0f : 0.0f;
        g_frameTimeNext = (g_frameTimeNext + 1) % kFrameTimeCount;
        // RE4_LOG_FPS: what the graph shows, every 2 s: the presented frames' times, which can be
        // uneven while the game's own frames (vi's fps line) are not.
        static const bool s_log = std::getenv("RE4_LOG_FPS") != nullptr;
        if (s_log && dt > 0.0f && dt < 1.0f) {
            static float s_window = 0, s_worst = 0, s_sumSq = 0;
            static int s_frames = 0, s_long = 0, s_short = 0;
            const float frameMs = dt * 1000.0f;
            s_window += dt;
            s_worst = std::max(s_worst, frameMs);
            s_sumSq += frameMs * frameMs;
            ++s_frames;
            s_long += frameMs > 20.0f ? 1 : 0;
            s_short += frameMs < 12.0f ? 1 : 0;
            if (s_window >= 2.0f) {
                const float mean = s_window * 1000.0f / s_frames;
                RT_LOGF(RT_TAG_RUNTIME,
                        "graph: %d frames, mean %.2f ms, jitter %.2f ms, worst %.1f ms, %d over 20 ms, %d under 12 ms; "
                        "overlay %.0f fps, max %.0f ms\n",
                        s_frames, mean, std::sqrt(std::max(0.0f, s_sumSq / s_frames - mean * mean)), s_worst, s_long,
                        s_short, SampleShownFps(presentTiming).fps, SampleShownFps(presentTiming).worstMs);
                s_window = s_worst = s_sumSq = 0;
                s_frames = s_long = s_short = 0;
            }
        }
    }
    if (!g_showFps && !g_frameGraph) {
        return;
    }

    // Bar: a single bar centred at the top of the screen, the frame graph (when on) beside it.
    // Minimal: no bar, top left, the FPS large and one line an item under it.
    const ImGuiIO& io = ImGui::GetIO();
    const bool minimal = (g_overlayItems.load(std::memory_order_relaxed) & kOverlayMinimal) != 0;
    s_minimalLayout = minimal;
    constexpr float kMargin = 6.0f;
    const float top = g_topBarVisible ? ImGui::GetFrameHeight() + kMargin : kMargin;
    const float ui = std::clamp(io.DisplaySize.y * 0.03f / 13.0f, 1.0f, 3.0f);
    if (minimal) {
        ImGui::SetNextWindowPos(ImVec2(kMargin * ui, top), ImGuiCond_Always, ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.0f);
    } else {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, top), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.42f);  // the game shows through
    }
    s_rowPixels = 13.0f * ui * 0.85f;
    s_bigPixels = 13.0f * ui * 2.3f;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        minimal ? ImVec2(4.0f * ui, 2.0f * ui) : ImVec2(12.0f * ui, 4.0f * ui));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f * ui);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_AlwaysAutoResize |
                                         ImGuiWindowFlags_NoDecoration |
                                         ImGuiWindowFlags_NoFocusOnAppearing |
                                         ImGuiWindowFlags_NoInputs |
                                         ImGuiWindowFlags_NoMove |
                                         ImGuiWindowFlags_NoNav |
                                         ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("FPS Overlay", nullptr, kFlags)) {
        // Readable on a phone: text about 3% of the screen's height (ui above).
        UseOverlayFont(OverlayTextFont(), minimal ? s_rowPixels : 13.0f * ui);
        bool first = true;
        if (g_showFps) {
            // One FPS: the game's own frames, capped by what reached the screen (SampleShownFps).
            DrawPerformanceStats(first, presentTiming);
        }
        if (g_frameGraph) {
            if (minimal) {
                UseOverlayFont(OverlayTextFont(), s_rowPixels);
                first = true;  // a line of its own
            }
            DrawFrameGraph(first);
        }
        PopOverlayFonts();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

// Speedrun Mode (game_tweaks.cpp): Compact or LiveSplit-style panel positioned inside the game's
// presented picture rect (aurora_get_picture_map), with zero per-frame heap allocations.
void DrawSpeedrunTimer() {
    GameTweaks::SpeedrunSnapshot snap;
    if (!GameTweaks::GetSpeedrunSnapshot(snap)) {
        return;
    }
    const GameTweaks::SpeedrunOverlay look = GameTweaks::SpeedrunOverlaySettings();
    const ImGuiIO& io = ImGui::GetIO();
    const float ui = std::clamp(io.DisplaySize.y * 0.03f / 13.0f, 1.0f, 3.0f) * (look.sizePercent / 100.0f);

    // Presented game image rect in ImGui coordinates (accounts for 4:3 / 16:9 letterbox & pillarbox).
    float rectX = 0.0f, rectY = 0.0f, rectW = io.DisplaySize.x, rectH = io.DisplaySize.y;
    float map[10]{};
    aurora_get_picture_map(map);
    if (map[8] > 0.0f && map[9] > 0.0f && map[6] > 0.0f && map[7] > 0.0f) {
        const float sx = io.DisplaySize.x / map[8];
        const float sy = io.DisplaySize.y / map[9];
        rectX = map[4] * sx;
        rectY = map[5] * sy;
        rectW = map[6] * sx;
        rectH = map[7] * sy;
    }

    const float margin = static_cast<float>(look.margin) * ui;
    const bool right = (look.corner & 1) != 0, lower = (look.corner & 2) != 0;
    const float topPad = g_topBarVisible ? (ImGui::GetFrameHeight() + margin) : margin;
    const float x = (right ? (rectX + rectW - margin) : (rectX + margin)) + static_cast<float>(look.offsetX);
    const float y = (lower ? (rectY + rectH - margin) : (rectY + topPad)) + static_cast<float>(look.offsetY);
    ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, lower ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(look.opacityPercent / 100.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * ui, 4.0f * ui));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, (look.layout == GameTweaks::kSpeedrunLayoutLiveSplit ? 6.0f : 10.0f) * ui);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoInputs |
                                        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings;

    const auto fmtSec = [](uint32_t s, char* out, size_t sz) {
        if (s == GameTweaks::SpeedrunSnapshot::kNone) {
            std::snprintf(out, sz, "--:--");
        } else if (s >= 3600u) {
            std::snprintf(out, sz, "%u:%02u:%02u", s / 3600u, (s / 60u) % 60u, s % 60u);
        } else {
            std::snprintf(out, sz, "%u:%02u", s / 60u, s % 60u);
        }
    };
    const auto fmtDelta = [](int32_t d, char* out, size_t sz) {
        const char sign = d < 0 ? '-' : '+';
        const uint32_t a = static_cast<uint32_t>(d < 0 ? -d : d);
        if (a >= 60u) std::snprintf(out, sz, "%c%u:%02u", sign, a / 60u, a % 60u);
        else std::snprintf(out, sz, "%c%u", sign, a);
    };

    // Theme colors: {mainTimer, accent/ahead, behind, gold, muted}
    ImVec4 colMain(0.32f, 0.90f, 0.45f, 1.0f);
    ImVec4 colAhead(0.30f, 0.88f, 0.44f, 1.0f);
    ImVec4 colBehind(0.95f, 0.34f, 0.34f, 1.0f);
    ImVec4 colGold(1.0f, 0.84f, 0.25f, 1.0f);
    ImVec4 colText(0.95f, 0.96f, 0.98f, 1.0f);
    ImVec4 colMuted(0.72f, 0.75f, 0.80f, 1.0f);
    if (look.colorPreset == GameTweaks::kSpeedrunColorCrimson) {
        colMain = ImVec4(0.98f, 0.32f, 0.32f, 1.0f);
    } else if (look.colorPreset == GameTweaks::kSpeedrunColorCyan) {
        colMain = ImVec4(0.28f, 0.86f, 0.98f, 1.0f);
    } else if (look.colorPreset == GameTweaks::kSpeedrunColorContrast) {
        colMain = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
        colMuted = ImVec4(0.88f, 0.88f, 0.88f, 1.0f);
    }
    if (snap.finished) colMain = colGold;
    else if (snap.paused || snap.waiting) colMain = colMuted;

    if (look.layout == GameTweaks::kSpeedrunLayoutCompact) {
        char top[96], bottom[64];
        if (!GameTweaks::SpeedrunLines(top, sizeof(top), bottom, sizeof(bottom)) ||
            (top[0] == '\0' && bottom[0] == '\0')) {
            ImGui::PopStyleVar(3);
            return;
        }
        if (ImGui::Begin("Speedrun Timer", nullptr, kFlags)) {
            if (top[0] != '\0') {
                UseOverlayFont(OverlayTextFont(), 13.0f * ui);
                BoldText(look.colorPreset == GameTweaks::kSpeedrunColorClassic ? colText : colMain, top);
                PopOverlayFonts();
            }
            if (bottom[0] != '\0') {
                UseOverlayFont(OverlayTextFont(), 13.0f * ui * 0.85f);
                BoldText(colGold, bottom);
                PopOverlayFonts();
            }
        }
        ImGui::End();
        ImGui::PopStyleVar(3);
        return;
    }

    // LiveSplit-style panel.
    const uint32_t comps = look.components;
    if (comps == 0u) {
        ImGui::PopStyleVar(3);
        return;
    }
    if (ImGui::Begin("Speedrun Timer", nullptr, kFlags)) {
        const float panelW = 190.0f * ui;
        // 1. Split list
        if ((comps & GameTweaks::kSpeedrunCompSplits) != 0u) {
            const int rows = std::clamp(look.splitRows, 3, static_cast<int>(GameTweaks::kSpeedrunChapterCount));
            const int totalCh = static_cast<int>(GameTweaks::kSpeedrunChapterCount);
            const int curCh = snap.chapter < GameTweaks::kSpeedrunChapterCount ? static_cast<int>(snap.chapter) : 0;
            int first = std::clamp(curCh - rows + 2, 0, std::max(0, totalCh - rows));
            UseOverlayFont(OverlayTextFont(), 11.0f * ui);
            for (int r = 0; r < rows && (first + r) < totalCh; ++r) {
                const uint32_t ch = static_cast<uint32_t>(first + r);
                char chLabel[12], timeStr[16], deltaStr[16] = "";
                GameTweaks::SpeedrunChapterLabel(ch, chLabel, sizeof(chLabel));
                const uint32_t runT = snap.runSplits[ch];
                const uint32_t pbT = snap.pbSplits[ch];
                const uint32_t bestS = snap.bestSegs[ch];
                const uint32_t runS = snap.runSegs[ch];
                ImVec4 deltaCol = colMuted;
                if (runT != GameTweaks::SpeedrunSnapshot::kNone) {
                    fmtSec(runT, timeStr, sizeof(timeStr));
                    if (pbT != GameTweaks::SpeedrunSnapshot::kNone) {
                        const int32_t d = static_cast<int32_t>(runT) - static_cast<int32_t>(pbT);
                        fmtDelta(d, deltaStr, sizeof(deltaStr));
                        deltaCol = (runS != GameTweaks::SpeedrunSnapshot::kNone &&
                                    bestS != GameTweaks::SpeedrunSnapshot::kNone && runS <= bestS)
                                       ? colGold
                                       : (d <= 0 ? colAhead : colBehind);
                    }
                } else if (pbT != GameTweaks::SpeedrunSnapshot::kNone) {
                    fmtSec(pbT, timeStr, sizeof(timeStr));
                } else {
                    std::snprintf(timeStr, sizeof(timeStr), "-");
                }
                const bool isCurrent = (ch == snap.chapter && !snap.finished);
                ImGui::TextColored(isCurrent ? colGold : colText, "%s", chLabel);
                if (deltaStr[0] != '\0') {
                    ImGui::SameLine(panelW * 0.42f);
                    ImGui::TextColored(deltaCol, "%s", deltaStr);
                }
                const float tw = ImGui::CalcTextSize(timeStr).x;
                ImGui::SameLine(std::max(panelW * 0.68f, panelW - tw));
                ImGui::TextColored(runT != GameTweaks::SpeedrunSnapshot::kNone ? colText : colMuted, "%s", timeStr);
            }
            PopOverlayFonts();
            ImGui::Separator();
        }
        // 2. Big main timer
        if ((comps & GameTweaks::kSpeedrunCompMainTimer) != 0u) {
            char mainStr[24] = "--:--";
            const char* mainTag = "LRT";
            if (look.mainClock == GameTweaks::kSpeedrunMainIgt) {
                mainTag = "IGT";
                fmtSec(snap.igtSec, mainStr, sizeof(mainStr));
            } else if (look.mainClock == GameTweaks::kSpeedrunMainRta) {
                mainTag = "RTA";
                if (snap.rtaMs >= 0) {
                    const uint32_t s = static_cast<uint32_t>(snap.rtaMs / 1000);
                    const uint32_t tenth = static_cast<uint32_t>((snap.rtaMs / 100) % 10);
                    if (s >= 3600u) std::snprintf(mainStr, sizeof(mainStr), "%u:%02u:%02u.%u", s / 3600u, (s / 60u) % 60u, s % 60u, tenth);
                    else std::snprintf(mainStr, sizeof(mainStr), "%u:%02u.%u", s / 60u, s % 60u, tenth);
                } else if (snap.waiting) {
                    std::snprintf(mainStr, sizeof(mainStr), "0:00.0");
                }
            } else {
                fmtSec(snap.lrtSec, mainStr, sizeof(mainStr));
            }
            UseOverlayFont(OverlayTextFont(), 10.5f * ui);
            ImGui::TextColored(colMuted, "%s", mainTag);
            PopOverlayFonts();
            UseOverlayFont(OverlayTextFont(), 20.0f * ui);
            const float mw = ImGui::CalcTextSize(mainStr).x;
            ImGui::SameLine(std::max(44.0f * ui, panelW - mw));
            BoldText(colMain, mainStr);
            PopOverlayFonts();
        }
        // 3. Secondary clocks (other clocks toggled on in Timer Shows)
        if ((comps & GameTweaks::kSpeedrunCompSubClocks) != 0u) {
            UseOverlayFont(OverlayTextFont(), 11.0f * ui);
            char sub[96] = "";
            size_t pos = 0;
            const auto addSub = [&](const char* label, const char* val) {
                if (pos >= sizeof(sub) - 1) return;
                const int n = std::snprintf(sub + pos, sizeof(sub) - pos, "%s%s %s", pos > 0 ? "  " : "", label, val);
                if (n > 0) pos = std::min(sizeof(sub) - 1, pos + static_cast<size_t>(n));
            };
            char buf[20];
            if ((look.shows & GameTweaks::kSpeedrunShowLrt) != 0u && look.mainClock != GameTweaks::kSpeedrunMainLrt) {
                fmtSec(snap.lrtSec, buf, sizeof(buf));
                addSub("LRT", buf);
            }
            if ((look.shows & GameTweaks::kSpeedrunShowIgt) != 0u && look.mainClock != GameTweaks::kSpeedrunMainIgt) {
                fmtSec(snap.igtSec, buf, sizeof(buf));
                addSub("IGT", buf);
            }
            if ((look.shows & GameTweaks::kSpeedrunShowRta) != 0u && look.mainClock != GameTweaks::kSpeedrunMainRta) {
                if (snap.rtaMs >= 0) fmtSec(static_cast<uint32_t>(snap.rtaMs / 1000), buf, sizeof(buf));
                else std::snprintf(buf, sizeof(buf), snap.waiting ? "0:00" : "--:--");
                addSub("RTA", buf);
            }
            if (sub[0] != '\0') ImGui::TextColored(colMuted, "%s", sub);
            PopOverlayFonts();
        }
        // 4. Previous segment
        if ((comps & GameTweaks::kSpeedrunCompPrevSeg) != 0u) {
            UseOverlayFont(OverlayTextFont(), 10.5f * ui);
            ImGui::TextColored(colMuted, "Prev Seg");
            char pStr[24] = "-";
            ImVec4 pCol = colMuted;
            if (snap.lastSplitSec != GameTweaks::SpeedrunSnapshot::kNone) {
                if (snap.prevSegHasDelta) {
                    fmtDelta(snap.prevSegDeltaSec, pStr, sizeof(pStr));
                    pCol = snap.prevSegGold ? colGold : (snap.prevSegDeltaSec <= 0 ? colAhead : colBehind);
                } else {
                    fmtSec(snap.lastSplitSec, pStr, sizeof(pStr));
                    pCol = snap.prevSegGold ? colGold : colText;
                }
            }
            const float pw = ImGui::CalcTextSize(pStr).x;
            ImGui::SameLine(std::max(panelW * 0.6f, panelW - pw));
            ImGui::TextColored(pCol, "%s", pStr);
            PopOverlayFonts();
        }
        // 5. Sum of best
        if ((comps & GameTweaks::kSpeedrunCompSumOfBest) != 0u) {
            UseOverlayFont(OverlayTextFont(), 10.5f * ui);
            ImGui::TextColored(colMuted, "Sum of Best");
            char sobStr[20] = "-";
            if (snap.hasSumOfBest) fmtSec(snap.sumOfBestSec, sobStr, sizeof(sobStr));
            const float sw = ImGui::CalcTextSize(sobStr).x;
            ImGui::SameLine(std::max(panelW * 0.6f, panelW - sw));
            ImGui::TextColored(snap.hasSumOfBest ? colText : colMuted, "%s", sobStr);
            PopOverlayFonts();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

// After the session's first auto-save: a few seconds' warning, at the top centre, that the
// auto-save slot is rewritten at every room, so hand saves belong in another slot.
void DrawAutoSaveNotice() {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point shownUntil{};
    static int file = 0;
    if (const int taken = AutoSave::TakeNotice(); taken != 0) {
        file = taken;
        shownUntil = Clock::now() + std::chrono::seconds(6);
    }
    if (file == 0 || Clock::now() >= shownUntil) {
        return;
    }
    constexpr float kMargin = 10.0f;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float top = g_topBarVisible ? ImGui::GetFrameHeight() + kMargin : kMargin * 4.0f;
    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x + viewport->Size.x * 0.5f, viewport->Pos.y + top),
                            ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.7f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 6.0f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration |
                                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoInputs |
                                        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("Auto Save Notice", nullptr, kFlags)) {
        ImGui::Text("Auto save: FILE %02d is overwritten at every room.", file);
        ImGui::Text("Save by hand to another slot.");
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void DrawShaderCompilationStatus() {
    // Short bursts (a few pipelines done within a frame or two) would make the box blink: show it
    // only once the queue has been busy for a second, and keep it a second after it empties.
    using Clock = std::chrono::steady_clock;
    constexpr auto kShowAfter = std::chrono::seconds(1);
    constexpr auto kHideAfter = std::chrono::seconds(1);
    static Clock::time_point busySince{};
    static Clock::time_point idleSince{};
    static bool shown = false;
    static uint32_t lastCount = 0;
    const uint32_t queued = aurora_get_queued_pipeline_count();
    const Clock::time_point now = Clock::now();
    if (queued != 0) {
        if (busySince == Clock::time_point{}) busySince = now;
        idleSince = {};
        lastCount = queued;
        if (now - busySince >= kShowAfter) shown = true;
    } else {
        busySince = {};
        if (idleSince == Clock::time_point{}) idleSince = now;
        if (now - idleSince >= kHideAfter) shown = false;
    }
    if (!shown) {
        return;
    }
    const uint32_t queuedPipelines = queued != 0 ? queued : lastCount;

    constexpr float kMargin = 10.0f;
    const float top = g_topBarVisible ? ImGui::GetFrameHeight() + kMargin : kMargin;
    ImGui::SetNextWindowPos(ImVec2(kMargin, top), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(7.0f, 4.0f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoDecoration |
                                        ImGuiWindowFlags_NoFocusOnAppearing |
                                        ImGuiWindowFlags_NoInputs |
                                        ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("Shader Compilation Status", nullptr, kFlags)) {
        ImGui::SetWindowFontScale(0.85f);
        ImGui::Text("%u shader%s compiling", queuedPipelines, queuedPipelines == 1 ? "" : "s");
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

// Basara: no credits splash over the boot frames (the game's own screens show instead).
constexpr bool kShowStartupSplash = false;

void DrawStartupScreen() {
    if (!kShowStartupSplash || !StartupScreenVisible()) {
        return;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->Pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(viewport->Size, ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 255));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration |
                                        ImGuiWindowFlags_NoFocusOnAppearing |
                                        ImGuiWindowFlags_NoInputs |
                                        ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoNav |
                                        ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (ImGui::Begin("Wiicompiled Startup", nullptr, kFlags)) {
        // The credits, in the game's own fonts when the game folder is readable (it always is once
        // the game can start), else in the overlay's font.
        constexpr const char* kTitle = "Resident Evil 4 Wii edition";
        constexpr const char* kCredit =
            "Unofficial port. Based on WiiCompiled (GPLv3).";
        // At the bottom of the screen.
        constexpr const char* kReport = "Report bugs on the project's GitHub page.";
        static const std::shared_ptr<GameLayout::Font> titleFont = GameLayout::LoadFont("mj2d01_marioFont_64_IA4.brfnt");
        static const std::shared_ptr<GameLayout::Font> bodyFont = GameLayout::LoadFont("mj2d00_MessageFont_32_I4.brfnt");
        float startY = 0.0f;
        float titleHeight = ImGui::GetTextLineHeight();
        const bool gameFonts = GameLayout::FontReady(titleFont.get()) && GameLayout::FontReady(bodyFont.get());
        char shaderLine[96] = {};
        if (g_bootShaderNotice && !g_bootShadersReady.load(std::memory_order_relaxed)) {
            std::snprintf(shaderLine, sizeof(shaderLine), "Compiling shaders, please hold on: %u remaining",
                          aurora_get_queued_pipeline_count());
        }
        if (gameFonts) {
            ImDrawList* list = ImGui::GetWindowDrawList();
            const GameLayout::View view = GameLayout::GameView();
            const float maxWidth = std::min(560.0f, viewport->Size.x / view.scale - 48.0f);
            const auto lines = GameLayout::WrapText(*bodyFont, GameLayout::Utf16(kCredit), 26.0f, maxWidth);
            const float lineHeight = GameLayout::LineHeight(*bodyFont, 26.0f) + 4.0f;
            const float blockTop = 40.0f + lines.size() * lineHeight / 2.0f;
            GameLayout::DrawText(list, view, *titleFont, GameLayout::Utf16(kTitle), 0.0f, blockTop + 38.0f, 46.0f,
                                 0xFFFF00FFu, 0xFF8C00FFu, 1.0f, 1, 1);
            float y = blockTop - 16.0f;
            for (const auto& line : lines) {
                GameLayout::DrawText(list, view, *bodyFont, line, 2.0f, y - 2.0f, 26.0f, 0x30200AFFu, 0x30200AFFu,
                                     0.6f, 1, 1);
                GameLayout::DrawText(list, view, *bodyFont, line, 0.0f, y, 26.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, 1.0f, 1, 1);
                y -= lineHeight;
            }
            if (shaderLine[0] != '\0') {
                GameLayout::DrawText(list, view, *bodyFont, GameLayout::Utf16(shaderLine), 0.0f, y - 22.0f, 20.0f,
                                     0xB4BECAFFu, 0xB4BECAFFu, 1.0f, 1, 1);
            }
            const float bottom = -view.centerY / view.scale + 30.0f;
            GameLayout::DrawText(list, view, *bodyFont, GameLayout::Utf16(kReport), 2.0f, bottom - 2.0f, 22.0f,
                                 0x30200AFFu, 0x30200AFFu, 0.6f, 1, 1);
            GameLayout::DrawText(list, view, *bodyFont, GameLayout::Utf16(kReport), 0.0f, bottom, 22.0f, 0xFFD24AFFu,
                                 0xFFD24AFFu, 1.0f, 1, 1);
            startY = view.centerY - (y - 20.0f) * view.scale;
            titleHeight = 0.0f;
        } else {
            ImGui::SetWindowFontScale(1.25f);
            const ImVec2 titleSize = ImGui::CalcTextSize(kTitle);
            startY = std::max(0.0f, viewport->Size.y * 0.3f);
            ImGui::SetCursorPos(ImVec2(std::max(0.0f, (viewport->Size.x - titleSize.x) * 0.5f), startY));
            ImGui::TextUnformatted(kTitle);
            ImGui::SetWindowFontScale(1.0f);
            const float wrapWidth = std::min(viewport->Size.x - 48.0f, 640.0f);
            ImGui::SetCursorPos(ImVec2((viewport->Size.x - wrapWidth) * 0.5f, startY + titleSize.y * 2.0f));
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrapWidth);
            ImGui::TextUnformatted(kCredit);
            ImGui::PopTextWrapPos();
            startY = ImGui::GetCursorPosY();
            const ImVec2 reportSize = ImGui::CalcTextSize(kReport);
            ImGui::SetCursorPos(ImVec2(std::max(0.0f, (viewport->Size.x - reportSize.x) * 0.5f),
                                       viewport->Size.y - reportSize.y - 24.0f));
            ImGui::TextUnformatted(kReport);
            titleHeight = 0.0f;
        }
        const ImVec2 titleSize{0.0f, titleHeight};
        if (!gameFonts && shaderLine[0] != '\0') {
            ImGui::SetWindowFontScale(0.9f);
            const float lineX = std::max(0.0f, (viewport->Size.x - ImGui::CalcTextSize(shaderLine).x) * 0.5f);
            ImGui::SetCursorPos(ImVec2(lineX, startY + titleSize.y * 1.8f));
            ImGui::TextUnformatted(shaderLine);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void UpdateBootShaderState() {
    if (g_bootShadersReady.load(std::memory_order_relaxed)) {
        return;
    }
    const auto now = Clock::now();
    if (g_bootShaderWaitStart == Clock::time_point{}) {
        g_bootShaderWaitStart = now;
    }
    const uint32_t queued = aurora_get_queued_pipeline_count();
    g_bootShaderNotice |= queued > kBootShaderNoticeThreshold;
    if (queued == 0 || now - g_bootShaderWaitStart > kBootShaderWaitLimit) {
        g_bootShadersReady.store(true, std::memory_order_release);
    }
}

void DrawExitPrompt() {
    constexpr const char* kTitle = "Exit";
    if (g_exitPromptOpen && !ImGui::IsPopupOpen(kTitle)) ImGui::OpenPopup(kTitle);
    if (!ImGui::BeginPopupModal(kTitle, &g_exitPromptOpen, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextUnformatted("Quit the game?");
    if (ImGui::Button("Exit", ImVec2(120.0f, 0.0f))) ExitForAuroraWindowClose();
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f))) g_exitPromptOpen = false;
    if (!g_exitPromptOpen) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// ---------------------------------------------------------------------------------------------------
// F10 Settings: one window with the Android Settings menu's tabs, sub-tabs and rows (name | control | i),
// in its colors (app Ui.java: Dear ImGui StyleColorsDark). Rows only F10 has carry an "F10" tag, rows only
// on the desktop a "PC" tag, and settings the game reads at start a "Restart" tag. While it is open the
// game is paused (HostSuspend, with a tick that keeps this window drawn).

// The Android app's Settings rows that the desktop keeps in Config.toml [game] (on Android the app's
// preferences hold them and GameActivity applies them).
struct GameOptionDefault {
    const char* key;
    double value;
};
constexpr GameOptionDefault kGameOptionDefaults[] = {
    {"real_widescreen", 0},   {"game_language", 0},     {"laser_color", 0},       {"crosshair", 0},           {"crosshair_size", 100},  {"camera_distance", 0},
    {"remake_features", 1},   {"quick_slots", 0},         {"gecko_asm", 0},         {"macro_buttons", 0},
    {"speedrun_mode", 0},     {"speedrun_corner", 1},     {"speedrun_size", 100},   {"speedrun_opacity", 40},
    {"speedrun_shows", 31},   {"speedrun_pauses", 7},     {"speedrun_pause_igt", 6}, {"speedrun_pause_rta", 0},
    {"speedrun_start", 0},    {"speedrun_end", 0},        {"speedrun_layout", 0},   {"speedrun_main_clock", 0},
    {"speedrun_components", 31}, {"speedrun_split_rows", 5}, {"speedrun_color", 0},
    {"speedrun_offset_x", 0}, {"speedrun_offset_y", 0},   {"speedrun_margin", 6},
    {"brightness", 0},        {"minimap", 0},             {"minimap_markers", 11},
    {"minimap_orientation", 0}, {"minimap_corner", 1},    {"minimap_zoom", 1},      {"minimap_size", 30},
    {"minimap_opacity", 80},  {"fog_level", 0},           {"draw_distance", 0},     {"frameskip", 0},
    {"picture_hold", 0},      {"present_every_refresh", 0}, {"texture_filter", 0},      {"auto_run", 0},          {"toggle_aim", 0},
    {"toggle_run", 0},        {"tap_qte", 1},             {"alt_controls", 0},        {"game_vibration", 0},    {"stick_dead_zone", 0},
    {"stick_range", 100},
    {"gamepad_camera_sensitivity", 1}, {"gamepad_aim_sensitivity", 1}, {"gamepad_invert_aim_y", 0}, {"gamepad_camera_locked", 0},
    {"invert_right_y", 0},    {"swap_sticks", 0},         {"keyboard_camera_sensitivity", 1},
    {"keyboard_aim_sensitivity", 1}, {"keyboard_invert_camera_y", 0}, {"mouse_aim", 1},
    {"mouse_camera_sensitivity", 1}, {"mouse_aim_sensitivity", 1}, {"mouse_invert_camera_y", 0},
    {"mouse_invert_aim_y", 0}, {"mouse_camera_locked", 0}, {"cheat_unlock_all", 0},
    {"cheat_infinite_health", 0}, {"cheat_infinite_ammo", 0}, {"cheat_special_weapons", 0},
    {"cheat_max_money", 0},   {"cheat_auto_aim", 0},      {"cheat_auto_aim_part", 0}, {"cheat_auto_aim_mode", 0},
    {"cheat_auto_qte", 0},    {"cheat_item_stack", 0},
    {"cheat_play_as", 0},     {"cheat_biggest_case", 0},  {"cheat_one_shot", 0},    {"cheat_steady_aim", 0},
};

double GameOptionDefaultFor(std::string_view key) {
    for (const auto& option : kGameOptionDefaults) {
        if (key == option.key) return option.value;
    }
    return 0.0;
}

// Cheats are applied from [game] only once one is set there, so the RE4_* test switches still work.
bool g_cheatsFromConfig = false;
int g_startTextureFilter = 0;
int g_startRemakeFeatures = 0;
int g_startQuickSlots = 0;
int g_startGameLanguage = 0;

#if defined(__ANDROID__)
// Android: AppSettings (SharedPreferences) owns every option except keyboard / mouse (which F10 owns
// in Config.toml). F10 reads the mirror Java sends at every applyNativeSettings and queues edits back
// so Java writes them to SharedPreferences and applies them (one source of truth, no drift).
std::mutex g_appOptionsMutex;
std::unordered_map<std::string, double> g_appOptions;
std::unordered_map<std::string, double> g_pendingAppOptions;
bool g_startTextureFilterSet = false;
bool g_startRemakeFeaturesSet = false;
bool g_startQuickSlotsSet = false;
bool g_startGameLanguageSet = false;
int g_startSixtyFpsMode = 0;
bool g_startSixtyFpsModeSet = false;
std::atomic<bool> g_openPhoneSettings{false};

bool IsF10OwnedOnAndroid(std::string_view key) {
    return key.rfind("keyboard_", 0) == 0 || key.rfind("mouse_", 0) == 0;
}

void QueueAppOption(std::string_view key, double value) {
    std::lock_guard<std::mutex> lock(g_appOptionsMutex);
    const std::string name(key);
    g_appOptions[name] = value;
    g_pendingAppOptions[name] = value;
}

double MirrorOpt(const char* key, double fallback) {
    std::lock_guard<std::mutex> lock(g_appOptionsMutex);
    const auto it = g_appOptions.find(key);
    return it != g_appOptions.end() ? it->second : fallback;
}
#endif

double Opt(const char* key) {
#if defined(__ANDROID__)
    if (!IsF10OwnedOnAndroid(key)) {
        return MirrorOpt(key, GameOptionDefaultFor(key));
    }
#endif
    return RuntimeConfigFile::GameValue(key, GameOptionDefaultFor(key));
}
int OptI(const char* key) {
    return static_cast<int>(std::lround(Opt(key)));
}
bool OptB(const char* key) {
    return OptI(key) != 0;
}

// Applies the options whose key starts with `changed` (all when empty). On Android only the keyboard
// and mouse ones: F10 owns those there too, the app's preferences hold the rest.
void ApplyGameOptions(std::string_view changed = {}) {
    const auto want = [&](std::string_view prefix) { return changed.empty() || changed.substr(0, prefix.size()) == prefix; };
    if (want("keyboard")) {
        VirtualRemote::SetKeyboardSensitivity(static_cast<float>(Opt("keyboard_camera_sensitivity")),
                                              static_cast<float>(Opt("keyboard_aim_sensitivity")),
                                              OptB("keyboard_invert_camera_y"));
    }
    if (want("mouse")) {
        VirtualRemote::SetMouseAim(OptB("mouse_aim"), static_cast<float>(Opt("mouse_aim_sensitivity")));
        VirtualRemote::SetMouseSensitivity(static_cast<float>(Opt("mouse_camera_sensitivity")),
                                           static_cast<float>(Opt("mouse_aim_sensitivity")),
                                           OptB("mouse_invert_camera_y"), OptB("mouse_invert_aim_y"));
        VirtualRemote::SetMouseCameraLocked(OptB("mouse_camera_locked"));
    }
#if !defined(__ANDROID__)
    if (want("laser")) GameTweaks::SetLaserColor(OptI("laser_color"));
    if (want("crosshair")) Crosshair::Configure(OptI("crosshair"), OptI("crosshair_size"));
    if (want("camera")) {
        static constexpr float kDistances[] = {1.0f, 1.5f, 2.0f, 3.0f};
        GameTweaks::SetCameraDistance(kDistances[std::clamp(OptI("camera_distance"), 0, 3)]);
    }
    if (want("remake_features")) {
        Remake::SetSetting(std::clamp(OptI("remake_features"), Remake::kSettingLegacyAuto, Remake::kSettingOn));
    }
    if (want("quick_slots")) {
        Remake::SetQuickSlotsSetting(OptB("quick_slots"));
    }
    if (want("gecko_asm")) {
        Gecko::SetAsmSetting(OptB("gecko_asm"));
        CustomCheats::OnGeckoAsmChanged();
    }
    if (want("macro_buttons")) {
        Macro::SetSetting(OptB("macro_buttons"));
    }
    if (want("speedrun")) {
        GameTweaks::SetSpeedrunMode(OptB("speedrun_mode"));
        GameTweaks::SpeedrunOverlay overlay;
        overlay.corner = OptI("speedrun_corner");
        overlay.sizePercent = OptI("speedrun_size");
        overlay.opacityPercent = OptI("speedrun_opacity");
        overlay.shows = static_cast<uint32_t>(OptI("speedrun_shows"));
        overlay.pauses = static_cast<uint32_t>(OptI("speedrun_pauses")) & GameTweaks::kSpeedrunPauseDefault;
        overlay.pausesIgt = static_cast<uint32_t>(OptI("speedrun_pause_igt")) & GameTweaks::kSpeedrunPauseDefault;
        overlay.pausesRta = static_cast<uint32_t>(OptI("speedrun_pause_rta")) & GameTweaks::kSpeedrunPauseDefault;
        overlay.startMode = std::clamp(OptI("speedrun_start"), GameTweaks::kSpeedrunStartNewGame,
                                       GameTweaks::kSpeedrunStartManual);
        overlay.endPoint = std::clamp(OptI("speedrun_end"), GameTweaks::kSpeedrunEndJetskiCutsceneEnd,
                                      GameTweaks::kSpeedrunEndChapter18);
        overlay.layout = std::clamp(OptI("speedrun_layout"), GameTweaks::kSpeedrunLayoutCompact,
                                    GameTweaks::kSpeedrunLayoutLiveSplit);
        overlay.mainClock = std::clamp(OptI("speedrun_main_clock"), GameTweaks::kSpeedrunMainLrt,
                                       GameTweaks::kSpeedrunMainRta);
        overlay.components = static_cast<uint32_t>(OptI("speedrun_components")) & GameTweaks::kSpeedrunCompDefault;
        overlay.splitRows = std::clamp(OptI("speedrun_split_rows"), 3, static_cast<int>(GameTweaks::kSpeedrunChapterCount));
        overlay.colorPreset = std::clamp(OptI("speedrun_color"), GameTweaks::kSpeedrunColorClassic,
                                         GameTweaks::kSpeedrunColorContrast);
        overlay.offsetX = std::clamp(OptI("speedrun_offset_x"), -200, 200);
        overlay.offsetY = std::clamp(OptI("speedrun_offset_y"), -200, 200);
        overlay.margin = std::clamp(OptI("speedrun_margin"), 0, 40);
        GameTweaks::SetSpeedrunOverlay(overlay);
    }
    if (want("brightness")) GameTweaks::SetBrightness(OptI("brightness"));
    if (want("minimap")) {
        const int markers = OptI("minimap_markers") & 15;
        const uint32_t flags = (OptB("minimap") ? 1u : 0u) | ((markers & 1) ? 2u : 0u) | ((markers & 2) ? 4u : 0u) |
                               ((markers & 4) ? 8u : 0u) | (OptI("minimap_orientation") == 1 ? 16u : 0u) |
                               ((markers & 8) ? 32u : 0u);
        Minimap::Configure(flags, OptI("minimap_size"), OptI("minimap_corner"), OptI("minimap_zoom"),
                           OptI("minimap_opacity"));
    }
    if (want("fog_level")) aurora_set_fog_level(std::clamp(OptI("fog_level"), 0, 2));
#if defined(__ANDROID__)
    // Android keeps Real Widescreen with the game options (F10 switch); the desktop row sets it directly.
    if (want("real_widescreen")) DisplaySettings::SetRealWidescreen(OptB("real_widescreen"));
#endif
    if (want("draw_distance")) {
        static constexpr float kScales[] = {1.0f, 0.75f, 0.5f};
        GameTweaks::SetDrawDistance(kScales[std::clamp(OptI("draw_distance"), 0, 2)]);
    }
    if (want("frameskip")) aurora_set_frameskip(std::clamp(OptI("frameskip"), 0, 2));
    if (want("picture_hold")) aurora_set_picture_hold(OptB("picture_hold"));
    if (want("present_every_refresh")) aurora_set_present_every_refresh(OptB("present_every_refresh"));
    if (want("auto_run")) GameTweaks::SetAutoRun(OptB("auto_run"));
    if (want("toggle_aim")) GameTweaks::SetToggleAim(OptB("toggle_aim"));
    if (want("toggle_run")) VirtualRemote::SetToggleRun(OptB("toggle_run"));
    if (want("tap_qte")) VirtualRemote::SetEasyQte(OptB("tap_qte"));
    if (want("alt_controls") || want("stick")) {
        VirtualRemote::SetPadOptions(OptB("alt_controls"), false, OptI("stick_dead_zone"), OptI("stick_range"));
    }
    // Per-device camera / aim sensitivity (GameValues migrates the old aim_sensitivity / mouse_sensitivity).
    if (want("gamepad")) {
        VirtualRemote::SetGamepadSensitivity(static_cast<float>(Opt("gamepad_camera_sensitivity")),
                                             static_cast<float>(Opt("gamepad_aim_sensitivity")),
                                             OptB("gamepad_invert_aim_y"));
    }
    if (want("gamepad_camera_locked")) VirtualRemote::SetGamepadCameraLocked(OptB("gamepad_camera_locked"));
    if (want("swap_sticks") || want("invert_right_y")) {
        VirtualRemote::SetStickOptions(OptB("swap_sticks"), OptB("invert_right_y"), -1, -1);
    }
    if (want("cheat") && (g_cheatsFromConfig || !changed.empty())) {
        g_cheatsFromConfig = true;
        Cheats::SetFromLauncher(OptB("cheat_unlock_all"), OptB("cheat_infinite_health"), OptB("cheat_infinite_ammo"),
                                OptB("cheat_special_weapons"), OptB("cheat_max_money"), OptB("cheat_auto_aim"),
                                OptB("cheat_auto_qte"), OptB("cheat_item_stack"), OptI("cheat_play_as"),
                                OptB("cheat_biggest_case"), OptB("cheat_one_shot"), OptB("cheat_steady_aim"));
        Cheats::SetAutoAimOptions(OptI("cheat_auto_aim_part"), OptI("cheat_auto_aim_mode"));
    }
#endif
}

void SetOpt(const char* key, double value) {
#if defined(__ANDROID__)
    if (!IsF10OwnedOnAndroid(key)) {
        QueueAppOption(key, value);
        return;
    }
#endif
    RuntimeConfigFile::SetGameValue(key, value);
    ApplyGameOptions(key);
}

namespace f10 {
constexpr ImU32 kAccent = IM_COL32(51, 105, 173, 255);    // #3369AD TabActive
constexpr ImU32 kAccentHi = IM_COL32(66, 150, 250, 255);  // #4296FA
constexpr ImU32 kFrame = IM_COL32(29, 47, 72, 255);       // #1D2F48 FrameBg
constexpr ImU32 kTitle = IM_COL32(41, 74, 122, 255);      // #294A7A TitleBgActive
constexpr ImU32 kBorder = IM_COL32(74, 74, 85, 255);
constexpr ImU32 kMuted = IM_COL32(128, 128, 128, 255);
constexpr ImU32 kSecondary = IM_COL32(200, 200, 200, 255);
constexpr ImU32 kPending = IM_COL32(245, 185, 66, 255);  // amber: waits for Restart
constexpr ImU32 kPcTag = IM_COL32(120, 165, 225, 255);
constexpr ImU32 kRail = IM_COL32(20, 20, 20, 255);

enum : unsigned { kTagF10 = 1u, kTagPc = 2u, kTagRestart = 4u };

// Sizes follow the font (Roboto, as in the app), which follows the window's height.
float Scale() {
    return ImGui::GetFontSize() / 18.0f;
}

ImVec4 Color(ImU32 color) {
    return ImGui::ColorConvertU32ToFloat4(color);
}

struct Row {
    float x0 = 0.0f;
    float width = 0.0f;
    float control = 0.0f;
    ImGuiID id = 0;
};
Row g_row;
ImGuiID g_openHelp = 0;
int g_tab = 0;
std::array<int, 16> g_subTab{};

void Chip(const char* text, ImU32 color, bool filled) {
    ImGui::SameLine(0.0f, 6.0f * Scale());
    const ImVec2 size = ImGui::CalcTextSize(text);
    const float frame = ImGui::GetFrameHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float padX = 4.0f * Scale();
    const float boxH = size.y + 2.0f;
    const ImVec2 a(p.x, p.y + (frame - boxH) * 0.5f);
    const ImVec2 b(p.x + size.x + padX * 2.0f, a.y + boxH);
    ImDrawList* list = ImGui::GetWindowDrawList();
    if (filled) {
        list->AddRectFilled(a, b, color, 3.0f);
    } else {
        list->AddRect(a, b, color, 3.0f);
    }
    list->AddText(ImVec2(a.x + padX, a.y + 1.0f), filled ? IM_COL32_WHITE : color, text);
    ImGui::Dummy(ImVec2(b.x - a.x, frame));
}

// The name and its tags on the left; the cursor ends at the control column, whose width it returns.
float RowBegin(const char* name, unsigned tags = 0, const char* id = nullptr) {
    ImGui::PushID(id != nullptr ? id : name);
    g_row.id = ImGui::GetID("##row");
    g_row.x0 = ImGui::GetCursorPosX();
    g_row.width = ImGui::GetContentRegionAvail().x;
    g_row.control = std::min(330.0f * Scale(), g_row.width * 0.5f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(name);
    if (tags & kTagF10) Chip("F10", kAccent, true);
    if (tags & kTagPc) Chip("PC", kPcTag, false);
    if (tags & kTagRestart) Chip("Restart", kPending, false);
    const float info = ImGui::GetFrameHeight();
    ImGui::SameLine(g_row.x0 + g_row.width - info - ImGui::GetStyle().ItemSpacing.x - g_row.control);
    return g_row.control;
}

bool InfoButton(bool open) {
    const float d = ImGui::GetFrameHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##info", ImVec2(d, d));
    const ImU32 color = open || ImGui::IsItemHovered() ? kAccentHi : kMuted;
    ImDrawList* list = ImGui::GetWindowDrawList();
    const ImVec2 center(p.x + d * 0.5f, p.y + d * 0.5f);
    list->AddCircle(center, d * 0.36f, color, 0, 1.5f);
    const ImVec2 size = ImGui::CalcTextSize("i");
    list->AddText(ImVec2(center.x - size.x * 0.5f, center.y - size.y * 0.5f), color, "i");
    return clicked;
}

// The `i` slot is always there (empty without help), so every control column lines up.
void RowEnd(const char* help = nullptr) {
    const float info = ImGui::GetFrameHeight();
    ImGui::SameLine(g_row.x0 + g_row.width - info);
    if (help != nullptr) {
        const bool open = g_openHelp == g_row.id;
        if (InfoButton(open)) g_openHelp = open ? 0 : g_row.id;
    } else {
        ImGui::Dummy(ImVec2(info, info));
    }
    if (help != nullptr && g_openHelp == g_row.id) {
        ImGui::PushStyleColor(ImGuiCol_Text, Color(kSecondary));
        ImGui::PushTextWrapPos(g_row.x0 + g_row.width);
        ImGui::TextUnformatted(help);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }
    ImGui::PopID();
}

void Group(const char* title) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, Color(kAccentHi));
    ImGui::SeparatorText(title);
    ImGui::PopStyleColor();
}

void ButtonColors(bool on) {
    ImGui::PushStyleColor(ImGuiCol_Button, on ? kAccent : kFrame);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on ? kAccentHi : kTitle);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentHi);
}

// One choice of several, as buttons side by side.
bool Stepper(const char* const* labels, int count, int& value, float width);

// Each button as wide as its label plus an equal share of the rest; labels that do not fit side by side
// become a stepper instead of being cut off.
bool Segments(const char* const* labels, int count, int& value, float width) {
    bool changed = false;
    const float gap = 2.0f * Scale();
    const float pad = ImGui::GetStyle().FramePadding.x * 2.0f;
    float natural = gap * static_cast<float>(count - 1);
    for (int i = 0; i < count; ++i) natural += ImGui::CalcTextSize(labels[i]).x + pad;
    if (natural > width) return Stepper(labels, count, value, width);
    const float extra = (width - natural) / static_cast<float>(count);
    for (int i = 0; i < count; ++i) {
        if (i != 0) ImGui::SameLine(0.0f, gap);
        const bool on = value == i;
        ButtonColors(on);
        ImGui::PushID(i);
        if (ImGui::Button(labels[i], ImVec2(ImGui::CalcTextSize(labels[i]).x + pad + extra, 0.0f)) && !on) {
            value = i;
            changed = true;
        }
        ImGui::PopID();
        ImGui::PopStyleColor(3);
    }
    return changed;
}

// Several on/off choices as buttons that flow onto more lines inside the control column (a bit mask).
bool Flags(const char* const* labels, int count, int& bits, float width) {
    bool changed = false;
    const float gap = 2.0f * Scale();
    const float pad = ImGui::GetStyle().FramePadding.x * 2.0f;
    const float startX = ImGui::GetCursorPosX();
    float lineUsed = 0.0f;
    for (int i = 0; i < count; ++i) {
        const float w = ImGui::CalcTextSize(labels[i]).x + pad;
        if (i != 0) {
            if (lineUsed + gap + w <= width) {
                ImGui::SameLine(0.0f, gap);
                lineUsed += gap;
            } else {
                ImGui::SetCursorPosX(startX);
                lineUsed = 0.0f;
            }
        }
        lineUsed += w;
        const bool on = (bits & (1 << i)) != 0;
        ButtonColors(on);
        ImGui::PushID(i);
        if (ImGui::Button(labels[i], ImVec2(w, 0.0f))) {
            bits ^= 1 << i;
            changed = true;
        }
        ImGui::PopID();
        ImGui::PopStyleColor(3);
    }
    return changed;
}

bool Switch(bool& on, float width) {
    const float h = ImGui::GetFrameHeight();
    const float w = h * 1.9f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + width - w);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##switch", ImVec2(w, h));
    if (clicked) on = !on;
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* list = ImGui::GetWindowDrawList();
    const float r = h * 0.5f;
    list->AddRectFilled(p, ImVec2(p.x + w, p.y + h), on ? kAccent : kFrame, r);
    list->AddRect(p, ImVec2(p.x + w, p.y + h), on || hovered ? kAccentHi : kBorder, r);
    list->AddCircleFilled(ImVec2(on ? p.x + w - r : p.x + r, p.y + r), r - 4.0f, on ? IM_COL32_WHITE : kMuted);
    return clicked;
}

// A long list: < value >.
bool Stepper(const char* const* labels, int count, int& value, float width) {
    const float h = ImGui::GetFrameHeight();
    const float gap = 2.0f * Scale();
    bool changed = false;
    value = std::clamp(value, 0, count - 1);
    ButtonColors(false);
    ImGui::BeginDisabled(value <= 0);
    if (ImGui::Button("<", ImVec2(h, 0.0f))) {
        --value;
        changed = true;
    }
    ImGui::EndDisabled();
    ImGui::SameLine(0.0f, gap);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kFrame);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kFrame);
    ImGui::Button(labels[value], ImVec2(width - h * 2.0f - gap * 2.0f, 0.0f));
    ImGui::PopStyleColor(2);
    ImGui::SameLine(0.0f, gap);
    ImGui::BeginDisabled(value >= count - 1);
    if (ImGui::Button(">", ImVec2(h, 0.0f))) {
        ++value;
        changed = true;
    }
    ImGui::EndDisabled();
    ImGui::PopStyleColor(3);
    return changed;
}

void Value(const char* text, float width) {
    const float textWidth = ImGui::CalcTextSize(text).x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, width - textWidth));
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, Color(kSecondary));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

// Rows bound to a Config.toml [game] option.
void OptSwitch(const char* name, const char* key, const char* help = nullptr, unsigned tags = 0) {
    const float width = RowBegin(name, tags, key);
    bool on = OptB(key);
    if (Switch(on, width)) SetOpt(key, on ? 1 : 0);
    RowEnd(help);
}

void OptSegments(const char* name, const char* key, const char* const* labels, int count, const char* help = nullptr,
                 unsigned tags = 0) {
    const float width = RowBegin(name, tags, key);
    int value = std::clamp(OptI(key), 0, count - 1);
    if (Segments(labels, count, value, width)) SetOpt(key, value);
    RowEnd(help);
}

// A stepper over fixed values (the Android sliders' steps).
template <typename T, size_t N>
void OptSteps(const char* name, const char* key, const std::array<T, N>& values, const char* const* labels,
              const char* help = nullptr, unsigned tags = 0) {
    const float width = RowBegin(name, tags, key);
    const double current = Opt(key);
    int index = 0;
    for (size_t i = 0; i < N; ++i) {
        const double diff = std::fabs(static_cast<double>(values[i]) - current);
        const double best = std::fabs(static_cast<double>(values[index]) - current);
        // <= prefers the higher step on an exact tie (legacy 2.5 -> 3.0, 2.25 -> 2.0, 2.75 -> 3.0).
        if (diff <= best + 1e-6) {
            index = static_cast<int>(i);
        }
    }
    if (Stepper(labels, static_cast<int>(N), index, width)) SetOpt(key, static_cast<double>(values[index]));
    RowEnd(help);
}

// Same steps as Android Settings > Controls (AppSettings.SENS_STEPS): 25%..200%, then 3x..6x.
constexpr std::array<float, 12> kSensitivities{0.25f, 0.5f, 0.75f, 1.0f, 1.25f, 1.5f,
                                               1.75f, 2.0f, 3.0f,  4.0f, 5.0f,  6.0f};
constexpr const char* kSensitivityLabels[] = {"25%",  "50%",  "75%", "100%", "125%", "150%",
                                              "175%", "200%", "3x",  "4x",   "5x",   "6x"};

// --- tabs ---------------------------------------------------------------------------------------------

void ScreenRows() {
    {
        static constexpr const char* kLangLabels[] = {
            "English", "Espanol", "Francais", "Deutsch", "Italiano", "Japanese", "Auto",
        };
        const float width = RowBegin("Game Language", kTagRestart, "game_language");
        int lang = std::clamp(OptI("game_language"), 0, 6);
        if (Stepper(kLangLabels, 7, lang, width)) SetOpt("game_language", lang);
        RowEnd("In-game text and subtitles from the US disc (voices stay English). Takes effect after restarting the game.");
    }
#if defined(__ANDROID__)
    {
        // Values 0 4:3, 1 16:9, 2 Fill, 4 4:3 Full; 3 (Fill + Bars, removed in 2.0) shows as Fill.
        static constexpr const char* kLabels[] = {"Original 4:3", "16:9", "Fill Screen", "4:3 Full"};
        static constexpr int kValues[] = {0, 1, 2, 4};
        const float width = RowBegin("Aspect Ratio", kTagRestart);
        const int mode = OptI("aspect_mode");
        int index = mode == 4 ? 3 : std::clamp(mode, 0, 2);
        if (Segments(kLabels, 4, index, width)) SetOpt("aspect_mode", kValues[index]);
        RowEnd("The shape of the picture. Switching between 4:3 and widescreen takes effect after a restart.");
    }
    OptSwitch("Real Widescreen", "real_widescreen",
              "Widens the 3D view on screens wider than 16:9 instead of stretching it. Works only with Aspect Ratio "
              "Fill Screen. Menus, Load/Save, scope and movies stay undistorted.");
    {
        static constexpr std::array<float, 9> kAndroidResScales{0.0f, 0.5f, 0.75f, 1.0f, 1.125f, 1.5f, 2.0f, 3.0f, 4.0f};
        static constexpr const char* kAndroidResLabels[] = {
            "Match screen", "0.5x (240p)", "0.75x (360p)", "1x (480p)", "540p",
            "1.5x (720p)",  "2x (960p)",   "3x (1440p)",   "4x (1920p)",
        };
        OptSteps("Render Resolution", "resolution_scale", kAndroidResScales, kAndroidResLabels,
                 "The size the game draws at, in steps of the Wii's 480 lines.");
    }
#else
    {
        const DisplaySettings::Settings display = DisplaySettings::Current();
        static constexpr const char* kLabels[] = {"Original 4:3", "16:9", "Fill Window"};
        int index = 0;
        for (size_t i = 0; i < kAspects.size(); ++i) {
            if (kAspects[i].mode == display.aspect) index = static_cast<int>(i);
        }
        const float width = RowBegin("Aspect Ratio", kTagRestart);
        if (Segments(kLabels, 3, index, width)) SetAspectMode(kAspects[static_cast<size_t>(index)].mode);
        RowEnd("The shape of the picture. Switching between 4:3 and widescreen takes effect after a restart.");
    }
    {
        bool rw = DisplaySettings::RealWidescreen();
        const float width = RowBegin("Real Widescreen");
        if (Switch(rw, width)) {
            DisplaySettings::SetRealWidescreen(rw);
            RuntimeConfigFile::SetRealWidescreen(rw);
        }
        RowEnd("Widens the 3D view on windows wider than 16:9 instead of stretching it. Works only with Aspect Ratio "
               "Fill Window. Menus, Load/Save, scope and movies stay undistorted.");
    }
    {
        std::array<const char*, kResolutions.size()> labels{};
        int index = 3;
        for (size_t i = 0; i < kResolutions.size(); ++i) {
            labels[i] = kResolutions[i].label;
            if (std::fabs(kResolutions[i].scale - g_resolutionScale) < 0.001f) index = static_cast<int>(i);
        }
        const float width = RowBegin("Render Resolution");
        if (Stepper(labels.data(), static_cast<int>(labels.size()), index, width)) {
            SetResolutionScale(kResolutions[static_cast<size_t>(index)].scale);
            LimitResolutionForFrameRate();
        }
        RowEnd("The size the game draws at. 6x and 8x are not offered at 120 and 180 FPS.");
    }
    {
        static constexpr const char* kLabels[] = {"Windowed", "Borderless", "Fullscreen"};
        int mode = g_displayMode;
        const float width = RowBegin("Window Mode", kTagPc);
        if (Segments(kLabels, 3, mode, width)) {
            aurora_set_display_mode(static_cast<AuroraDisplayMode>(mode));
            PersistDisplayModeIfChanged();
        }
        RowEnd("F11 switches between windowed and borderless too.");
    }
#endif
    {
        static constexpr std::array<int, 11> kLevels{-50, -40, -30, -20, -10, 0, 10, 20, 30, 40, 50};
        static constexpr const char* kLabels[] = {"-50", "-40", "-30", "-20", "-10", "0", "+10", "+20", "+30", "+40", "+50"};
        OptSteps("Brightness", "brightness", kLevels, kLabels, "The game's own brightness filter; 0 is the game's default.");
    }
    {
        uint32_t w = 0;
        uint32_t h = 0;
        AuroraGetPictureSize(&w, &h);
        char text[48];
        std::snprintf(text, sizeof(text), "%ux%u", w, h);
        Value(text, RowBegin("Rendering", kTagF10));
        RowEnd();
    }
}

void GameplayRows() {
    static constexpr const char* kLasers[] = {"Red", "Blue", "Yellow", "Green"};
    OptSegments("Laser Color", "laser_color", kLasers, 4, "The color of the laser sight and its dot.");
    static constexpr const char* kCrosshairs[] = {"Off", "+", "Dot"};
    OptSegments("Crosshair", "crosshair", kCrosshairs, 3,
                "A sight where the laser hits while aiming, shown even when the laser is hidden.");
    ImGui::BeginDisabled(OptI("crosshair") == 0);
    static constexpr std::array<int, 6> kSizes{50, 75, 100, 125, 150, 200};
    static constexpr const char* kSizeLabels[] = {"50%", "75%", "100%", "125%", "150%", "200%"};
    OptSteps("Crosshair Size", "crosshair_size", kSizes, kSizeLabels, "How big the aiming crosshair is on screen.");
    ImGui::EndDisabled();
    static constexpr const char* kDistances[] = {"Default", "1x", "2x", "3x"};
    OptSegments("Camera Distance", "camera_distance", kDistances, 4,
                "Moves the shoulder camera farther back behind the player at the normal field of view, including "
                "while aiming. Cutscenes, the scope, tight spaces, menus and Separate Ways keep the normal view. The farther the camera, "
                "the more of the world is drawn, so 2x and 3x cost more GPU (and some CPU); lower it if the game slows down.");
}

void SpeedrunRows() {
    OptSwitch("Speedrun Mode", "speedrun_mode",
              "A timer with Loadless Time (LRT), In-Game Time (IGT), optional RTA and chapter splits, "
              "also saved to speedrun.csv. Cheats and Stage Select are off while it is on.");
    ImGui::BeginDisabled(!OptB("speedrun_mode"));
    static constexpr const char* kLayouts[] = {"Compact", "LiveSplit"};
    OptSegments("Timer Layout", "speedrun_layout", kLayouts, 2,
                "Compact shows two lines; LiveSplit adds a split list, delta vs personal best, previous segment and sum of best.");
    {
        static constexpr const char* kClocks[] = {"LRT", "IGT", "RTA"};
        const int all = OptI("speedrun_shows");
        int bits = (all & 3) | ((all & 32) ? 4 : 0);
        const float width = RowBegin("Clocks Shown");
        if (Flags(kClocks, 3, bits, width)) {
            SetOpt("speedrun_shows", (all & ~35) | (bits & 3) | ((bits & 4) ? 32 : 0));
        }
        RowEnd("LRT pauses during doors and room loads; IGT is the game's play clock (counts doors, pauses in the pause menu); RTA is real time.");
    }
    {
        static constexpr const char* kSplits[] = {"Chapter", "Last split"};
        const int all = OptI("speedrun_shows");
        int bits = (all >> 2) & 3;
        const float width = RowBegin("Chapter Splits");
        if (Flags(kSplits, 2, bits, width)) {
            SetOpt("speedrun_shows", (all & ~12) | ((bits & 3) << 2));
        }
        RowEnd("Shows the current chapter and the time of the chapter just finished in Compact layout.");
    }
    if (OptI("speedrun_layout") == GameTweaks::kSpeedrunLayoutLiveSplit) {
        static constexpr const char* kMainClocks[] = {"LRT", "IGT", "RTA"};
        OptSegments("Main Timer", "speedrun_main_clock", kMainClocks, 3,
                    "Which clock is shown large and used for splits, personal best and best segments.");
        {
            static constexpr const char* kComps[] = {"Splits", "Main Timer", "Other Clocks", "Prev Seg", "Sum of Best"};
            int bits = OptI("speedrun_components") & 31;
            const float width = RowBegin("LiveSplit Parts");
            if (Flags(kComps, 5, bits, width)) SetOpt("speedrun_components", bits);
            RowEnd("Turn individual LiveSplit panel components on or off.");
        }
        static constexpr std::array<int, 5> kSplitRowVals{3, 5, 7, 10, 19};
        static constexpr const char* kSplitRowLabels[] = {"3", "5", "7", "10", "All"};
        OptSteps("Split Rows", "speedrun_split_rows", kSplitRowVals, kSplitRowLabels,
                 "How many chapters are visible at once in the LiveSplit split list.");
    }
    static constexpr const char* kColors[] = {"Classic", "Crimson", "Cyan", "Contrast"};
    OptSegments("Timer Colors", "speedrun_color", kColors, 4);
    static constexpr const char* kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
    OptSegments("Timer Corner", "speedrun_corner", kCorners, 4,
                "Placed inside the game picture (4:3 / 16:9 area); full-screen stretch uses the screen edge.");
    static constexpr std::array<int, 9> kOffsets{-200, -120, -60, -20, 0, 20, 60, 120, 200};
    static constexpr const char* kOffsetLabels[] = {"-200", "-120", "-60", "-20", "0", "+20", "+60", "+120", "+200"};
    OptSteps("Timer X Offset", "speedrun_offset_x", kOffsets, kOffsetLabels);
    OptSteps("Timer Y Offset", "speedrun_offset_y", kOffsets, kOffsetLabels);
    static constexpr std::array<int, 6> kMargins{0, 4, 6, 12, 20, 32};
    static constexpr const char* kMarginLabels[] = {"0", "4", "6", "12", "20", "32"};
    OptSteps("Timer Margin", "speedrun_margin", kMargins, kMarginLabels);
    static constexpr std::array<int, 7> kSizes{50, 75, 100, 125, 150, 200, 250};
    static constexpr const char* kSizeLabels[] = {"50%", "75%", "100%", "125%", "150%", "200%", "250%"};
    OptSteps("Timer Size", "speedrun_size", kSizes, kSizeLabels, "How big the timer's text is.");
    static constexpr std::array<int, 6> kOpacities{0, 20, 40, 60, 80, 100};
    static constexpr const char* kOpacityLabels[] = {"0%", "20%", "40%", "60%", "80%", "100%"};
    OptSteps("Timer Background", "speedrun_opacity", kOpacities, kOpacityLabels,
             "How dark the box behind the timer is; 0% leaves the text alone.");
    static constexpr const char* kPauseFlags[] = {"Doors / Loads", "Pause Menu", "F10 / Bg"};
    {
        int bits = OptI("speedrun_pauses") & 7;
        const float width = RowBegin("LRT Pauses On");
        if (Flags(kPauseFlags, 3, bits, width)) SetOpt("speedrun_pauses", bits);
        RowEnd("Default: Doors / Loads, Pause Menu, and F10 / Background.");
    }
    {
        int bits = OptI("speedrun_pause_igt") & 7;
        const float width = RowBegin("IGT Pauses On");
        if (Flags(kPauseFlags, 3, bits, width)) SetOpt("speedrun_pause_igt", bits);
        RowEnd("Default: Pause Menu and F10 / Background (door loads keep counting, like Steam).");
    }
    {
        int bits = OptI("speedrun_pause_rta") & 7;
        const float width = RowBegin("RTA Pauses On");
        if (Flags(kPauseFlags, 3, bits, width)) SetOpt("speedrun_pause_rta", bits);
        RowEnd("Default: none (real time runs continuously).");
    }
    static constexpr const char* kStarts[] = {"New Game", "Player Control", "Manual"};
    OptSegments("Timer Start", "speedrun_start", kStarts, 3,
                "When the timer begins: at New Game, on the first frame Leon can move in 1-1, or only when you "
                "press Start Timer (F9 on PC). Changing it applies to the next run.");
    static constexpr const char* kEnds[] = {"Jetski End", "Jetski Cutscene", "Results", "After Results", "Ch 5-4"};
    OptSegments("Timer End", "speedrun_end", kEnds, 5,
                "When the run finishes and stops all clocks. Jetski End (default) stops on the black frame right after "
                "the final jetski escape cutscene (Steam rule).");
    {
        static double s_startedAt = -10.0, s_resetAt = -10.0;
        const float width = RowBegin("Timer Controls");
        const bool running = GameTweaks::SpeedrunTimerRunning();
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float btnW = (width - gap) * 0.5f;
        ImGui::BeginDisabled(running);
        const bool startedRecent = ImGui::GetTime() - s_startedAt < 2.0;
        if (ImGui::Button(startedRecent && !running ? "Starting..." : "Start Timer", ImVec2(btnW, 0.0f))) {
            GameTweaks::StartSpeedrunTimer();
            s_startedAt = ImGui::GetTime();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        const bool resetRecent = ImGui::GetTime() - s_resetAt < 2.0;
        if (ImGui::Button(resetRecent ? "Reset!" : "Reset Timer", ImVec2(btnW, 0.0f))) {
            GameTweaks::ResetSpeedrunTimer();
            s_resetAt = ImGui::GetTime();
        }
        RowEnd("Start Timer begins a Manual (or waiting) run; on PC, F9 also starts it without opening F10. "
               "Reset Timer clears the current run and writes a reset line to speedrun.csv.");
    }
    {
        const int all = OptI("speedrun_shows");
        bool save = (all & 16) != 0;
        const float width = RowBegin("Save Splits");
        if (Switch(save, width)) SetOpt("speedrun_shows", save ? (all | 16) : (all & ~16));
        RowEnd("Each run's start, chapter splits and finish also go to speedrun.csv beside Config.toml.");
    }
    ImGui::EndDisabled();
    {
        static double s_clearedAt = -10.0, s_pbConfirmAt = -10.0, s_pbClearedAt = -10.0;
        const float width = RowBegin("Splits & PB");
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        const float btnW = (width - gap) * 0.5f;
        const bool recent = ImGui::GetTime() - s_clearedAt < 3.0;
        if (ImGui::Button(recent ? "CSV Cleared" : "Clear speedrun.csv", ImVec2(btnW, 0.0f))) {
            if (GameTweaks::ClearSpeedrunSplits()) s_clearedAt = ImGui::GetTime();
        }
        ImGui::SameLine();
        const bool confirming = ImGui::GetTime() - s_pbConfirmAt < 4.0;
        const bool pbCleared = ImGui::GetTime() - s_pbClearedAt < 3.0;
        if (ImGui::Button(pbCleared ? "PB Reset!" : (confirming ? "Confirm Reset PB" : "Reset PB"), ImVec2(btnW, 0.0f))) {
            if (confirming) {
                if (GameTweaks::ResetSpeedrunPb()) s_pbClearedAt = ImGui::GetTime();
                s_pbConfirmAt = -10.0;
            } else {
                s_pbConfirmAt = ImGui::GetTime();
            }
        }
        RowEnd("Deletes speedrun.csv or resets your saved personal best and best segments (speedrun-pb.json). Tap Reset PB twice to confirm.");
    }
}

void MinimapRows() {
    OptSwitch("Minimap", "minimap", "A small map of the room in a corner: its walls, Leon's arrow and the enemies.");
    ImGui::BeginDisabled(!OptB("minimap"));
    {
        static constexpr const char* kMarkers[] = {"Enemies", "Ashley / Luis", "Animals", "Items"};
        int bits = OptI("minimap_markers") & 15;
        const float width = RowBegin("Minimap Shows");
        if (Flags(kMarkers, 4, bits, width)) SetOpt("minimap_markers", bits);
        RowEnd("Enemies are dark red, bright red once they have spotted Leon; bosses purple; Ashley yellow, Luis "
               "blue; animals grey. Items are diamonds: green healing, amber ammo, blue the rest.");
    }
    static constexpr const char* kTurns[] = {"With the camera", "North up"};
    OptSegments("Minimap Turns", "minimap_orientation", kTurns, 2,
                "With the camera: up is where the camera looks. North up: fixed.");
    static constexpr const char* kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
    OptSegments("Minimap Corner", "minimap_corner", kCorners, 4);
    static constexpr const char* kZooms[] = {"Near", "Medium", "Far"};
    OptSegments("Minimap Zoom", "minimap_zoom", kZooms, 3);
    static constexpr std::array<int, 10> kSizes{15, 20, 25, 30, 35, 40, 45, 50, 55, 60};
    static constexpr const char* kSizeLabels[] = {"15%", "20%", "25%", "30%", "35%", "40%", "45%", "50%", "55%", "60%"};
    OptSteps("Minimap Size", "minimap_size", kSizes, kSizeLabels, "Its size as a share of the screen's height.");
    static constexpr std::array<int, 9> kOpacities{20, 30, 40, 50, 60, 70, 80, 90, 100};
    static constexpr const char* kOpacityLabels[] = {"20%", "30%", "40%", "50%", "60%", "70%", "80%", "90%", "100%"};
    OptSteps("Minimap Opacity", "minimap_opacity", kOpacities, kOpacityLabels, "How see-through the minimap is.");
    ImGui::EndDisabled();
}

#if !defined(__ANDROID__)
void SaveOverlayItems(uint32_t items) {
    g_overlayItems.store(items, std::memory_order_relaxed);
    RuntimeConfigFile::WriteSetting("video", "overlay_items", std::to_string(items));
}
#endif

void OverlayRows() {
#if defined(__ANDROID__)
    OptSwitch("Performance Overlay", "show_fps");
    ImGui::BeginDisabled(!OptB("show_fps"));
    {
        static constexpr const char* kStyles[] = {"Bar", "Minimal"};
        OptSegments("Overlay Style", "overlay_style", kStyles, 2);
    }
    {
        static constexpr const char* kItems[] = {"FPS", "CPU %", "GPU %", "Battery", "Temp", "Details"};
        int bits = OptI("overlay_items") & 63;
        const float width = RowBegin("Overlay Items");
        if (Flags(kItems, 6, bits, width)) SetOpt("overlay_items", bits);
        RowEnd("FPS counts the frames the game really draws a second. CPU is how busy the game's thread is: near "
               "100% means the CPU is the limit.");
    }
    OptSwitch("Frame Graph", "frame_graph", "Frame times under the counter.");
    ImGui::EndDisabled();
#else
    {
        const float width = RowBegin("Performance Overlay");
        bool on = g_showFps;
        if (Switch(on, width)) SetShowFps(on);
        RowEnd();
    }
    ImGui::BeginDisabled(!g_showFps);
    const uint32_t items = g_overlayItems.load(std::memory_order_relaxed);
    {
        static constexpr const char* kStyles[] = {"Bar", "Minimal"};
        int style = (items & kOverlayMinimal) != 0 ? 1 : 0;
        const float width = RowBegin("Overlay Style");
        if (Segments(kStyles, 2, style, width)) {
            SaveOverlayItems(style != 0 ? (items | kOverlayMinimal) : (items & ~kOverlayMinimal));
        }
        RowEnd();
    }
    {
        static constexpr const char* kItems[] = {"FPS", "CPU %", "GPU %", "Battery", "Temp", "Details"};
        int bits = static_cast<int>(items & 63u);
        const float width = RowBegin("Overlay Items");
        if (Flags(kItems, 6, bits, width)) SaveOverlayItems((items & ~63u) | static_cast<uint32_t>(bits));
        RowEnd("FPS counts the frames the game really draws a second. CPU is how busy the game's thread is: near "
               "100% means the CPU is the limit.");
    }
    {
        const float width = RowBegin("Frame Graph", kTagF10);
        bool on = g_frameGraph;
        if (Switch(on, width)) SetFrameGraph(on);
        RowEnd("Frame times under the counter.");
    }
    ImGui::EndDisabled();
#endif
}

void GraphicsRows() {
    Group("Picture");
    {
        static constexpr const char* kUpscalers[] = {"Off", "FSR Light", "FSR Full", "SGSR"};
#if defined(__ANDROID__)
        OptSegments("Upscaler", "fsr", kUpscalers, 4,
                    "Keeps a picture rendered below the screen's resolution sharp when it is stretched.");
#else
        int mode = std::clamp(aurora_get_fsr(), 0, 3);
        const float width = RowBegin("Upscaler");
        if (Segments(kUpscalers, 4, mode, width)) {
            aurora_set_fsr(mode);
            RuntimeConfigFile::SetFsr(aurora_get_fsr());
        }
        RowEnd("Keeps a picture rendered below the window's resolution sharp when it is stretched.");
#endif
    }
    static constexpr const char* kDetails[] = {"Original", "Sharp", "Sharpest"};
    OptSegments("Texture Detail", "texture_filter", kDetails, 3,
                "Keeps the ground, walls and characters sharp at low Render Resolution.", kTagRestart);
#if !defined(__ANDROID__)
    {
        bool bloomOff = (g_disabledPostProcessingPaths & 0x10u) != 0;
        const float width = RowBegin("Disable Bloom", kTagF10);
        if (Switch(bloomOff, width)) {
            g_disabledPostProcessingPaths = bloomOff ? (g_disabledPostProcessingPaths | 0x10u)
                                                     : (g_disabledPostProcessingPaths & ~0x10u);
            RuntimeGameGraphicsOptions::SetDisabledPostProcessingPaths(g_disabledPostProcessingPaths);
            RuntimeConfigFile::SetDisabledPostProcessingPaths(g_disabledPostProcessingPaths);
        }
        RowEnd("Applied when the next scene renderer is created.");
    }
    {
        const float width = RowBegin("Disable Copy Filter", kTagF10);
        if (Switch(g_disableCopyFilter, width)) {
            aurora_set_disable_copy_filter(g_disableCopyFilter);
            RuntimeConfigFile::SetDisableCopyFilter(g_disableCopyFilter);
        }
        RowEnd("Turns off the Wii copy filter (a slight blur on the game picture).");
    }
#endif
    Group("Renderer");
    Value(GraphicsApiDisplayName(), RowBegin("Graphics API"));
    RowEnd();
#if !defined(__ANDROID__)
    {
        const float width = RowBegin("Skip Draws While Shaders Compile", kTagF10);
        if (Switch(g_skipUnreadyPipelines, width)) {
            aurora_set_skip_unready_pipelines(g_skipUnreadyPipelines);
            RuntimeConfigFile::SetSkipUnreadyPipelines(g_skipUnreadyPipelines);
        }
        RowEnd("Avoids stutter: an object can be missing for a moment the first time it is seen.");
    }
#endif
}

void PerformanceRows() {
    Group("Frame Rate");
#if defined(__ANDROID__)
    {
        static constexpr const char* kAndroidSixty[] = {"Off", "Lite", "Adaptive", "Full"};
        OptSegments("60 FPS", "sixty_fps_mode", kAndroidSixty, 4,
                    "The game keeps its own 30 fps and the phone draws a picture in between. Lite redraws only what "
                    "moves; Adaptive holds a steady 30 where the phone cannot keep 60; Full redraws everything.",
                    kTagRestart);
    }
#else
    {
        static constexpr const char* kModes[] = {"Off", "60", "120", "180"};
        int mode = g_frameInterpolationMode;
        const float width = RowBegin("60 FPS");
        if (Segments(kModes, 4, mode, width)) {
            g_frameInterpolationMode = mode;
            const uint32_t targetFps = kFrameInterpolationTargetFps[static_cast<size_t>(mode)];
            aurora_set_frame_interpolation_fps(targetFps);
            RuntimeConfigFile::SetFrameInterpolationFps(targetFps);
            LimitResolutionForFrameRate();
            if (aurora_get_display_mode() == AURORA_DISPLAY_MODE_EXCLUSIVE) {
                aurora_set_display_mode(AURORA_DISPLAY_MODE_EXCLUSIVE);
            }
        }
        RowEnd("The game keeps its own 30 fps and pictures in between are drawn. 120 and 180 are for high "
               "refresh monitors. You might see visual artifacts.");
    }
#endif
    static constexpr const char* kSkips[] = {"Off", "Auto", "Always"};
    OptSegments("Frameskip", "frameskip", kSkips, 3,
                "Leaves out drawing some frames so a slow GPU keeps the game at full speed.");
    OptSwitch("Even Frame Pacing", "picture_hold",
              "With V-Sync, a picture that is ready early waits one refresh so every picture stays on screen as "
              "long. Turn it on for live streams and screen recordings: viewers see smooth motion instead of "
              "stutter. Up to one refresh more input delay, felt most on weak hardware.");
    OptSwitch("Present Every Refresh (recording / streaming)", "present_every_refresh",
              "Re-presents the last frame on display refreshes with no new game picture, keeping a steady 60 Hz "
              "stream for screen recorders and live streams. Uses slightly more GPU and battery; off by default.");
#if !defined(__ANDROID__)
    {
        const float width = RowBegin("V-Sync", kTagPc);
        bool on = g_vsync.load();
        if (Switch(on, width)) SetVSync(on);
        RowEnd();
    }
#endif
    Group("Effects");
    static constexpr const char* kFogLevels[] = {"Full", "Light", "Off"};
    OptSegments("Fog", "fog_level", kFogLevels, 3,
                "Full: original distance haze and drifting fog, dust and rain. Light: removes the heavy drifting "
                "fog and dust layers while keeping softer distance haze so far areas stay visible. Off: removes "
                "all fog (far areas can look dark).");
    static constexpr const char* kDistances[] = {"Full", "Medium", "Short"};
    OptSegments("Draw Distance", "draw_distance", kDistances, 3,
                "How far away the game still draws trees, houses and enemies.");
}

void KeyboardAimRows();
void MouseAimRows();

void AimRows() {
    ImGui::PushID("gamepad");
    Group("Gamepad");
    OptSteps("Camera Sensitivity", "gamepad_camera_sensitivity", kSensitivities, kSensitivityLabels,
             "How fast the right stick turns the camera.");
    OptSteps("Aim Sensitivity", "gamepad_aim_sensitivity", kSensitivities, kSensitivityLabels,
             "How fast the stick moves the sight while aiming.");
    static constexpr const char* kPadCameras[] = {"Free", "Locked"};
    OptSegments("Gamepad Camera", "gamepad_camera_locked", kPadCameras, 2,
                "Free: the right stick looks around and Leon keeps facing ahead. Locked: the right stick turns "
                "Leon with the camera and tilts it up and down.");
    OptSwitch("Invert Camera Y", "invert_right_y", "Pushing the right stick up looks down.");
    OptSwitch("Invert Aim Y", "gamepad_invert_aim_y", "Pushing the stick up moves the sight down while aiming.");
    OptSwitch("Swap Sticks", "swap_sticks", "The right stick moves Leon and the left stick turns the camera.");
    ImGui::PopID();
    KeyboardAimRows();
    MouseAimRows();
}

void KeyboardAimRows() {
    ImGui::PushID("keyboard");
    Group("Keyboard");
    OptSteps("Camera Sensitivity", "keyboard_camera_sensitivity", kSensitivities, kSensitivityLabels,
             "How fast the camera keys turn the camera.");
    OptSteps("Aim Sensitivity", "keyboard_aim_sensitivity", kSensitivities, kSensitivityLabels,
             "How fast the movement keys move the sight while aiming.");
    OptSwitch("Invert Camera Y", "keyboard_invert_camera_y", "The camera up key looks down.");
    ImGui::PopID();
}

void MouseAimRows() {
    ImGui::PushID("mouse");
    Group("Mouse");
    ImGui::BeginDisabled(!OptB("mouse_aim"));
    static constexpr const char* kMouseCameras[] = {"Free", "Locked"};
    OptSegments("Mouse Camera", "mouse_camera_locked", kMouseCameras, 2,
                "Free: the mouse looks around like the right stick and Leon keeps facing ahead. Locked: the mouse "
                "turns Leon with the camera.");
    OptSteps("Camera Sensitivity", "mouse_camera_sensitivity", kSensitivities, kSensitivityLabels,
             "How fast the mouse moves the camera.");
    OptSteps("Aim Sensitivity", "mouse_aim_sensitivity", kSensitivities, kSensitivityLabels,
             "How fast the mouse moves the sight while aiming.");
    OptSwitch("Invert Camera Y", "mouse_invert_camera_y", "Moving the mouse up looks down.");
    OptSwitch("Invert Aim Y", "mouse_invert_aim_y", "Moving the mouse up moves the sight down while aiming.");
    ImGui::EndDisabled();
    ImGui::PopID();
}

void ComfortRows() {
    OptSwitch("Alternate Controls", "alt_controls",
              "LT / L2 aims, RT / R2 fires, LB / L1 readies the knife, RB / R1 runs.");
    OptSwitch("Auto Run", "auto_run", "Pushing the stick forward runs without holding B. Hold B to walk.");
    OptSwitch("Toggle Aim", "toggle_aim", "Press R once to aim and again to lower the weapon.");
    OptSwitch("Toggle Run", "toggle_run", "Press B once and Leon keeps running, press it again to walk.");
    OptSwitch("Easy QTE", "tap_qte",
              "When a button prompt flashes up (dodge, mash, shake off), any button, key, click or tap "
              "presses its buttons. Press again and again to mash.");
#if defined(__ANDROID__)
    {
        static constexpr const char* kVibLabels[] = {"Auto", "Phone", "Controller", "Off"};
        OptSegments("Game Vibration", "game_vibration", kVibLabels, 4,
                    "Rumble for shots and hits. Auto vibrates the controller when it supports it (Android 12+), "
                    "otherwise the phone.");
    }
#else
    {
        const float width = RowBegin("Game Vibration");
        if (Switch(g_rumbleEnabled, width)) {
            PAD_HLE_SetRumbleEnabled(g_rumbleEnabled);
            WPAD_HLE_SetRumbleEnabled(g_rumbleEnabled);
            RuntimeConfigFile::SetRumbleEnabled(g_rumbleEnabled);
            if (!g_rumbleEnabled) {
                // Stop whatever is already running: the game will not send another
                // motor command until its own state machine decides to.
                constexpr std::array<uint32_t, PAD_MAX_CONTROLLERS> stopAll{
                    PAD_MOTOR_STOP_HARD, PAD_MOTOR_STOP_HARD, PAD_MOTOR_STOP_HARD, PAD_MOTOR_STOP_HARD,
                };
                PADControlAllMotors(stopAll.data());
                WPAD_HLE_StopAllMotors();
            }
        }
        RowEnd("Rumble for shots and hits on connected controllers (applies to every port).");
    }
#endif
    Group("Macro");
    OptSwitch("Macro", "macro_buttons",
              "Your own buttons that press several game buttons for you, in order (for example aim + fire, "
              "or three knife slashes). Off by default. Not available in Netplay and Speedrun Mode.");
#if !defined(__ANDROID__)
    if (OptB("macro_buttons")) {
        static std::vector<Macro::MacroDef> s_macros;
        static bool s_loaded = false;
        static int s_selected = -1;
        if (!s_loaded) {
            Macro::LoadMacrosFromDisk();
            s_macros = Macro::GetMacrosCopy();
            s_loaded = true;
        }
        const auto commit = [&]() {
            Macro::SetMacros(s_macros);
            Macro::SaveMacrosToDisk();
        };
        {
            const float width = RowBegin("Macros");
            ButtonColors(true);
            ImGui::BeginDisabled(static_cast<int>(s_macros.size()) >= Macro::kMaxMacros);
            if (ImGui::Button("Add Macro", ImVec2(width, 0.0f))) {
                int nextId = 0;
                for (; nextId < Macro::kMaxMacros; ++nextId) {
                    bool used = false;
                    for (const auto& m : s_macros) if (m.id == nextId) used = true;
                    if (!used) break;
                }
                Macro::MacroDef m;
                m.id = nextId;
                m.name = "Macro " + std::to_string(nextId + 1);
                m.label = "M" + std::to_string(nextId + 1);
                m.trigger = Macro::kTriggerPress;
                Macro::Step st;
                st.touchBits = VirtualRemote::kTouchR | VirtualRemote::kTouchA;
                st.holdFrames = 6;
                st.gapFrames = 2;
                m.steps.push_back(st);
                s_macros.push_back(std::move(m));
                s_selected = static_cast<int>(s_macros.size()) - 1;
                commit();
            }
            ImGui::EndDisabled();
            ImGui::PopStyleColor(3);
            RowEnd("Saved to macros.json next to Config.toml (up to 12 macros, 32 steps each).");
        }
        static constexpr const char* kTriggers[] = {"Press", "Hold", "Toggle"};
        for (int i = 0; i < static_cast<int>(s_macros.size()); ++i) {
            auto& m = s_macros[i];
            ImGui::PushID(i);
            const std::string title = m.name + " [" + m.label + "] (" + std::to_string(m.steps.size()) + " st)";
            const float width = RowBegin(title.c_str());
            const float gap = 6.0f * Scale();
            const float delW = ImGui::CalcTextSize("Delete").x + ImGui::GetStyle().FramePadding.x * 2.0f;
            const float mainW = std::max(60.0f * Scale(), width - delW - gap);
            int trig = std::clamp(m.trigger, 0, 2);
            if (Segments(kTriggers, 3, trig, mainW)) {
                m.trigger = trig;
                commit();
            }
            ImGui::SameLine(0.0f, gap);
            ButtonColors(false);
            if (ImGui::Button("Delete", ImVec2(delW, 0.0f))) {
                s_macros.erase(s_macros.begin() + i);
                if (s_selected >= static_cast<int>(s_macros.size())) s_selected = -1;
                commit();
                ImGui::PopStyleColor(3);
                RowEnd(nullptr);
                ImGui::PopID();
                break;
            }
            ImGui::PopStyleColor(3);
            RowEnd("Press plays once, Hold repeats while held, Toggle starts and stops.");
            ImGui::PopID();
        }
    }
#endif
}

void GamepadRows() {
    static constexpr std::array<int, 7> kDeadZones{0, 5, 10, 15, 20, 25, 30};
    static constexpr const char* kDeadZoneLabels[] = {"0%", "5%", "10%", "15%", "20%", "25%", "30%"};
    OptSteps("Stick Dead Zone", "stick_dead_zone", kDeadZones, kDeadZoneLabels,
             "How far a stick must move before it counts.");
    static constexpr std::array<int, 11> kRanges{50, 55, 60, 65, 70, 75, 80, 85, 90, 95, 100};
    static constexpr const char* kRangeLabels[] = {"50%", "55%", "60%", "65%", "70%", "75%",
                                                   "80%", "85%", "90%", "95%", "100%"};
    OptSteps("Stick Range", "stick_range", kRanges, kRangeLabels, "How far a stick must move to count as a full push.");
    Group("Controllers");
    DrawControllerSettings(false);
}

void KeyboardMouseRows() {
    OptSwitch("Mouse Aim", "mouse_aim",
              "Click the game to capture the mouse. Right button aims (R), left button fires, the mouse moves the "
              "sight and turns Leon. Esc or F10 lets the mouse go.");
#if defined(__ANDROID__)
    // Android: F10 is the only home of the keyboard and mouse settings (the app's Settings point here).
    MouseAimRows();
    KeyboardAimRows();
#endif
    DrawClassicKeyboardSettings();
}

void CheatRow(const char* name, const char* key, const char* help) {
    OptSwitch(name, key, help);
}

void UnlockRows() {
    CheatRow("Unlock All", "cheat_unlock_all",
             "Opens the extras: costumes, Professional, Separate Ways, Assignment Ada and The Mercenaries.");
    CheatRow("Special Weapons", "cheat_special_weapons",
             "The merchant sells the P.R.L. 412, Chicago Typewriter, Handcannon and Infinite Launcher.");
    CheatRow("Max Money", "cheat_max_money", "Your pesetas stay at 99,999,999.");
}

void PlayerRows() {
    {
        static constexpr const char* kNames[] = {"Leon", "Ada", "HUNK", "Krauser", "Wesker"};
        static constexpr int kIds[] = {0, 2, 3, 4, 5};
        int index = 0;
        for (int i = 0; i < 5; ++i) {
            if (kIds[i] == OptI("cheat_play_as")) index = i;
        }
        const float width = RowBegin("Play As (main story)");
        if (Segments(kNames, 5, index, width)) SetOpt("cheat_play_as", kIds[index]);
        RowEnd("Picking one restarts the room where you stand. Everyone shares Leon's case; a switch puts the "
               "character's own weapon and ammo in it once there is room.");
    }
    {
        const std::string last = Cheats::CutsceneReplayName();
        const float width = RowBegin("Replay Cutscene", kTagF10);
        ImGui::BeginDisabled(last.empty());
        if (ImGui::Button(last.empty() ? "No cutscene yet" : last.c_str(), ImVec2(width, 0.0f))) {
            Cheats::RequestCutsceneReplay();
        }
        ImGui::EndDisabled();
        RowEnd("Puts the story flags back to just before the last cutscene and restarts the room there; walk on "
               "to see it again.");
    }
    CheatRow("Infinite Health", "cheat_infinite_health", "Leon's health (and Ashley's) is refilled as soon as it drops.");
    CheatRow("One-Shot Kills", "cheat_one_shot", "Any hit that hurts an enemy kills it, bosses too.");
    CheatRow("Steady Aim", "cheat_steady_aim", "The aiming pointer no longer shakes.");
}

void WeaponRows() {
    CheatRow("Infinite Ammo", "cheat_infinite_ammo", "The readied weapon's magazine stays full.");
    CheatRow("Item Stack 999", "cheat_item_stack", "Every item in the case stacks up to 999.");
    CheatRow("Largest Attache Case", "cheat_biggest_case", "Your case becomes the XL one at the next room.");
}

void AssistRows() {
    CheatRow("Auto Aim (not with scopes)", "cheat_auto_aim", "When you aim, the sight locks on the nearest enemy.");
    const bool tapMode = OptI("cheat_auto_aim_mode") == 1;
    {
        static constexpr const char* kParts[] = {"Body", "Head"};
        int index = tapMode ? 1 : std::clamp(OptI("cheat_auto_aim_part"), 0, 1);
        const float width = RowBegin("Lock Target");
        ImGui::BeginDisabled(tapMode);
        if (Segments(kParts, 2, index, width) && !tapMode) SetOpt("cheat_auto_aim_part", index);
        ImGui::EndDisabled();
        RowEnd("Which part Auto Aim locks on in Hold mode: Body (the game's own lock point) or Head. Tap always locks the head.");
    }
    {
        static constexpr const char* kModes[] = {"Hold", "Tap"};
        int index = std::clamp(OptI("cheat_auto_aim_mode"), 0, 1);
        const float width = RowBegin("Lock Mode");
        if (Segments(kModes, 2, index, width)) SetOpt("cheat_auto_aim_mode", index);
        RowEnd("Hold keeps tracking while you aim. Tap always locks the head, snaps on each aim press, then lets you aim freely.");
    }
    CheatRow("Auto QTE", "cheat_auto_qte", "Button prompts in cutscenes and fights press themselves.");
}

bool g_customAddOpen = false;
bool g_customAddFocus = false;
char g_customNameBuf[160] = {};
char g_customCodeBuf[8192] = {};
std::string g_customAddError;
bool g_customDeleteOpen = false;
std::string g_customDeleteName;
bool g_customModalActive = false;
bool g_customCrashNoticeShown = false;

bool ModalOpen() {
    return g_customModalActive || g_customAddOpen || g_customDeleteOpen;
}

void CustomCodesRows() {
    Group("Custom Gecko Codes");
    OptSwitch("Gecko ASM Codes", "gecko_asm",
              "Run Gecko ASM codes (C0/C2/C6/F2/F4/F6) and code patches through a PowerPC interpreter. Default Off. Bad codes can crash the game.");
    {
        const float width = RowBegin("Add Custom Code");
        ButtonColors(true);
        if (ImGui::Button("Add Code", ImVec2(width, 0.0f))) {
            g_customNameBuf[0] = '\0';
            g_customCodeBuf[0] = '\0';
            g_customAddError.clear();
            g_customAddFocus = true;
            g_customAddOpen = true;
        }
        ImGui::PopStyleColor(3);
        RowEnd("Paste Dolphin Gecko code lines (8-hex 8-hex). Turn on Gecko ASM Codes above to enable C0/C2/C6/F2/F4/F6 and code-patching codes.");
    }

    const std::vector<CustomCheats::CodeInfo> codes = CustomCheats::ListCodes();
    if (codes.empty()) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, Color(kMuted));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("No custom codes yet. Click Add Code or place a Dolphin RB4E08.ini in GeckoCodes/.");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        return;
    }

    Group("Codes");
    const float gap = 6.0f * Scale();
    const float delW = ImGui::CalcTextSize("Delete").x + ImGui::GetStyle().FramePadding.x * 2.0f;
    for (size_t i = 0; i < codes.size(); ++i) {
        const auto& code = codes[i];
        ImGui::PushID(static_cast<int>(i));
        const float width = RowBegin(code.name.c_str());
        const float mainW = std::max(60.0f * Scale(), width - delW - gap);
        if (code.supported) {
            bool on = code.enabled;
            if (Switch(on, mainW)) {
                CustomCheats::ClearDisabledAfterCrash();
                CustomCheats::SetEnabled(code.name, on);
            }
        } else {
            const char* label = "Unsupported";
            const float tw = ImGui::CalcTextSize(label).x;
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, mainW - tw));
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, Color(kMuted));
            ImGui::TextUnformatted(label);
            ImGui::PopStyleColor();
        }
        ImGui::SameLine(0.0f, gap);
        ButtonColors(false);
        if (ImGui::Button("Delete", ImVec2(delW, 0.0f))) {
            g_customDeleteName = code.name;
            g_customDeleteOpen = true;
        }
        ImGui::PopStyleColor(3);

        std::string help;
        if (!code.supported && !code.reason.empty()) {
            help += "Unsupported: " + code.reason;
        }
        if (!code.notes.empty()) {
            if (!help.empty()) help += "\n";
            help += code.notes;
        }
        if (!code.codeText.empty()) {
            if (!help.empty()) help += "\n";
            help += code.codeText;
        }
        RowEnd(help.empty() ? nullptr : help.c_str());

        if (!code.supported && !code.reason.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, Color(kMuted));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::Text("  %s", code.reason.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        ImGui::PopID();
    }
}

void DrawCustomCodeModals() {
    const float s = Scale();
    if (g_customAddOpen) {
        ImGui::OpenPopup("Add Custom Code");
        g_customAddOpen = false;
    }
    if (g_customDeleteOpen) {
        ImGui::OpenPopup("Delete custom code?");
        g_customDeleteOpen = false;
    }
    g_customModalActive = false;

    ImGui::SetNextWindowSizeConstraints(ImVec2(540.0f * s, 0.0f), ImVec2(760.0f * s, 640.0f * s));
    if (ImGui::BeginPopupModal("Add Custom Code", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        g_customModalActive = true;
        ImGui::PushStyleColor(ImGuiCol_Text, Color(kSecondary));
        ImGui::PushTextWrapPos(520.0f * s);
        ImGui::TextUnformatted(
            "Data codes only. ASM / code-patching codes (C0, C2, C6, F2, F4, F6 or writes to game code) do not work in this port.");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::Spacing();

        ImGui::TextUnformatted("Name");
        if (g_customAddFocus) {
            ImGui::SetKeyboardFocusHere();
            g_customAddFocus = false;
        }
        ImGui::SetNextItemWidth(520.0f * s);
        ImGui::InputText("##custom_name", g_customNameBuf, sizeof(g_customNameBuf));
        ImGui::Spacing();

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Gecko Code (8-hex 8-hex per line)");
        ImGui::SameLine();
        ButtonColors(false);
        if (ImGui::Button("Paste")) {
            if (const char* clip = ImGui::GetClipboardText(); clip != nullptr && clip[0] != '\0') {
                std::snprintf(g_customCodeBuf, sizeof(g_customCodeBuf), "%s", clip);
                g_customAddError.clear();
            }
        }
        ImGui::PopStyleColor(3);
        ImGui::InputTextMultiline("##custom_code", g_customCodeBuf, sizeof(g_customCodeBuf),
                                  ImVec2(520.0f * s, 180.0f * s));

        if (!g_customAddError.empty()) {
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, Color(kPending));
            ImGui::PushTextWrapPos(520.0f * s);
            ImGui::TextUnformatted(g_customAddError.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        ImGui::Spacing();

        ButtonColors(true);
        if (ImGui::Button("Add")) {
            std::string err;
            if (CustomCheats::AddCode(g_customNameBuf, g_customCodeBuf, err)) {
                CustomCheats::ClearDisabledAfterCrash();
                g_customAddError.clear();
                ImGui::CloseCurrentPopup();
            } else {
                g_customAddError = err;
            }
        }
        ImGui::PopStyleColor(3);
        ImGui::SameLine();
        ButtonColors(false);
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            g_customAddError.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(3);
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal("Delete custom code?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        g_customModalActive = true;
        ImGui::Text("Delete \"%s\"?", g_customDeleteName.c_str());
        ImGui::Spacing();
        ButtonColors(true);
        if (ImGui::Button("Delete")) {
            CustomCheats::DeleteCode(g_customDeleteName);
            g_customDeleteName.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(3);
        ImGui::SameLine();
        ButtonColors(false);
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            g_customDeleteName.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor(3);
        ImGui::EndPopup();
    }
}

void CheatsNote() {
#if defined(__ANDROID__)
    if (!OptB("cheats_enabled")) {
        ImGui::PushStyleColor(ImGuiCol_Text, Color(kPending));
        ImGui::TextUnformatted("Cheats are disabled in this build.");
        ImGui::PopStyleColor();
        return;
    }
#endif
    if (GameTweaks::SpeedrunMode()) {
        ImGui::PushStyleColor(ImGuiCol_Text, Color(kPending));
        ImGui::TextUnformatted("Speedrun Mode is on: every cheat is off.");
        ImGui::PopStyleColor();
    }
    if (NetplaySession::Active()) {
        ImGui::PushStyleColor(ImGuiCol_Text, Color(kPending));
        ImGui::TextUnformatted("Netplay is active: every cheat is off.");
        ImGui::PopStyleColor();
    }
}

void VolumeRow(const char* name, int& percent, void (*apply)(float), bool (*save)(float)) {
    const float width = RowBegin(name);
    ImGui::SetNextItemWidth(width);
    if (ImGui::SliderInt("##volume", &percent, 0, 100, "%d%%")) {
        apply(static_cast<float>(percent) / 100.0f);
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) save(static_cast<float>(percent) / 100.0f);
    RowEnd();
}

void AudioRows() {
    Group("Volume");
    VolumeRow("Master", g_audioVolumePercent, [](float v) { AudioBackend::Instance().SetMasterVolume(v); },
              RuntimeConfigFile::SetAudioVolume);
    VolumeRow("Music", g_musicVolumePercent, MusicAttenuation::SetMusicVolume, RuntimeConfigFile::SetMusicVolume);
    VolumeRow("Sound Effects", g_soundEffectsVolumePercent, MusicAttenuation::SetSoundEffectsVolume,
              RuntimeConfigFile::SetSoundEffectsVolume);
    VolumeRow("Voices", g_voicesVolumePercent, MusicAttenuation::SetVoicesVolume, RuntimeConfigFile::SetVoicesVolume);
    VolumeRow("UI", g_uiVolumePercent, MusicAttenuation::SetUiVolume, RuntimeConfigFile::SetUiVolume);
    {
        const float width = RowBegin("Mute");
        if (Switch(g_audioMuted, width)) {
            AudioBackend::Instance().SetMuted(g_audioMuted);
            RuntimeConfigFile::SetAudioMuted(g_audioMuted);
        }
        RowEnd();
    }
#if !defined(__ANDROID__)
    {
        const float width = RowBegin("Mute Shortcut", kTagPc);
        const std::string caption = std::string(KeyBindingName(g_muteHotkey)) + "##mute";
        ButtonColors(false);
        if (ImGui::Button(caption.c_str(), ImVec2(width, 0.0f))) {
            BeginRebind(RebindKind::MuteHotkey, 0, "Mute Shortcut");
        }
        ImGui::PopStyleColor(3);
        RowEnd("Click, then press a key. Backspace clears it.");
    }
#endif
    Group("Advanced");
    {
        const float width = RowBegin("Mix Audio on a Worker Thread", kTagF10);
        if (Switch(g_audioMixWorker, width)) {
            AxDspHle::SetMixWorkerEnabled(g_audioMixWorker);
            RuntimeConfigFile::SetAudioMixWorker(g_audioMixWorker);
        }
        RowEnd("Runs the voice mix off the game thread. Turn this off if you suspect an audio problem.");
    }
#if !defined(__ANDROID__)
    {
        const float width = RowBegin("Mute Music While Other Media Plays", kTagPc);
        if (Switch(g_attenuateMusicWhenMediaPlays, width)) {
            MusicAttenuation::SetEnabled(g_attenuateMusicWhenMediaPlays);
            RuntimeConfigFile::SetAttenuateMusicWhenMediaPlays(g_attenuateMusicWhenMediaPlays);
        }
        const char* state = "No external media is playing now.";
        if (!g_attenuateMusicWhenMediaPlays) {
            state = "Game music keeps playing while other apps play audio.";
        } else if (MusicAttenuation::IsExternalMediaPlaying()) {
            state = "External media is playing: game music is muted.";
        } else if (!MusicAttenuation::IsMediaControlInitializationComplete()) {
            state = "Checking external audio...";
        } else if (!MusicAttenuation::IsMediaControlAvailable()) {
            state = "Media controls are unavailable on this system.";
        }
        RowEnd(state);
    }
#endif
}

void ModsRows() {
    Group("Game Mods");
    {
        static constexpr const char* kRemake[] = {"Off", "On"};
        const float width = RowBegin("RE4 Remake Features", kTagRestart);
        int idx = OptI("remake_features") == Remake::kSettingOn ? 1 : 0;
        if (Segments(kRemake, 2, idx, width)) {
            SetOpt("remake_features", idx == 1 ? Remake::kSettingOn : Remake::kSettingOff);
        }
        RowEnd("Code features of the RE4 Remake mod pack: Quick Change, its sound, remake movement, melee, "
               "finishers, reactions. Needs an enabled pack with RE4 Remake files. Cutscenes use the original Leon. "
               "Changes apply after a restart.");
    }
    static constexpr const char* kQuickChange[] = {"Off", "On"};
    OptSegments("Quick Change", "quick_slots", kQuickChange, 2,
                "D-pad picks weapons from four slots (works with or without mods). "
                "RE4 Remake Features On adds the remake's quick-change sound when a pack has it. "
                "Changes apply after a restart.",
                kTagRestart);
}

void SystemRows() {
#if defined(__ANDROID__)
    Group("Phone");
    {
        const float width = RowBegin("Phone Settings");
        ButtonColors(false);
        if (ImGui::Button("Open", ImVec2(width, 0.0f))) {
            SetTopBarVisible(false);
            g_openPhoneSettings.store(true, std::memory_order_release);
        }
        ImGui::PopStyleColor(3);
        RowEnd("Touch controls, gyro, save data, texture mods, GPU driver, and other phone settings.");
    }
#else
    Group("LAN Play");
    DrawLanPlaySettings();
#endif
}

struct SubTab {
    const char* name;
    void (*draw)();
    unsigned tags;
};
struct Tab {
    const char* name;
    std::vector<SubTab> subs;
    unsigned tags;
};

const std::vector<Tab>& Tabs() {
    static const std::vector<Tab> tabs = {
        {"Display", {{"Screen", ScreenRows, 0}, {"Gameplay", GameplayRows, 0}, {"Minimap", MinimapRows, 0},
                     {"Performance Overlay", OverlayRows, 0}}, 0},
        {"Graphics", {{"", GraphicsRows, 0}}, 0},
        {"Performance", {{"", PerformanceRows, 0}}, 0},
        {"Controls", {{"Aim & Camera", AimRows, 0}, {"Comfort", ComfortRows, 0}, {"Gamepad", GamepadRows, 0},
                      {"Keyboard & Mouse", KeyboardMouseRows, 0}}, 0},
        {"Audio", {{"", AudioRows, 0}}, kTagF10},
        {"Cheats", {{"Unlocks", UnlockRows, 0}, {"Player", PlayerRows, 0}, {"Inventory", WeaponRows, 0},
                    {"Assist", AssistRows, 0}, {"Custom Codes", CustomCodesRows, 0}}, 0},
        {"Mods", {{"", ModsRows, 0}}, 0},
        {"Speedrun", {{"", SpeedrunRows, 0}}, 0},
        {"System", {{"", SystemRows, 0}}, 0},
    };
    return tabs;
}

// Settings read when the game starts whose value differs from that start: {name, now}.
std::vector<std::pair<const char*, std::string>> PendingRestarts() {
    std::vector<std::pair<const char*, std::string>> pending;
#if defined(__ANDROID__)
    const int aspectMode = OptI("aspect_mode");
    const bool wantWide = aspectMode != 0 && aspectMode != 4;
    if (wantWide != DisplaySettings::GameWidescreen()) {
        pending.emplace_back("Aspect Ratio", wantWide ? "Widescreen" : "4:3");
    }
    if (g_startSixtyFpsModeSet && OptI("sixty_fps_mode") != g_startSixtyFpsMode) {
        static constexpr const char* kAndroidSixty[] = {"Off", "Lite", "Adaptive", "Full"};
        pending.emplace_back("60 FPS", kAndroidSixty[std::clamp(OptI("sixty_fps_mode"), 0, 3)]);
    }
#else
    const DisplaySettings::Settings display = DisplaySettings::Current();
    if ((display.aspect != DisplaySettings::kAspect4x3) != DisplaySettings::GameWidescreen()) {
        pending.emplace_back("Aspect Ratio", display.aspect == DisplaySettings::kAspect4x3 ? "4:3" : "Widescreen");
    }
#endif
    if (OptI("texture_filter") != g_startTextureFilter) {
        static constexpr const char* kDetails[] = {"Original", "Sharp", "Sharpest"};
        pending.emplace_back("Texture Detail", kDetails[std::clamp(OptI("texture_filter"), 0, 2)]);
    }
    if (OptI("remake_features") != g_startRemakeFeatures) {
        pending.emplace_back("RE4 Remake Features", OptI("remake_features") == Remake::kSettingOn ? "On" : "Off");
    }
    if (OptI("quick_slots") != g_startQuickSlots) {
        pending.emplace_back("Quick Change", OptI("quick_slots") != 0 ? "On" : "Off");
    }
    if (OptI("game_language") != g_startGameLanguage) {
        static constexpr const char* kLangLabels[] = {
            "English", "Espanol", "Francais", "Deutsch", "Italiano", "Japanese", "Auto",
        };
        pending.emplace_back("Game Language", kLangLabels[std::clamp(OptI("game_language"), 0, 6)]);
    }
    return pending;
}

void TakeRequestedPage() {
    const int packed = g_requestedPage.exchange(-1, std::memory_order_acq_rel);
    if (packed >= 0) {
        const auto& tabs = Tabs();
        const int tab = std::clamp(packed >> 8, 0, static_cast<int>(tabs.size()) - 1);
        const int sub =
            std::clamp(packed & 0xFF, 0, static_cast<int>(tabs[static_cast<size_t>(tab)].subs.size()) - 1);
        g_tab = tab;
        g_subTab[static_cast<size_t>(tab)] = sub;
    }
}

void StepTab(int delta) {
    const int count = static_cast<int>(Tabs().size());
    g_tab = (g_tab + delta + count) % count;
}

void StepSubTab(int delta) {
    const int count = static_cast<int>(Tabs()[static_cast<size_t>(g_tab)].subs.size());
    int& sub = g_subTab[static_cast<size_t>(g_tab)];
    sub = (sub + delta + count) % count;
}

bool TitleButton(const char* label, bool accent) {
    ButtonColors(accent);
    const bool clicked = ImGui::Button(label);
    ImGui::PopStyleColor(3);
    return clicked;
}

void DrawRestartModal(const std::vector<std::pair<const char*, std::string>>& pending) {
    constexpr const char* kTitle = "Restart the game?";
    if (!ImGui::BeginPopupModal(kTitle, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextUnformatted("These settings are read when the game starts:");
    ImGui::Spacing();
    for (const auto& [name, now] : pending) {
        ImGui::BulletText("%s", name);
        ImGui::SameLine();
        ImGui::TextColored(Color(kPending), "%s", now.c_str());
    }
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, Color(kSecondary));
    ImGui::TextUnformatted("The game closes and starts again at the title screen.\n"
                           "Progress since your last save is lost.");
    ImGui::PopStyleColor();
    ImGui::Spacing();
    const float width = 120.0f * Scale();
    if (ImGui::Button("Later", ImVec2(width, 0.0f))) ImGui::CloseCurrentPopup();
    ImGui::SameLine();
    ButtonColors(true);
    if (ImGui::Button("Restart", ImVec2(width, 0.0f))) {
        RT_LOGF(RT_TAG_RUNTIME, "F10: restarting the game for settings read at start\n");
        NetplayStart::RestartProcess();
    }
    ImGui::PopStyleColor(3);
    ImGui::EndPopup();
}

void DrawWindow() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::GetBackgroundDrawList()->AddRectFilled(
        viewport->Pos, ImVec2(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y),
        IM_COL32(0, 0, 0, 150));
    // Roboto Medium (baked at 40 px for the FPS overlay), drawn at a size that follows the window. The
    // global scale applies to every window begun while the font is pushed: this one, its children, popups.
    ImFont* font = OverlayTextFont();
    const float fontPixels = std::clamp(viewport->Size.y / 36.0f, 16.0f, 24.0f);
    ImGuiIO& io = ImGui::GetIO();
    const float globalScale = io.FontGlobalScale;
    io.FontGlobalScale = fontPixels / font->FontSize;
    ImGui::PushFont(font);
    const float s = Scale();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * s, 6.0f * s));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 4.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 6.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 12.0f * s);
    const ImVec2 size(std::min(960.0f * s, viewport->Size.x - 32.0f), std::min(640.0f * s, viewport->Size.y - 32.0f));
    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x + viewport->Size.x * 0.5f, viewport->Pos.y + viewport->Size.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(15, 15, 15, 245));
    ImGui::PushStyleColor(ImGuiCol_Border, kBorder);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, kFrame);
    ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(66, 150, 250, 80));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(66, 150, 250, 110));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(66, 150, 250, 140));
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse;
    const bool visible = ImGui::Begin("Settings###F10Settings", nullptr, kFlags);
    ImGui::PopStyleVar(3);
    if (visible) {
        const float titleH = 52.0f * s;
        const float footH = 40.0f * s;
        const float railW = 190.0f * s;
        const float bodyH = size.y - titleH - footH;
        const ImVec2 origin = ImGui::GetWindowPos();
        ImDrawList* list = ImGui::GetWindowDrawList();
        const ImGuiStyle& style = ImGui::GetStyle();

        // Title bar: the name, the port credit, what runs, Quit and Back.
        list->AddRectFilled(origin, ImVec2(origin.x + size.x, origin.y + titleH), kTitle, 6.0f * s,
                            ImDrawFlags_RoundCornersTop);
        const float textY = (titleH - ImGui::GetFontSize()) * 0.5f;
        ImGui::SetCursorPos(ImVec2(16.0f * s, textY));
        ImGui::TextUnformatted("SETTINGS");
        ImGui::SameLine(0.0f, 14.0f * s);
        ImGui::TextColored(Color(kSecondary), "Resident Evil 4 Wii  -  port by");
        ImGui::SameLine(0.0f, 5.0f * s);
        ImGui::TextColored(Color(IM_COL32(150, 200, 255, 255)), "xu@shiinobu");
        const float creditEnd = ImGui::GetItemRectMax().x - origin.x;
        const char* backLabel = "Back to Game (F10)";
        const char* quitLabel = "Quit Game";
        const float backW = ImGui::CalcTextSize(backLabel).x + style.FramePadding.x * 2.0f;
        const float quitW = ImGui::CalcTextSize(quitLabel).x + style.FramePadding.x * 2.0f;
        const float buttonY = (titleH - ImGui::GetFrameHeight()) * 0.5f;
        float x = size.x - 12.0f * s - backW;
        ImGui::SetCursorPos(ImVec2(x, buttonY));
        if (TitleButton(backLabel, true)) {
            SetTopBarVisible(false);
            if (g_customCrashNoticeShown) {
                g_customCrashNoticeShown = false;
                CustomCheats::ClearDisabledAfterCrash();
            }
        }
        x -= style.ItemSpacing.x + quitW;
        ImGui::SetCursorPos(ImVec2(x, buttonY));
        if (TitleButton(quitLabel, false)) {
            g_exitPromptOpen = true;
        }
        {
            static constexpr const char* kFps[] = {"30 FPS", "60 FPS", "120 FPS", "180 FPS"};
            char info[96];
            std::snprintf(info, sizeof(info), "%s  -  %s", GraphicsApiDisplayName(),
                          kFps[std::clamp(g_frameInterpolationMode, 0, 3)]);
            const float infoW = ImGui::CalcTextSize(info).x;
            const float infoX = x - 16.0f * s - infoW;
            if (infoX > creditEnd + 24.0f * s) {  // only where it fits beside the credit
                ImGui::SetCursorPos(ImVec2(infoX, textY));
                ImGui::TextColored(Color(kSecondary), "%s", info);
            }
        }

        // Rail: the tabs.
        const auto& tabs = Tabs();
        g_tab = std::clamp(g_tab, 0, static_cast<int>(tabs.size()) - 1);
        ImGui::SetCursorPos(ImVec2(0.0f, titleH));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kRail);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 8.0f * s));
        ImGui::BeginChild("##rail", ImVec2(railW, bodyH), false);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.0f, 0.5f));
        for (size_t i = 0; i < tabs.size(); ++i) {
            const bool on = static_cast<int>(i) == g_tab;
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float rowH = 42.0f * s;
            ImGui::PushID(static_cast<int>(i));
            ImGui::SetCursorPosX(0.0f);
            ImGui::PushStyleColor(ImGuiCol_Text, on ? IM_COL32_WHITE : kSecondary);
            if (ImGui::Selectable("##tab", on, 0, ImVec2(railW, rowH))) g_tab = static_cast<int>(i);
            ImGui::PopStyleColor();
            ImDrawList* railList = ImGui::GetWindowDrawList();
            if (on) railList->AddRectFilled(p, ImVec2(p.x + 3.0f * s, p.y + rowH), kAccentHi);
            const float ty = p.y + (rowH - ImGui::GetFontSize()) * 0.5f;
            railList->AddText(ImVec2(p.x + 16.0f * s, ty), on ? IM_COL32_WHITE : kSecondary, tabs[i].name);
            if (tabs[i].tags & kTagF10) {
                const ImVec2 tagSize = ImGui::CalcTextSize("F10");
                const ImVec2 a(p.x + railW - tagSize.x - 18.0f * s, ty - 1.0f);
                railList->AddRectFilled(a, ImVec2(a.x + tagSize.x + 8.0f * s, a.y + tagSize.y + 2.0f), kAccent, 3.0f);
                railList->AddText(ImVec2(a.x + 4.0f * s, a.y + 1.0f), IM_COL32_WHITE, "F10");
            }
            ImGui::PopID();
        }
        ImGui::PopStyleVar();
        ImGui::EndChild();

        // Body: sub-tabs, then the rows.
        // A child without a border ignores WindowPadding, so the margin is its position and size.
        const float padX = 22.0f * s;
        const float padY = 14.0f * s;
        ImGui::SetCursorPos(ImVec2(railW + padX, titleH + padY));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * s, 9.0f * s));
        ImGui::BeginChild("##body", ImVec2(size.x - railW - padX * 1.5f, bodyH - padY * 2.0f), false);
        const Tab& tab = tabs[static_cast<size_t>(g_tab)];
        int& sub = g_subTab[static_cast<size_t>(g_tab)];
        sub = std::clamp(sub, 0, static_cast<int>(tab.subs.size()) - 1);
        if (tab.subs.size() > 1) {
            for (size_t i = 0; i < tab.subs.size(); ++i) {
                if (i != 0) ImGui::SameLine(0.0f, 4.0f * s);
                const bool on = static_cast<int>(i) == sub;
                ButtonColors(on);
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::Button(tab.subs[i].name)) sub = static_cast<int>(i);
                ImGui::PopID();
                ImGui::PopStyleColor(3);
                if (tab.subs[i].tags & kTagF10) Chip("F10", kAccent, true);
            }
            ImGui::Separator();
        }
        ImGui::BeginChild("##rows", ImVec2(0.0f, 0.0f), false);
        // A finger dragged over the rows scrolls them, as on the phone menu (ImGui only scrolls by wheel or
        // the scrollbar). The button under the finger then lets go off the button, so it is not pressed.
        {
            const ImGuiIO& io = ImGui::GetIO();
            if (io.MouseSource == ImGuiMouseSource_TouchScreen && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 12.0f * s) &&
                ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
                ImGui::SetScrollY(ImGui::GetScrollY() - io.MouseDelta.y);
            }
        }
        if (CustomCheats::DisabledAfterCrash()) {
            g_customCrashNoticeShown = true;
            ImGui::PushStyleColor(ImGuiCol_Text, Color(kPending));
            ImGui::TextUnformatted("Custom codes were turned off after the last crash.");
            ImGui::PopStyleColor();
            ImGui::Spacing();
        }
        if (g_tab == 5) CheatsNote();
#if defined(__ANDROID__)
        const bool cheatsDisabled =
            g_tab == 5 && (GameTweaks::SpeedrunMode() || NetplaySession::Active() || !OptB("cheats_enabled"));
#else
        const bool cheatsDisabled = g_tab == 5 && (GameTweaks::SpeedrunMode() || NetplaySession::Active());
#endif
        ImGui::BeginDisabled(cheatsDisabled);
        ImGui::PushID(g_tab * 16 + sub);
        tab.subs[static_cast<size_t>(sub)].draw();
        ImGui::PopID();
        ImGui::EndDisabled();
        ImGui::EndChild();
        ImGui::EndChild();
        ImGui::PopStyleVar();

        // Footer: settings waiting for Restart, and the keys.
        const float footY = size.y - footH;
        list->AddRectFilled(ImVec2(origin.x, origin.y + footY), ImVec2(origin.x + size.x, origin.y + size.y), kRail,
                            6.0f * s, ImDrawFlags_RoundCornersBottom);
        list->AddLine(ImVec2(origin.x, origin.y + footY), ImVec2(origin.x + size.x, origin.y + footY), kBorder);
        const auto pending = PendingRestarts();
        ImGui::SetCursorPos(ImVec2(14.0f * s, footY + (footH - ImGui::GetFrameHeight()) * 0.5f));
        if (!pending.empty()) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(Color(kPending), "%d %s after Restart", static_cast<int>(pending.size()),
                               pending.size() == 1 ? "change applies" : "changes apply");
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(245, 185, 66, 40));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(245, 185, 66, 80));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(245, 185, 66, 120));
            ImGui::PushStyleColor(ImGuiCol_Text, Color(kPending));
            if (ImGui::Button("Restart Now")) ImGui::OpenPopup("Restart the game?");
            ImGui::PopStyleColor(4);
        }
        const char* hints = "Q / E  tabs     Z / C  sub-tabs     Esc / F10  back to game";
        const float hintsW = ImGui::CalcTextSize(hints).x;
        ImGui::SetCursorPos(ImVec2(size.x - 14.0f * s - hintsW, footY + (footH - ImGui::GetFontSize()) * 0.5f));
        ImGui::TextColored(Color(kMuted), "%s", hints);
        DrawRestartModal(pending);
        DrawCustomCodeModals();
        // Nested here so a key capture keeps this window and its scroll position.
        DrawRebindPrompt();
    }
    ImGui::End();
    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(5);
    io.FontGlobalScale = globalScale;  // before PopFont, which recomputes the base size from it
    ImGui::PopFont();
}
} // namespace f10

// While F10 pauses the game, the game thread runs this instead of the game (HostSuspend's tick).
void PausedTick() {
    UpdateAuroraAndProcessEvents();
    if (g_auroraFrameActive.load(std::memory_order_acquire)) {
        Draw();
        VI_HLE_PresentFrame(/*presentedXfb=*/false, /*paceToRetrace=*/false);
    }
}

void DrawTopBar() {
    if (!g_topBarVisible) {
        return;
    }
    f10::DrawWindow();
}

bool IsToggleKey(const SDL_Event& event, SDL_Scancode code) {
    return event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.scancode == code;
}

bool IsMouseActivity(const SDL_Event& event) {
    switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
        return true;
    default:
        return false;
    }
}

// Runs on the thread that pumps SDL events (the same one that calls Draw), so
// the SDL cursor calls are safe here.
void UpdateCursorAutoHide() {
    const bool shouldHide =
        !g_topBarVisible && Clock::now() - g_lastMouseActivity >= kCursorAutoHideDelay;
    if (shouldHide == g_cursorHidden) {
        return;
    }
    g_cursorHidden = shouldHide;
    // ImGui_ImplSDL3_NewFrame calls SDL_ShowCursor every frame unless this flag is set.
    if (shouldHide) {
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        SDL_HideCursor();
    } else {
        ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
        SDL_ShowCursor();
    }
}

// Alt+Enter toggles the display mode inside aurora without going through the
// F10 combo, so the active mode is compared against the last persisted one
// every frame and written back on change.
void PersistDisplayModeIfChanged() {
    const int active = static_cast<int>(aurora_get_display_mode());
    if (active == g_displayMode) {
        return;
    }
    g_displayMode = active;
    RuntimeConfigFile::SetDisplayMode(std::string(kDisplayModeConfigNames[static_cast<size_t>(active)]));
}

// Game thread: settings Config.toml does not have yet take the app's old values, then apply.
void ApplyPendingImport() {
    std::optional<KeyboardMouseImport> values;
    {
        std::lock_guard<std::mutex> lock(g_importMutex);
        values.swap(g_pendingImport);
    }
    if (!values) {
        return;
    }
    Keybinds::ImportFromApp(values->keys);
    const auto keep = [](const char* key, double value) {
        if (!RuntimeConfigFile::HasGameValue(key)) RuntimeConfigFile::SetGameValue(key, value);
    };
    keep("keyboard_camera_sensitivity", values->keyboardCamera);
    keep("keyboard_aim_sensitivity", values->keyboardAim);
    keep("keyboard_invert_camera_y", values->keyboardInvertCameraY ? 1 : 0);
    keep("mouse_aim", values->mouseAim ? 1 : 0);
    keep("mouse_camera_sensitivity", values->mouseCamera);
    keep("mouse_aim_sensitivity", values->mouseAimSensitivity);
    keep("mouse_invert_camera_y", values->mouseInvertCameraY ? 1 : 0);
    keep("mouse_invert_aim_y", values->mouseInvertAimY ? 1 : 0);
    keep("mouse_camera_locked", values->mouseCameraLocked ? 1 : 0);
    ApplyGameOptions("keyboard");
    ApplyGameOptions("mouse");
}

void ApplyInputBlockState() {
    const bool blocked = controller_mapping_wizard::IsActive() || g_rebind.active ||
                         g_exitPromptOpen || g_topBarVisible || StartupScreenVisible();
    PADBlockInput(blocked);
    InputBindings::SetInputBlocked(blocked);
    if (blocked) {
        WPAD_HLE_StopAllMotors();
    }
}
} // namespace

void InitializeRuntimeSettings() noexcept {
    PAD_HLE_SetRumbleEnabled(g_rumbleEnabled);
    WPAD_HLE_SetRumbleEnabled(g_rumbleEnabled);
    InputBindings::Reload();
    controller_mapping_wizard::LoadPersistedMappings();
    ApplyConfiguredMappings();
    AudioBackend::Instance().SetMasterVolume(static_cast<float>(g_audioVolumePercent) / 100.0f);
    AudioBackend::Instance().SetMuted(g_audioMuted);
    MusicAttenuation::SetMusicVolume(static_cast<float>(g_musicVolumePercent) / 100.0f);
    MusicAttenuation::SetSoundEffectsVolume(static_cast<float>(g_soundEffectsVolumePercent) / 100.0f);
    MusicAttenuation::SetUiVolume(static_cast<float>(g_uiVolumePercent) / 100.0f);
    MusicAttenuation::SetVoicesVolume(static_cast<float>(g_voicesVolumePercent) / 100.0f);
    MusicAttenuation::SetEnabled(g_attenuateMusicWhenMediaPlays);
    RuntimeGameGraphicsOptions::SetDisabledPostProcessingPaths(g_disabledPostProcessingPaths);
#if defined(__APPLE__)
    aurora_set_metalfx_spatial(g_metalFxSpatialUpscaling);
#endif
    const uint32_t targetFps = kFrameInterpolationTargetFps[static_cast<size_t>(g_frameInterpolationMode)];
    LimitResolutionForFrameRate();
    aurora_set_frame_interpolation_fps(targetFps);
    // RE4_60FPS=2 (the launcher's 60 FPS Lite): the interpolation's half-way matrices, but the
    // in-between picture is the warped frame with only the self-moving draws redrawn.
    if (const char* v = std::getenv("RE4_60FPS"); v != nullptr && v[0] == '2') {
        aurora_set_frame_interpolation_fps(60);
        aurora_set_frame_gen_lite(true);
    }
    AuroraSetTexturePatches(RuntimeConfigFile::SpinningCoins(true));
    aurora_set_vsync(g_vsync.load());
    aurora_set_display_mode(static_cast<AuroraDisplayMode>(g_displayMode));
    g_displayMode = static_cast<int>(aurora_get_display_mode());
    aurora_set_disable_copy_filter(g_disableCopyFilter);
    aurora_set_skip_unready_pipelines(g_skipUnreadyPipelines);
#if !defined(__ANDROID__)
    // The Android app's Settings rows, kept in Config.toml [game] here. Texture Detail is read at start.
    g_startTextureFilter = OptI("texture_filter");
    g_startRemakeFeatures = Remake::Setting() == Remake::kSettingOn ? Remake::kSettingOn : Remake::kSettingOff;
    g_startQuickSlots = OptI("quick_slots") != 0 ? 1 : 0;
    g_startGameLanguage = std::clamp(OptI("game_language"), 0, 6);
    aurora_set_texture_filter(g_startTextureFilter);
    for (const char* key : {"cheat_unlock_all", "cheat_infinite_health", "cheat_infinite_ammo", "cheat_play_as",
                            "cheat_special_weapons", "cheat_max_money", "cheat_auto_aim", "cheat_auto_aim_part",
                            "cheat_auto_aim_mode", "cheat_auto_qte",
                            "cheat_item_stack", "cheat_biggest_case", "cheat_one_shot", "cheat_steady_aim"}) {
        if (RuntimeConfigFile::GameValues().count(key) != 0) g_cheatsFromConfig = true;
    }
    if (!RuntimeConfigFile::HasGameValue("fog_level") && RuntimeConfigFile::HasGameValue("disable_fog")) {
        RuntimeConfigFile::SetGameValue("fog_level",
                                        RuntimeConfigFile::GameValue("disable_fog", 0.0) != 0.0 ? 2.0 : 0.0);
    }
    ApplyGameOptions();
#else
    ApplyGameOptions("keyboard");
    ApplyGameOptions("mouse");
#endif
    g_strapInputAccepted.store(false, std::memory_order_relaxed);
    g_startupDismissFrame.store(UINT64_MAX, std::memory_order_relaxed);
    g_bootShadersReady.store(false, std::memory_order_relaxed);
    g_bootShaderNotice = false;
    g_bootShaderWaitStart = {};
    PADBlockInput(false);
    InputBindings::SetInputBlocked(false);
}

void HandleEvents(const AuroraEvent* events) noexcept {
    ApplyPendingImport();
    if (!events) {
        return;
    }
    for (const AuroraEvent* ev = events; ev->type != AURORA_NONE; ++ev) {
        if (ev->type == AURORA_CONTROLLER_ADDED || ev->type == AURORA_CONTROLLER_REMOVED) {
            g_configuredControllerIndices.fill(std::numeric_limits<int32_t>::min());
        }
        if (ev->type != AURORA_SDL_EVENT) {
            continue;
        }
        controller_mapping_wizard::HandleSdlEvent(ev->sdl);
        if (g_rebind.active && (IsToggleKey(ev->sdl, SDL_SCANCODE_BACKSPACE) ||
                                IsToggleKey(ev->sdl, SDL_SCANCODE_DELETE))) {
            CompleteRebind(g_rebind.kind == RebindKind::Controller ? PAD_NATIVE_BUTTON_DISABLED
                                                                  : static_cast<uint32_t>(PAD_KEY_INVALID));
        }
        // F11 toggles between a window and borderless fullscreen (saved like the F10 bar's
        // Display mode).
        if (!g_rebind.active && IsToggleKey(ev->sdl, SDL_SCANCODE_F11)) {
            const AuroraDisplayMode mode = aurora_get_display_mode() == AURORA_DISPLAY_MODE_WINDOWED
                                               ? AURORA_DISPLAY_MODE_BORDERLESS
                                               : AURORA_DISPLAY_MODE_WINDOWED;
            aurora_set_display_mode(mode);
            g_displayMode = static_cast<int>(aurora_get_display_mode());
            RuntimeConfigFile::SetDisplayMode(std::string(kDisplayModeConfigNames[static_cast<size_t>(g_displayMode)]));
        }
        // F9 starts a waiting/manual Speedrun timer without opening F10.
        if (!g_rebind.active && !f10::ModalOpen() && Keybinds::Capturing() < 0 && !ImGui::GetIO().WantTextInput &&
            GameTweaks::SpeedrunMode() && IsToggleKey(ev->sdl, SDL_SCANCODE_F9)) {
            GameTweaks::StartSpeedrunTimer();
        }
        // F10 Settings: Q / E (or LB / RB) change the tab, Z / C the sub-tab.
        if (g_topBarVisible && !g_rebind.active && !f10::ModalOpen() && Keybinds::Capturing() < 0 &&
            !ImGui::GetIO().WantTextInput) {
            if (IsToggleKey(ev->sdl, SDL_SCANCODE_Q)) f10::StepTab(-1);
            if (IsToggleKey(ev->sdl, SDL_SCANCODE_E)) f10::StepTab(1);
            if (IsToggleKey(ev->sdl, SDL_SCANCODE_Z)) f10::StepSubTab(-1);
            if (IsToggleKey(ev->sdl, SDL_SCANCODE_C)) f10::StepSubTab(1);
            if (ev->sdl.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                if (ev->sdl.gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) f10::StepTab(-1);
                if (ev->sdl.gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) f10::StepTab(1);
            }
        }
        if (!g_rebind.active && !f10::ModalOpen() && IsToggleKey(ev->sdl, SDL_SCANCODE_F10)) {
            SetTopBarVisible(!g_topBarVisible);
            if (g_topBarVisible) {
                f10::TakeRequestedPage();
            } else if (f10::g_customCrashNoticeShown) {
                f10::g_customCrashNoticeShown = false;
                CustomCheats::ClearDisabledAfterCrash();
            }
            ApplyInputBlockState();
        }
        if (!g_rebind.active && !ImGui::GetIO().WantTextInput && g_muteHotkey != PAD_KEY_INVALID &&
            IsToggleKey(ev->sdl, static_cast<SDL_Scancode>(g_muteHotkey))) {
            g_audioMuted = !g_audioMuted;
            AudioBackend::Instance().SetMuted(g_audioMuted);
            RuntimeConfigFile::SetAudioMuted(g_audioMuted);
        }
        // Escape is the game's + (its pause menus, Keybinds); here it only closes the F10 bar
        // or the quit prompt.
        if (!g_rebind.active && !f10::ModalOpen() && IsToggleKey(ev->sdl, SDL_SCANCODE_ESCAPE)) {
            // Only swallow the press when it closed something; otherwise it must reach the game as +.
            bool consumed = true;
            if (g_exitPromptOpen) {
                g_exitPromptOpen = false;
            } else if (g_topBarVisible) {
                SetTopBarVisible(false);
                if (f10::g_customCrashNoticeShown) {
                    f10::g_customCrashNoticeShown = false;
                    CustomCheats::ClearDisabledAfterCrash();
                }
            } else {
                consumed = false;
            }
            if (consumed) {
                Keybinds::SuppressUntilReleased();
                ApplyInputBlockState();
            }
        }
        if (IsMouseActivity(ev->sdl)) {
            g_lastMouseActivity = Clock::now();
        }
    }
}

bool g_spinningCoins = RuntimeConfigFile::SpinningCoins(true);

void SetSpinningCoins(bool enabled) noexcept {
    g_spinningCoins = enabled;
    AuroraSetTexturePatches(enabled);
    RuntimeConfigFile::SetSpinningCoins(enabled);
}

bool SpinningCoins() noexcept {
    return g_spinningCoins;
}

void SetShowFps(bool show) noexcept {
    g_showFps = show;
    RuntimeConfigFile::SetShowFps(show);
}

bool ShowFps() noexcept {
    return g_showFps;
}

void SetOverlayItems(uint32_t items) noexcept {
    g_overlayItems.store(items, std::memory_order_relaxed);
}

void SetVSync(bool enabled) noexcept {
    g_vsync.store(enabled);
    aurora_set_vsync(enabled);
    RuntimeConfigFile::SetVSync(enabled);
}

bool VSync() noexcept {
    return g_vsync.load(std::memory_order_relaxed);
}

void SetFullscreen(int mode) noexcept {
    aurora_set_display_mode(static_cast<AuroraDisplayMode>(std::clamp(mode, 0, 2)));
    PersistDisplayModeIfChanged();  // what aurora actually switched to
}

int Fullscreen() noexcept {
    return static_cast<int>(aurora_get_display_mode());
}

namespace {
std::atomic<uint32_t> g_pendingGameSound{0};
// Basara: the earlier port's SndAudioMgr::sInstance (0x8042A488) and startSystemSe (0x80195380) are not in
// Basara (both are other .text), so the overlay plays no game sound.
} // namespace

void PlayGameSound(uint32_t id) noexcept {
    if (!DetClock::Enabled()) {
        g_pendingGameSound.store(id, std::memory_order_relaxed);
    }
}

void FlushGameSound() noexcept {
    g_pendingGameSound.store(0, std::memory_order_relaxed);
}

void SetFrameGraph(bool show) noexcept {
    g_frameGraph = show;
    RuntimeConfigFile::SetFrameGraph(show);
}

bool FrameGraph() noexcept {
    return g_frameGraph;
}

void SetRenderScale(float scale) noexcept {
    SetResolutionScale(scale);
}

float RenderScale() noexcept {
    return g_resolutionScale;
}

void SetAspect(int32_t mode) noexcept {
    SetAspectMode(mode);
}

int32_t Aspect() noexcept {
    return DisplaySettings::Latest().aspect;
}

void SetVolumePercent(Volume which, int percent, bool save) noexcept {
    percent = std::clamp(percent, 0, 100);
    const float volume = static_cast<float>(percent) / 100.0f;
    switch (which) {
    case Volume::Master:
        g_audioVolumePercent = percent;
        AudioBackend::Instance().SetMasterVolume(volume);
        if (save) RuntimeConfigFile::SetAudioVolume(volume);
        break;
    case Volume::Music:
        g_musicVolumePercent = percent;
        MusicAttenuation::SetMusicVolume(volume);
        if (save) RuntimeConfigFile::SetMusicVolume(volume);
        break;
    case Volume::SoundEffects:
        g_soundEffectsVolumePercent = percent;
        MusicAttenuation::SetSoundEffectsVolume(volume);
        if (save) RuntimeConfigFile::SetSoundEffectsVolume(volume);
        break;
    }
}

int VolumePercent(Volume which) noexcept {
    switch (which) {
    case Volume::Master:
        return g_audioVolumePercent;
    case Volume::Music:
        return g_musicVolumePercent;
    case Volume::SoundEffects:
        return g_soundEffectsVolumePercent;
    }
    return 100;
}

void ReleaseControllers() noexcept {
    // Aurora drives the LED white on first PADRead and never clears it, and the
    // exit paths terminate the process outright, so do it here.
    bool queued = false;
    for (uint32_t port = 0; port < PAD_MAX_CONTROLLERS; ++port) {
        const s32 index = PADGetIndexForPort(port);
        if (index < 0) continue;
        if (SDL_Gamepad* pad = PADGetSDLGamepadForIndex(static_cast<u32>(index))) {
            SDL_SetGamepadLED(pad, 0, 0, 0);
            queued = true;
        }
    }
    constexpr std::array<uint32_t, PAD_MAX_CONTROLLERS> stopAll{
        PAD_MOTOR_STOP_HARD, PAD_MOTOR_STOP_HARD, PAD_MOTOR_STOP_HARD, PAD_MOTOR_STOP_HARD};
    PADControlAllMotors(stopAll.data());
    // SDL hands LED and rumble reports to its own HIDAPI sender thread rather
    // than writing them here, so without this the process dies before the
    // controller ever receives them.
    if (queued) SDL_Delay(120);
}

void Draw() noexcept {
    // Wait for the frame worker's DONE phase: it has replayed the previous frame's ImGui draw lists
    // and started the next ImGui frame, so all overlay callers can now safely issue ImGui commands.
    aurora_wait_for_frame_worker();
    // Also drive the Wii Remote rescan from here: PADRead runs it too, but this
    // runs once per presented frame whatever the game is doing (e.g. sitting in
    // its "communications interrupted" prompt without polling pads). Same guest
    // thread as PADRead, so no concurrent access to the scanner's state.
    WiiRemoteInput::Poll();
    ApplyConfiguredMappings();
    PersistDisplayModeIfChanged();
    UpdateCursorAutoHide();
    UpdateBootShaderState();
    if (!StartupScreenVisible()) {
        DrawShaderCompilationStatus();
    }
    NetplayUi::Draw();
    Minimap::Draw();
    Crosshair::Draw();
    DrawFpsOverlay();
    DrawSpeedrunTimer();
    DrawAutoSaveNotice();
    DrawTopBar();
    DrawExitPrompt();
    controller_mapping_wizard::Draw();
    ApplyInputBlockState();
    DrawStartupScreen();
}

bool StartupScreenVisible() noexcept {
    // The boot shader queue only holds the startup screen while its splash shows the count. Without
    // the splash it blocked input unseen: on starts after the first, the prewarm rebuilds every cached
    // pipeline in the background (12.5k, ~3 min on an Adreno 618) and the touch buttons did nothing
    // until it emptied. Android now waits for the shaders before every start (main.cpp ShaderWait).
    return !g_strapInputAccepted.load(std::memory_order_acquire) ||
           (kShowStartupSplash && !g_bootShadersReady.load(std::memory_order_acquire)) ||
           g_presentedFrame < g_startupDismissFrame.load(std::memory_order_relaxed);
}

void NotifyStrapInputAccepted() noexcept {
    bool expected = false;
    if (g_strapInputAccepted.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        g_startupDismissFrame.store(g_presentedFrame + kStrapTransitionCoverFrames,
                                    std::memory_order_release);
    }
}

void AdvancePresentedFrame() noexcept { ++g_presentedFrame; }
bool OverlayOpen() noexcept {
    return g_topBarVisible;
}

void RequestPage(int tab, int subTab) noexcept {
    if (tab < 0) return;
    g_requestedPage.store((tab << 8) | std::clamp(subTab, 0, 255), std::memory_order_release);
}

void ImportKeyboardMouse(const KeyboardMouseImport& values) noexcept {
    std::lock_guard<std::mutex> lock(g_importMutex);
    g_pendingImport = values;
}

void SetAppOptions(const std::string& entries) noexcept {
#if defined(__ANDROID__)
    {
        std::lock_guard<std::mutex> lock(g_appOptionsMutex);
        size_t pos = 0;
        while (pos < entries.size()) {
            size_t end = entries.find('|', pos);
            if (end == std::string::npos) end = entries.size();
            const size_t eq = entries.find('=', pos);
            if (eq != std::string::npos && eq > pos && eq < end) {
                const std::string key = entries.substr(pos, eq - pos);
                const std::string raw = entries.substr(eq + 1, end - eq - 1);
                char* parsedEnd = nullptr;
                const double value = std::strtod(raw.c_str(), &parsedEnd);
                if (parsedEnd != raw.c_str() && std::isfinite(value)) {
                    if (!g_startTextureFilterSet && key == "texture_filter") {
                        g_startTextureFilter = static_cast<int>(std::lround(value));
                        g_startTextureFilterSet = true;
                    }
                    if (!g_startRemakeFeaturesSet && key == "remake_features") {
                        const int v = std::clamp(static_cast<int>(std::lround(value)), Remake::kSettingLegacyAuto,
                                                 Remake::kSettingOn);
                        g_startRemakeFeatures = (v == Remake::kSettingLegacyAuto) ? Remake::Setting() : v;
                        g_startRemakeFeaturesSet = true;
                    }
                    if (!g_startQuickSlotsSet && key == "quick_slots") {
                        g_startQuickSlots = std::lround(value) != 0 ? 1 : 0;
                        g_startQuickSlotsSet = true;
                    }
                    if (!g_startGameLanguageSet && key == "game_language") {
                        g_startGameLanguage = std::clamp(static_cast<int>(std::lround(value)), 0, 6);
                        g_startGameLanguageSet = true;
                    }
                    if (!g_startSixtyFpsModeSet && key == "sixty_fps_mode") {
                        g_startSixtyFpsMode = static_cast<int>(std::lround(value));
                        g_startSixtyFpsModeSet = true;
                    }
                    if (key == "cheats_enabled") {
                        CustomCheats::SetBuildCheatsEnabled(std::lround(value) != 0);
                    }
                    if (g_pendingAppOptions.count(key) == 0) {
                        g_appOptions[key] = value;
                    }
                }
            }
            pos = end + 1;
        }
    }
    ApplyGameOptions("speedrun");
    ApplyGameOptions("present_every_refresh");
#else
    (void)entries;
#endif
}

std::string TakeAppOptions() noexcept {
#if defined(__ANDROID__)
    std::unordered_map<std::string, double> pending;
    {
        std::lock_guard<std::mutex> lock(g_appOptionsMutex);
        if (g_pendingAppOptions.empty()) return {};
        pending.swap(g_pendingAppOptions);
    }
    std::string out;
    for (const auto& [key, value] : pending) {
        if (!out.empty()) out.push_back('|');
        char buf[64];
        const double rounded = std::round(value);
        if (std::fabs(value - rounded) < 1e-6 && std::fabs(rounded) < 1e15) {
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(rounded));
        } else {
            std::snprintf(buf, sizeof(buf), "%.6g", value);
        }
        out += key;
        out.push_back('=');
        out += buf;
    }
    return out;
#else
    return {};
#endif
}

bool TakeOpenPhoneSettings() noexcept {
#if defined(__ANDROID__)
    return g_openPhoneSettings.exchange(false, std::memory_order_acq_rel);
#else
    return false;
#endif
}

bool OverlayHoldsPause() noexcept {
    if (!g_pausedByF10.load()) {
        return false;
    }
    HostSuspend::RequestPauseWithTick(&PausedTick);
    return true;
}

} // namespace settings_overlay
