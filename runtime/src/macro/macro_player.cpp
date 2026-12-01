#include "macro_player.h"

#include "macro_gate.h"
#include "game_tweaks.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "virtual_remote.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace Macro {
namespace {

// Classic Controller WPAD_CL_BUTTON_* bits (matching virtual_remote.cpp).
constexpr uint32_t kClUp = 0x0001, kClLeft = 0x0002, kClZR = 0x0004, kClX = 0x0008, kClA = 0x0010, kClY = 0x0020,
                   kClB = 0x0040, kClZL = 0x0080, kClR = 0x0200, kClPlus = 0x0400, kClMinus = 0x1000, kClL = 0x2000,
                   kClDown = 0x4000, kClRight = 0x8000;

uint32_t TouchBitsToClassic(uint32_t touch) noexcept {
    uint32_t cl = 0;
    if (touch & VirtualRemote::kTouchLeft) cl |= kClLeft;
    if (touch & VirtualRemote::kTouchRight) cl |= kClRight;
    if (touch & VirtualRemote::kTouchUp) cl |= kClUp;
    if (touch & VirtualRemote::kTouchDown) cl |= kClDown;
    if (touch & VirtualRemote::kTouchA) cl |= kClA;
    if (touch & VirtualRemote::kTouchB) cl |= kClB;
    if (touch & VirtualRemote::kTouchX) cl |= kClX;
    if (touch & VirtualRemote::kTouchY) cl |= kClY;
    if (touch & VirtualRemote::kTouchZL) cl |= kClZL;
    if (touch & VirtualRemote::kTouchZR) cl |= kClZR;
    if (touch & VirtualRemote::kTouchL) cl |= kClL;
    if (touch & VirtualRemote::kTouchR) cl |= kClR;
    if (touch & VirtualRemote::kTouchPlus) cl |= kClPlus;
    if (touch & VirtualRemote::kTouchMinus) cl |= kClMinus;
    return cl;
}

float ClampAxis(float v) noexcept {
    if (!std::isfinite(v)) return 0.0f;
    if (std::fabs(v) < 0.01f) return 0.0f;
    return std::clamp(v, -1.0f, 1.0f);
}

std::string SanitizeStr(const std::string& s, size_t maxLen) {
    std::string out;
    out.reserve(std::min(s.size(), maxLen));
    for (unsigned char c : s) {
        if (c < 0x20u) continue;
        out.push_back(static_cast<char>(c));
        if (out.size() >= maxLen) break;
    }
    return out;
}

// --- Tiny zero-dependency JSON parser for our macro schema ---
struct JsonParser {
    const char* p = nullptr;
    const char* end = nullptr;

    void SkipWs() {
        while (p < end && std::isspace(static_cast<unsigned char>(*p))) ++p;
    }
    bool Match(char c) {
        SkipWs();
        if (p < end && *p == c) {
            ++p;
            return true;
        }
        return false;
    }
    bool ParseString(std::string& out) {
        SkipWs();
        if (p >= end || *p != '"') return false;
        ++p;
        out.clear();
        while (p < end && *p != '"') {
            if (*p == '\\') {
                ++p;
                if (p >= end) return false;
                switch (*p) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (p + 4 < end) {
                            char hex[5] = {p[1], p[2], p[3], p[4], '\0'};
                            unsigned cp = static_cast<unsigned>(std::strtoul(hex, nullptr, 16));
                            if (cp >= 0x20u && cp < 0x80u) out.push_back(static_cast<char>(cp));
                            p += 4;
                        }
                        break;
                    }
                    default: out.push_back(*p); break;
                }
                ++p;
            } else {
                out.push_back(*p++);
            }
        }
        if (p >= end || *p != '"') return false;
        ++p;
        return true;
    }
    bool ParseNumber(double& out) {
        SkipWs();
        if (p >= end) return false;
        char* next = nullptr;
        out = std::strtod(p, &next);
        if (next == p) return false;
        p = next;
        return true;
    }
    bool SkipValue() {
        SkipWs();
        if (p >= end) return false;
        if (*p == '"') {
            std::string dummy;
            return ParseString(dummy);
        }
        if (*p == '{') {
            ++p;
            if (Match('}')) return true;
            for (;;) {
                std::string k;
                if (!ParseString(k) || !Match(':') || !SkipValue()) return false;
                if (Match(',')) continue;
                return Match('}');
            }
        }
        if (*p == '[') {
            ++p;
            if (Match(']')) return true;
            for (;;) {
                if (!SkipValue()) return false;
                if (Match(',')) continue;
                return Match(']');
            }
        }
        if (end - p >= 4 && std::strncmp(p, "true", 4) == 0) { p += 4; return true; }
        if (end - p >= 5 && std::strncmp(p, "false", 5) == 0) { p += 5; return true; }
        if (end - p >= 4 && std::strncmp(p, "null", 4) == 0) { p += 4; return true; }
        double num = 0.0;
        return ParseNumber(num);
    }
};

