#pragma once

#include <string>
#include <aurora/aurora.h>
#include <aurora/event.h>

namespace settings_overlay {
// Apply persistent controller settings once Aurora has discovered host devices.
void InitializeRuntimeSettings() noexcept;
// Draw the F10 settings bar before each Aurora present.
void HandleEvents(const AuroraEvent* events) noexcept;
void Draw() noexcept;
bool StartupScreenVisible() noexcept;
void NotifyStrapInputAccepted() noexcept;
void AdvancePresentedFrame() noexcept;
// Put host controllers back to a neutral state before the process ends.
void ReleaseControllers() noexcept;
// FPS counter on or off (the Android menu sets it through JNI); saved to Config.toml.
void SetShowFps(bool show) noexcept;
bool ShowFps() noexcept;
// A frame-time graph under the FPS counter, off by default. Saved to Config.toml.
void SetFrameGraph(bool show) noexcept;
// What the FPS overlay shows: kOverlay* bits (Android: Settings > Display > Performance Overlay).
constexpr uint32_t kOverlayFps = 1u << 0, kOverlayCpu = 1u << 1, kOverlayGpu = 1u << 2,
                   kOverlayBattery = 1u << 3, kOverlayTemps = 1u << 4, kOverlayDetails = 1u << 5,
                   // Not an item: Settings > Display > Overlay Style = Minimal (no bar, FPS large top left).
                   kOverlayMinimal = 1u << 6,
                   kOverlayDefault = kOverlayFps | kOverlayCpu | kOverlayGpu | kOverlayBattery | kOverlayTemps;
void SetOverlayItems(uint32_t items) noexcept;
bool FrameGraph() noexcept;
// V-Sync: presents wait for the display, and the game's clock follows its refresh (hle/vi.cpp).
// Off by default. Saved to Config.toml.
void SetVSync(bool enabled) noexcept;
bool VSync() noexcept;
// Fullscreen: 0 off (a window), 1 borderless, 2 exclusive (the display's own mode). Applied at once;
// saved to Config.toml. Desktop only: Android is always fullscreen.
void SetFullscreen(int mode) noexcept;
int Fullscreen() noexcept;
// One of the game's own system sounds (SndAudioMgr::startSystemSe; 121 is the "decide" the file
// select plays for a save slot), played from the game's main thread at its next controller read.
// Not in lockstep (LAN) play, where it would change one machine's game state.
constexpr uint32_t kGameSoundDecide = 121;
void PlayGameSound(uint32_t id) noexcept;
// KPADReadEx (hle/input/kpad.cpp), on the main thread: plays the sound PlayGameSound queued.
void FlushGameSound() noexcept;
// Animated tiles (spinning coins, ? blocks...), on by default. Saved to Config.toml.
void SetSpinningCoins(bool enabled) noexcept;
bool SpinningCoins() noexcept;
// Render scale: 1 = 480 lines, 0 = the window's (screen's) own resolution. Saved to Config.toml.
void SetRenderScale(float scale) noexcept;
float RenderScale() noexcept;
// DisplaySettings' aspect (4:3, 16:9, Fill), including a change not yet applied. Saved to Config.toml.
void SetAspect(int32_t mode) noexcept;
int32_t Aspect() noexcept;
// The volumes in percent, 0 to 100: everything (the speakers' master volume), the music, and the
// sound effects. Applied at once; save writes them to Config.toml (a slider being dragged saves
// when it is let go).
enum class Volume { Master, Music, SoundEffects };
void SetVolumePercent(Volume which, int percent, bool save) noexcept;
int VolumePercent(Volume which) noexcept;
// F10 open (Android: the app lets touches and the mouse through to it while it is).
bool OverlayOpen() noexcept;
// The tab and sub-tab F10 shows the next time it opens (e.g. Android Settings' "Open" rows).
void RequestPage(int tab, int subTab) noexcept;
// Android back from the background: F10 still open keeps its pause (with the window drawn) instead
// of the game resuming under it. False when F10 holds no pause.
bool OverlayHoldsPause() noexcept;

// The Android app's old Settings > Controls keyboard / mouse rows, moved once into Config.toml, where
// F10 keeps them now. Values Config.toml already has stay. Any thread; applied on the game thread.
struct KeyboardMouseImport {
    std::string keys;  // keybinds.h ImportFromApp format
    float keyboardCamera = 1.0f;
    float keyboardAim = 1.0f;
    bool keyboardInvertCameraY = false;
    bool mouseAim = true;
    float mouseCamera = 1.0f;
    float mouseAimSensitivity = 1.0f;
    bool mouseInvertCameraY = false;
    bool mouseInvertAimY = false;
    bool mouseCameraLocked = false;
};
void ImportKeyboardMouse(const KeyboardMouseImport& values) noexcept;

// Android option mirror: Java pushes AppSettings values ("k=v|k=v") on every applyNativeSettings,
// and polls TakeAppOptions() in pollF10 to persist and apply F10 edits back into AppSettings.
void SetAppOptions(const std::string& entries) noexcept;
std::string TakeAppOptions() noexcept;
// Android: F10's System > Phone Settings row closed F10 and asked the app to open Android Settings.
bool TakeOpenPhoneSettings() noexcept;

} // namespace settings_overlay
