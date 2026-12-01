// Gate for Macro Buttons (player-created input macros). Default Off.
// When Off (or during Netplay / Speedrun Mode), Macro::On() returns false and the input path
// behaves identically to today without calling Macro::SampleAndAdvance().
#pragma once

namespace Macro {

// Fast gate: true only when enabled (setting or RE4_MACRO=1) and neither Netplay nor Speedrun Mode is active.
bool On() noexcept;

// Setting state (default false). Turning off stops any active macro immediately.
void SetSetting(bool on) noexcept;
bool Setting() noexcept;

// Diagnostic per-frame logging (RE4_MACRO_LOG=1).
bool LogEnabled() noexcept;

} // namespace Macro