bool ParseStep(JsonParser& jp, Step& step) {
    if (!jp.Match('{')) return false;
    step = {};
    if (jp.Match('}')) return true;
    for (;;) {
        std::string key;
        if (!jp.ParseString(key) || !jp.Match(':')) return false;
        double num = 0.0;
        if (key == "b") {
            if (!jp.ParseNumber(num)) return false;
            step.touchBits = static_cast<uint32_t>(std::max(0.0, num)) & kAllowedTouchMask;
        } else if (key == "lx") {
            if (!jp.ParseNumber(num)) return false;
            step.lx = ClampAxis(static_cast<float>(num));
        } else if (key == "ly") {
            if (!jp.ParseNumber(num)) return false;
            step.ly = ClampAxis(static_cast<float>(num));
        } else if (key == "rx") {
            if (!jp.ParseNumber(num)) return false;
            step.rx = ClampAxis(static_cast<float>(num));
        } else if (key == "ry") {
            if (!jp.ParseNumber(num)) return false;
            step.ry = ClampAxis(static_cast<float>(num));
        } else if (key == "act") {
            if (!jp.ParseNumber(num)) return false;
            const int a = static_cast<int>(std::lround(num));
            step.action = (a == kActionCycleLaser) ? kActionCycleLaser : kActionNone;
        } else if (key == "h") {
            if (!jp.ParseNumber(num)) return false;
            step.holdFrames = std::clamp(static_cast<int>(std::lround(num)), 1, kMaxStepFrames);
        } else if (key == "g") {
            if (!jp.ParseNumber(num)) return false;
            step.gapFrames = std::clamp(static_cast<int>(std::lround(num)), 0, kMaxStepFrames);
        } else {
            if (!jp.SkipValue()) return false;
        }
        if (jp.Match(',')) continue;
        return jp.Match('}');
    }
}

bool ParseMacro(JsonParser& jp, MacroDef& m, int fallbackId) {
    if (!jp.Match('{')) return false;
    m = {};
    m.id = fallbackId;
    if (jp.Match('}')) return true;
    for (;;) {
        std::string key;
        if (!jp.ParseString(key) || !jp.Match(':')) return false;
        if (key == "id") {
            double num = 0.0;
            if (!jp.ParseNumber(num)) return false;
            m.id = std::clamp(static_cast<int>(std::lround(num)), 0, kMaxMacros - 1);
        } else if (key == "name") {
            std::string s;
            if (!jp.ParseString(s)) return false;
            m.name = SanitizeStr(s, 32);
        } else if (key == "label") {
            std::string s;
            if (!jp.ParseString(s)) return false;
            m.label = SanitizeStr(s, 6);
        } else if (key == "icon") {
            double num = 0.0;
            if (!jp.ParseNumber(num)) return false;
            m.icon = std::clamp(static_cast<int>(std::lround(num)), 0, 8);
        } else if (key == "trigger") {
            double num = 0.0;
            if (!jp.ParseNumber(num)) return false;
            m.trigger = std::clamp(static_cast<int>(std::lround(num)), kTriggerPress, kTriggerToggle);
        } else if (key == "steps") {
            if (!jp.Match('[')) return false;
            if (!jp.Match(']')) {
                for (;;) {
                    Step st;
                    if (!ParseStep(jp, st)) return false;
                    if (static_cast<int>(m.steps.size()) < kMaxSteps) {
                        m.steps.push_back(st);
                    }
                    if (jp.Match(',')) continue;
                    if (!jp.Match(']')) return false;
                    break;
                }
            }
        } else {
            if (!jp.SkipValue()) return false;
        }
        if (jp.Match(',')) continue;
        return jp.Match('}');
    }
}

