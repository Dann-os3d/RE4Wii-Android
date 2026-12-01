#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

// Player-supplied Gecko cheat codes (Dolphin GeckoCodes/RB4E08.ini format).
// Static recompilation: only data-writing codes can run; ASM/hook/code-patching
// codes (C0/C2/C6/F2/F4/F6 or writes targeting main.dol / REL text sections) are
// classified unsupported and never executed.
namespace CustomCheats {

struct CodeInfo {
    std::string name;
    bool enabled = false;
    bool supported = false;
    std::string reason;  // empty when supported
    std::string notes;
    std::string codeText;
};

// Path to GeckoCodes/RB4E08.ini beside Config.toml (or RE4_GECKO_INI for tests).
std::filesystem::path IniPath();

// Register executable text ranges of main.dol from its 0x100-byte DOL header.
void RegisterMainDolHeader(const uint8_t* header, size_t size) noexcept;

// Register / unregister executable text ranges of a linked REL module (os_rel.cpp).
void RegisterRelTextRanges(uint32_t moduleAddr, const std::vector<std::pair<uint32_t, uint32_t>>& ranges) noexcept;
void UnregisterRelTextRanges(uint32_t moduleAddr) noexcept;

// Build-time gate on Android (BuildConfig.CHEATS). Defaults to true on PC.
void SetBuildCheatsEnabled(bool enabled) noexcept;
bool BuildCheatsEnabled() noexcept;

// Request an immediate reload from disk (e.g. after Java edits RB4E08.ini).
void RequestReload() noexcept;

// Called when Gecko::AsmOn() changes so codes are reclassified and patches synced.
void OnGeckoAsmChanged() noexcept;

// Called once per retrace from Cheats::Apply() on the guest thread.
// `allowed` is false when Speedrun Mode or Netplay disables cheats.
void Apply(bool allowed) noexcept;

// UI helpers (F10 > Cheats > Custom Codes); all mutate and save RB4E08.ini.
std::vector<CodeInfo> ListCodes();
bool SetEnabled(const std::string& name, bool enabled);
bool AddCode(const std::string& name, const std::string& rawCodeText, std::string& errorOut);
bool DeleteCode(const std::string& name);

// Crash safety (Item 5): whether any custom code is currently running, and crash recovery notice.
bool AnyEnabledAndSupported() noexcept;
void OnNativeCrash() noexcept;
void CheckCrashRecoveryAtStartup() noexcept;
bool DisabledAfterCrash() noexcept;
void ClearDisabledAfterCrash() noexcept;

} // namespace CustomCheats
