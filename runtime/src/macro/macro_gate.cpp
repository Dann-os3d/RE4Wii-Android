#include "macro_gate.h"

#include "macro_player.h"
#include "game_tweaks.h"
#include "netplay_session.h"
#include "runtime_config.h"

#include <atomic>
#include <cstdlib>

namespace Macro {
namespace {

std::atomic<bool> g_setting{false};
std::atomic<bool> g_settingExplicit{false};

int EnvOverride() noexcept {
    // Lazy-read so Android env.txt applied in SDL_main is respected.
    static const int s_env = []() -> int {
        const char* v = std::getenv("RE4_MACRO");
        if (v == nullptr || v[0] == '\0') return -1;
        return v[0] == '1' ? 1 : 0;
    }();
    return s_env;
}

bool EffectiveSetting() noexcept {
    if (g_settingExplicit.load(std::memory_order_acquire)) {
        return g_setting.load(std::memory_order_relaxed);
    }
#if !defined(__ANDROID__)
    static std::atomic<int> s_cfg{-1};
    int cached = s_cfg.load(std::memory_order_relaxed);
    if (cached < 0) {
        cached = RuntimeConfigFile::GameValue("macro_buttons", 0.0) > 0.5 ? 1 : 0;
        s_cfg.store(cached, std::memory_order_relaxed);
    }
    return cached != 0;
#else
    return g_setting.load(std::memory_order_relaxed);
#endif
}

} // namespace

bool On() noexcept {
    if (NetplaySession::Active() || GameTweaks::SpeedrunMode()) {
        return false;
    }
    const int env = EnvOverride();
    if (env == 0) return false;
    if (env == 1) return true;
    return EffectiveSetting();
}

void SetSetting(bool on) noexcept {
    g_setting.store(on, std::memory_order_relaxed);
    g_settingExplicit.store(true, std::memory_order_release);
    if (!on) {
        StopAll("gate_off");
    }
}

bool Setting() noexcept {
    return EffectiveSetting();
}

bool LogEnabled() noexcept {
    static const bool s_log = []() -> bool {
        const char* v = std::getenv("RE4_MACRO_LOG");
        return v != nullptr && v[0] == '1';
    }();
    return s_log;
}

} // namespace Macro