bool ParseRootJson(const char* text, std::vector<MacroDef>& out) {
    out.clear();
    if (text == nullptr || text[0] == '\0') return true;
    JsonParser jp{text, text + std::strlen(text)};
    jp.SkipWs();
    if (jp.p == jp.end) return true;
    if (!jp.Match('{')) return false;
    if (jp.Match('}')) return true;
    for (;;) {
        std::string key;
        if (!jp.ParseString(key) || !jp.Match(':')) return false;
        if (key == "macros") {
            if (!jp.Match('[')) return false;
            if (!jp.Match(']')) {
                int idx = 0;
                for (;;) {
                    MacroDef m;
                    if (!ParseMacro(jp, m, idx)) return false;
                    if (static_cast<int>(out.size()) < kMaxMacros) {
                        if (m.name.empty()) m.name = "Macro " + std::to_string(m.id + 1);
                        if (m.label.empty()) m.label = "M" + std::to_string(m.id + 1);
                        out.push_back(std::move(m));
                    }
                    ++idx;
                    if (jp.Match(',')) continue;
                    if (!jp.Match(']')) return false;
                    break;
                }
            }
        } else {
            if (!jp.SkipValue()) return false;
        }
        if (jp.Match(',')) continue;
        return jp.Match('}');
    }
}

void AppendJsonEscaped(std::string& dst, const std::string& s) {
    dst.push_back('"');
    for (unsigned char c : s) {
        if (c == '"') dst += "\\\"";
        else if (c == '\\') dst += "\\\\";
        else if (c >= 0x20u) dst.push_back(static_cast<char>(c));
    }
    dst.push_back('"');
}

std::string SerializeMacros(const std::vector<MacroDef>& macros) {
    std::string out = "{\"v\":1,\"macros\":[";
    for (size_t i = 0; i < macros.size(); ++i) {
        const MacroDef& m = macros[i];
        if (i > 0) out.push_back(',');
        out += "{\"id\":" + std::to_string(m.id) + ",\"name\":";
        AppendJsonEscaped(out, m.name);
        out += ",\"label\":";
        AppendJsonEscaped(out, m.label);
        out += ",\"icon\":" + std::to_string(m.icon) + ",\"trigger\":" + std::to_string(m.trigger) + ",\"steps\":[";
        for (size_t s = 0; s < m.steps.size(); ++s) {
            const Step& st = m.steps[s];
            if (s > 0) out.push_back(',');
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "{\"b\":%u,\"lx\":%.3f,\"ly\":%.3f,\"rx\":%.3f,\"ry\":%.3f,\"act\":%d,\"h\":%d,\"g\":%d}",
                          st.touchBits & kAllowedTouchMask, st.lx, st.ly, st.rx, st.ry, st.action,
                          std::clamp(st.holdFrames, 1, kMaxStepFrames), std::clamp(st.gapFrames, 0, kMaxStepFrames));
            out += buf;
        }
        out += "]}";
    }
    out += "]}";
    return out;
}

// --- Player state ---
std::mutex g_mutex;
std::vector<MacroDef> g_macros;
std::array<bool, kMaxMacros> g_buttonDown{};
std::array<bool, kMaxMacros> g_blockedUntilRelease{};
int g_activeId = -1;
int g_stepIndex = 0;
int g_frameInStep = 0;
uint64_t g_sampleCounter = 0;
std::atomic<int> g_activeIdAtomic{-1};
bool g_diskLoaded = false;

