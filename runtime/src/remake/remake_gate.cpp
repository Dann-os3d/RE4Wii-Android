// Single gate for every RE4 Remake mod-pack code feature (quick slots, quick-slot sound,
// remake movement, and ported fork features). Decided once at boot after the Mods scan
// in dvd.cpp, before any game hook can run.
#include "remake_gate.h"

#include "runtime_config.h"
#include "runtime_log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace Remake {
namespace {
constexpr size_t kFileCount = static_cast<size_t>(FileKind::Count);

std::atomic<bool> g_on{false};
std::atomic<int> g_setting{kSettingAuto};
std::atomic<bool> g_settingExplicit{false};

std::mutex g_mutex;
std::array<std::filesystem::path, kFileCount> g_paths;
std::array<std::string, kFileCount> g_packs;

bool EnvRemakeDisabled() {
    const char* v = std::getenv("RE4_REMAKE");
    return v != nullptr && v[0] == '0';
}

bool EnvModsDisabled() {
    const char* v = std::getenv("RE4_MODS");
    return v != nullptr && v[0] == '0';
}

int EffectiveSetting() {
    if (g_settingExplicit.load(std::memory_order_acquire)) {
        return g_setting.load(std::memory_order_relaxed);
    }
#if !defined(__ANDROID__)
    // Desktop: read Config.toml [game] remake_features directly so DVDInit sees it at boot
    // even before the F10 overlay runs ApplyGameOptions().
    const int cfg = static_cast<int>(RuntimeConfigFile::GameValue("remake_features", 0.0) + 0.5);
    return std::clamp(cfg, kSettingAuto, kSettingOff);
#else
    return g_setting.load(std::memory_order_relaxed);
#endif
}
} // namespace

void SetSetting(int mode) {
    g_setting.store(std::clamp(mode, kSettingAuto, kSettingOff), std::memory_order_relaxed);
    g_settingExplicit.store(true, std::memory_order_release);
}

int Setting() {
    return EffectiveSetting();
}

bool SwitchAllowed() {
    if (EnvModsDisabled()) return false;
    if (EnvRemakeDisabled()) return false;
    return EffectiveSetting() == kSettingAuto;
}

void ResetScan() {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& p : g_paths) p.clear();
    for (auto& s : g_packs) s.clear();
    g_on.store(false, std::memory_order_release);
}

void RecordFile(FileKind kind, const std::filesystem::path& path, const std::string& packName) {
    const size_t idx = static_cast<size_t>(kind);
    if (idx >= kFileCount) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_paths[idx] = path;
    g_packs[idx] = packName;
}

void Finalize(bool modsDisabled) {
    if (modsDisabled || EnvModsDisabled()) {
        ResetScan();
        RT_LOGF(RT_TAG_RUNTIME, "REMAKE: off (RE4_MODS=0)\n");
        return;
    }
    if (EnvRemakeDisabled()) {
        ResetScan();
        RT_LOGF(RT_TAG_RUNTIME, "REMAKE: off (RE4_REMAKE=0)\n");
        return;
    }
    if (EffectiveSetting() != kSettingAuto) {
        ResetScan();
        RT_LOGF(RT_TAG_RUNTIME, "REMAKE: off (setting off)\n");
        return;
    }

    std::vector<std::string> packs;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (size_t i = 0; i < kFileCount; ++i) {
            if (g_paths[i].empty() || g_packs[i].empty()) continue;
            if (std::find(packs.begin(), packs.end(), g_packs[i]) == packs.end()) {
                packs.push_back(g_packs[i]);
            }
        }
    }
    if (packs.empty()) {
        g_on.store(false, std::memory_order_release);
        RT_LOGF(RT_TAG_RUNTIME, "REMAKE: off (no Remake files)\n");
        return;
    }

    g_on.store(true, std::memory_order_release);
    std::string joined;
    for (size_t i = 0; i < packs.size(); ++i) {
        if (i != 0) joined += ", ";
        joined += packs[i];
    }
    RT_LOGF(RT_TAG_RUNTIME, "REMAKE: on (packs: %s)\n", joined.c_str());
}

bool On() {
    return g_on.load(std::memory_order_acquire);
}

std::filesystem::path FilePath(FileKind kind) {
    if (!On()) return {};
    const size_t idx = static_cast<size_t>(kind);
    if (idx >= kFileCount) return {};
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_paths[idx];
}

bool HasFile(FileKind kind) {
    if (!On()) return false;
    const size_t idx = static_cast<size_t>(kind);
    if (idx >= kFileCount) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    return !g_paths[idx].empty();
}
} // namespace Remake
