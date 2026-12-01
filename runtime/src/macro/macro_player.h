// Game-frame macro playback engine (up to 12 macros, up to 32 steps each).
// Advances once per KPADRead(0) / VirtualRemote::Sample(0) call so N step frames == N game input reads.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Macro {

constexpr int kMaxMacros = 12;
constexpr int kMaxSteps = 32;
constexpr int kMaxStepFrames = 300;

constexpr int kTriggerPress = 0;   // play once on rising edge
constexpr int kTriggerHold = 1;    // repeat while held
constexpr int kTriggerToggle = 2;  // start/stop on rising edge

constexpr int kActionNone = 0;
constexpr int kActionCycleLaser = 1;

// Allowed TouchButton bits (LEFT 0x0001 .. ZR 0x2000); excludes HOME (0x4000) and MENU (0x8000).
constexpr uint32_t kAllowedTouchMask = 0x3FFFu;

struct Step {
    uint32_t touchBits = 0;  // VirtualRemote::TouchButton mask
    float lx = 0.0f;         // -1..1 (+y up)
    float ly = 0.0f;
    float rx = 0.0f;
    float ry = 0.0f;
    int action = kActionNone;
    int holdFrames = 4;      // 1..300 game frames
    int gapFrames = 0;       // 0..300 neutral game frames after hold
};

struct MacroDef {
    int id = 0;              // 0..11
    std::string name;
    std::string label;
    int icon = 0;            // 0 = text label, 1..8 = TouchGlyphs preset
    int trigger = kTriggerPress;
    std::vector<Step> steps;
};

struct Output {
    uint32_t cl = 0;         // WPAD_CL_BUTTON_* bits
    float lStick[2] = {};
    float rStick[2] = {};
    bool hasLStick = false;
    bool hasRStick = false;
    uint8_t triggerL = 0;
    uint8_t triggerR = 0;
    bool active = false;
    int activeId = -1;
    int stepIndex = -1;
    int frameInStep = 0;
    bool inGap = false;
};

// Loads macros from JSON string (Android JNI / Windows disk). Thread-safe.
bool SetMacrosJson(const char* json) noexcept;
// Serializes current macros to JSON string. Thread-safe.
std::string GetMacrosJson() noexcept;

// Copy/replace macro definitions for desktop F10 editor. Thread-safe.
std::vector<MacroDef> GetMacrosCopy() noexcept;
void SetMacros(const std::vector<MacroDef>& macros) noexcept;

// Desktop persistence (UserDataDir/macros.json or RE4_MACRO_FILE).
void LoadMacrosFromDisk() noexcept;
void SaveMacrosToDisk() noexcept;

// Button press/release from Android JNI or Windows trigger. id < 0 stops all. Thread-safe.
void SetButtonState(int id, bool down) noexcept;

// Immediately cancels any active macro and releases all macro inputs. Thread-safe.
void StopAll(const char* reason = nullptr) noexcept;

// Currently active macro id, or -1 if idle.
int ActiveMacroId() noexcept;

// Called once per game input read from VirtualRemote::Sample(0) when Macro::On() is true.
// `allowPlay`: true only during free play (no menu/inventory/cutscene/pause/overlay).
// `homePressed`: true if any real input holds Classic HOME.
Output SampleAndAdvance(bool allowPlay, bool homePressed) noexcept;

} // namespace Macro