const MacroDef* FindMacroLocked(int id) noexcept {
    for (const auto& m : g_macros) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

void StopLocked(const char* reason) noexcept {
    if (g_activeId >= 0 && LogEnabled()) {
        RT_LOGF(RT_TAG_RUNTIME, "[macro] stop id=%d reason=%s frame=%llu\n", g_activeId,
                reason != nullptr ? reason : "stop", static_cast<unsigned long long>(g_sampleCounter));
    }
    g_activeId = -1;
    g_stepIndex = 0;
    g_frameInStep = 0;
    g_activeIdAtomic.store(-1, std::memory_order_relaxed);
}

void ApplyButtonLocked(int id, bool down) noexcept {
    if (id < 0 || id >= kMaxMacros) {
        if (id < 0) {
            g_buttonDown.fill(false);
            g_blockedUntilRelease.fill(false);
            StopLocked("clear");
        }
        return;
    }
    const bool wasDown = g_buttonDown[id];
    g_buttonDown[id] = down;
    if (!down) {
        g_blockedUntilRelease[id] = false;
        if (g_activeId == id) {
            const MacroDef* m = FindMacroLocked(id);
            if (m != nullptr && m->trigger == kTriggerHold) {
                StopLocked("hold_release");
            }
        }
        return;
    }
    if (wasDown || g_blockedUntilRelease[id]) {
        return;  // not a fresh rising edge
    }
    const MacroDef* m = FindMacroLocked(id);
    if (m == nullptr || m->steps.empty()) {
        return;
    }
    if (m->trigger == kTriggerToggle && g_activeId == id) {
        StopLocked("toggle_off");
        return;
    }
    // Newest wins: cancel any previous macro and start this one from step 0.
    if (g_activeId >= 0 && g_activeId != id) {
        StopLocked("newest_wins");
    }
    g_activeId = id;
    g_stepIndex = 0;
    g_frameInStep = 0;
    g_activeIdAtomic.store(id, std::memory_order_relaxed);
    if (LogEnabled()) {
        RT_LOGF(RT_TAG_RUNTIME, "[macro] start id=%d name=\"%s\" trigger=%d steps=%zu frame=%llu\n", id,
                m->name.c_str(), m->trigger, m->steps.size(), static_cast<unsigned long long>(g_sampleCounter));
    }
}

#if !defined(__ANDROID__)
std::filesystem::path MacroFilePath() {
    if (const char* env = std::getenv("RE4_MACRO_FILE"); env != nullptr && env[0] != '\0') {
        return std::filesystem::path(env);
    }
    return RuntimeConfigFile::ApplicationDataDirectory() / "macros.json";
}

// Desktop automated test trigger file (mirrors generated/b/vpad.txt).
// Format: "ID=<0..11> DOWN=<0|1>" or "STOP" or "CLEAR".
void PollDesktopTriggerLocked() noexcept {
    static const std::string s_path = []() -> std::string {
        if (const char* e = std::getenv("RE4_MACRO_TRIGGER"); e != nullptr && e[0] != '\0') {
            return std::string(e);
        }
        return "generated/b/macro_trigger.txt";
    }();
    static std::string s_lastLine;
    FILE* fp = std::fopen(s_path.c_str(), "r");
    if (fp == nullptr) {
        if (!s_lastLine.empty()) {
            s_lastLine.clear();
            for (int i = 0; i < kMaxMacros; ++i) {
                if (g_buttonDown[i]) ApplyButtonLocked(i, false);
            }
        }
        return;
    }
    char buf[128]{};
    const bool ok = std::fgets(buf, sizeof(buf), fp) != nullptr;
    std::fclose(fp);
    if (!ok) return;
    std::string line(buf);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
    if (line == s_lastLine) return;
    s_lastLine = line;
    std::string upper = line;
    for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (upper == "STOP" || upper == "CLEAR") {
        g_buttonDown.fill(false);
        g_blockedUntilRelease.fill(false);
        StopLocked("trigger_stop");
        return;
    }
    int id = -1, down = 0;
    if (std::sscanf(upper.c_str(), "ID=%d DOWN=%d", &id, &down) == 2 ||
        std::sscanf(upper.c_str(), "%d %d", &id, &down) == 2) {
        ApplyButtonLocked(id, down != 0);
    }
}
#endif

} // namespace

bool SetMacrosJson(const char* json) noexcept {
    std::vector<MacroDef> parsed;
    if (!ParseRootJson(json, parsed)) {
        RT_LOGF(RT_TAG_RUNTIME, "[macro] failed to parse macro JSON\n");
        return false;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_macros = std::move(parsed);
    g_diskLoaded = true;
    StopLocked("config_update");
    return true;
}

std::string GetMacrosJson() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    return SerializeMacros(g_macros);
}

std::vector<MacroDef> GetMacrosCopy() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_macros;
}

void SetMacros(const std::vector<MacroDef>& macros) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_macros.clear();
    for (const auto& m : macros) {
        if (static_cast<int>(g_macros.size()) >= kMaxMacros) break;
        MacroDef copy = m;
        copy.id = std::clamp(copy.id, 0, kMaxMacros - 1);
        copy.name = SanitizeStr(copy.name, 32);
        copy.label = SanitizeStr(copy.label, 6);
        copy.icon = std::clamp(copy.icon, 0, 8);
        copy.trigger = std::clamp(copy.trigger, kTriggerPress, kTriggerToggle);
        if (static_cast<int>(copy.steps.size()) > kMaxSteps) copy.steps.resize(kMaxSteps);
        for (auto& st : copy.steps) {
            st.touchBits &= kAllowedTouchMask;
            st.lx = ClampAxis(st.lx);
            st.ly = ClampAxis(st.ly);
            st.rx = ClampAxis(st.rx);
            st.ry = ClampAxis(st.ry);
            st.holdFrames = std::clamp(st.holdFrames, 1, kMaxStepFrames);
            st.gapFrames = std::clamp(st.gapFrames, 0, kMaxStepFrames);
        }
        g_macros.push_back(std::move(copy));
    }
    g_diskLoaded = true;
    StopLocked("config_update");
}

void LoadMacrosFromDisk() noexcept {
#if !defined(__ANDROID__)
    const std::filesystem::path path = MacroFilePath();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_diskLoaded = true;
        return;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string content = ss.str();
    SetMacrosJson(content.c_str());
    if (LogEnabled()) {
        RT_LOGF(RT_TAG_RUNTIME, "[macro] loaded %zu macro(s) from %s\n", GetMacrosCopy().size(),
                path.string().c_str());
    }
#endif
}

void SaveMacrosToDisk() noexcept {
#if !defined(__ANDROID__)
    const std::filesystem::path path = MacroFilePath();
    const std::string json = GetMacrosJson();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (out) {
        out.write(json.data(), static_cast<std::streamsize>(json.size()));
    }
#endif
}

void SetButtonState(int id, bool down) noexcept {
    if (!On() && down) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    ApplyButtonLocked(id, down);
}

void StopAll(const char* reason) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (int i = 0; i < kMaxMacros; ++i) {
        if (g_buttonDown[i]) g_blockedUntilRelease[i] = true;
        g_buttonDown[i] = false;
    }
    StopLocked(reason != nullptr ? reason : "stop_all");
}

int ActiveMacroId() noexcept {
    return g_activeIdAtomic.load(std::memory_order_relaxed);
}

Output SampleAndAdvance(bool allowPlay, bool homePressed) noexcept {
    Output out;
    bool needDiskLoad = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        needDiskLoad = !g_diskLoaded;
    }
    if (needDiskLoad) {
        LoadMacrosFromDisk();
    }

    int fireAction = kActionNone;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ++g_sampleCounter;
#if !defined(__ANDROID__)
        PollDesktopTriggerLocked();
#endif
        if (!allowPlay || homePressed) {
            if (g_activeId >= 0) {
                for (int i = 0; i < kMaxMacros; ++i) {
                    if (g_buttonDown[i]) g_blockedUntilRelease[i] = true;
                }
                StopLocked(homePressed ? "home" : "non_gameplay");
            }
            return out;
        }
        if (g_activeId < 0) {
            return out;
        }
        const MacroDef* m = FindMacroLocked(g_activeId);
        if (m == nullptr || m->steps.empty()) {
            StopLocked("missing");
            return out;
        }
        if (m->trigger == kTriggerHold && !g_buttonDown[g_activeId]) {
            StopLocked("hold_released");
            return out;
        }
        if (g_stepIndex < 0 || g_stepIndex >= static_cast<int>(m->steps.size())) {
            StopLocked("bounds");
            return out;
        }

        const Step& st = m->steps[static_cast<size_t>(g_stepIndex)];
        const int hold = std::clamp(st.holdFrames, 1, kMaxStepFrames);
        const int gap = std::clamp(st.gapFrames, 0, kMaxStepFrames);
        const bool inGap = g_frameInStep >= hold;

        out.active = true;
        out.activeId = g_activeId;
        out.stepIndex = g_stepIndex;
        out.frameInStep = g_frameInStep;
        out.inGap = inGap;

        if (!inGap) {
            out.cl = TouchBitsToClassic(st.touchBits & kAllowedTouchMask);
            if (out.cl & kClL) out.triggerL = 255;
            if (out.cl & kClR) out.triggerR = 255;
            if (st.lx != 0.0f || st.ly != 0.0f) {
                out.hasLStick = true;
                out.lStick[0] = st.lx;
                out.lStick[1] = st.ly;
            }
            if (st.rx != 0.0f || st.ry != 0.0f) {
                out.hasRStick = true;
                out.rStick[0] = st.rx;
                out.rStick[1] = st.ry;
            }
            if (g_frameInStep == 0 && st.action != kActionNone) {
                fireAction = st.action;
            }
        }

        // Advance to next game frame.
        ++g_frameInStep;
        if (g_frameInStep >= hold + gap) {
            g_frameInStep = 0;
            ++g_stepIndex;
            if (g_stepIndex >= static_cast<int>(m->steps.size())) {
                if (m->trigger == kTriggerPress) {
                    StopLocked("complete");
                } else if (m->trigger == kTriggerHold) {
                    if (g_buttonDown[g_activeId]) {
                        g_stepIndex = 0;
                    } else {
                        StopLocked("hold_end");
                    }
                } else if (m->trigger == kTriggerToggle) {
                    g_stepIndex = 0;
                }
            }
        }
    }

    if (fireAction == kActionCycleLaser) {
        GameTweaks::SetLaserColor((GameTweaks::LaserColor() + 1) & 3);
    }
    return out;
}

} // namespace Macro
