#include "custom_cheats.h"

#include "gecko/gecko_gate.h"
#include "memory.h"
#include "netplay_session.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace CustomCheats {
namespace {

struct CodeLine {
    uint32_t w0 = 0;
    uint32_t w1 = 0;
};

struct CodeEntry {
    std::string name;
    std::vector<CodeLine> lines;
    std::vector<std::string> rawLines;   // preserved for round-trip save
    std::vector<std::string> noteLines;  // '*' lines
    bool enabled = false;
    bool parseError = false;
    std::string parseErrorReason;
    bool supported = false;
    std::string reason;
    bool runtimeBlocked = false;
};

struct AddrRange {
    uint32_t start = 0;
    uint32_t end = 0;
};

constexpr const char* kReasonChangesCode = "changes game code (not supported in this port)";
constexpr const char* kReasonInterpFault = "interpreter fault (disabled)";

std::mutex g_mutex;
std::vector<CodeEntry> g_codes;
std::vector<std::string> g_otherSections;  // non-[Gecko]/[Gecko_Enabled] lines preserved verbatim
std::vector<AddrRange> g_mainDolText;
std::unordered_map<uint32_t, std::vector<AddrRange>> g_relText;
std::unordered_map<uint64_t, uint32_t> g_f6SearchCache;
bool g_mainDolLoaded = false;
bool g_loadedOnce = false;
bool g_lastAsmOn = false;
bool g_faultCbRegistered = false;
bool g_hasMtime = false;
std::filesystem::file_time_type g_lastMtime{};
std::chrono::steady_clock::time_point g_lastStatCheck{};

#if defined(__ANDROID__)
std::atomic<bool> g_buildCheatsEnabled{false};  // enabled once Java confirms BuildConfig.CHEATS
#else
std::atomic<bool> g_buildCheatsEnabled{true};
#endif
std::atomic<bool> g_reloadRequested{true};
std::atomic<bool> g_hasActiveCodes{false};
std::atomic<bool> g_codesRanThisSession{false};
std::atomic<bool> g_disabledAfterCrash{false};

uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

std::string Trim(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) ++start;
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1]))) --end;
    return std::string(sv.substr(start, end - start));
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// Normalize physical / cached / uncached Wii MEM1 and MEM2 addresses to cached virtual form
// so code-range checks catch aliases (0x00.., 0x80.., 0xC0.. -> 0x80..; 0x10.., 0x90.., 0xD0.. -> 0x90..).
uint32_t NormalizeCached(uint32_t addr) {
    if (addr < Memory::kMem1Size) return Memory::kMem1CachedBase + addr;
    if (addr >= Memory::kMem1UncachedBase && addr < Memory::kMem1UncachedBase + Memory::kMem1Size) {
        return Memory::kMem1CachedBase + (addr - Memory::kMem1UncachedBase);
    }
    if (addr >= Memory::kMem2PhysicalBase && addr < Memory::kMem2PhysicalEnd) {
        return Memory::kMem2CachedBase + (addr - Memory::kMem2PhysicalBase);
    }
    if (addr >= Memory::kMem2UncachedBase && addr < Memory::kMem2UncachedEnd) {
        return Memory::kMem2CachedBase + (addr - Memory::kMem2UncachedBase);
    }
    return addr;
}

bool ValidGuestDataAddress(uint32_t addr, uint32_t len) {
    if (len == 0) return false;
    const uint32_t norm = NormalizeCached(addr);
    const uint64_t end = static_cast<uint64_t>(norm) + len;
    if (norm >= Memory::kMem1CachedBase && end <= Memory::kMem1CachedBase + Memory::kMem1Size) return true;
    if (norm >= Memory::kMem2CachedBase && end <= Memory::kMem2CachedEnd) return true;
    return false;
}

bool RangesIntersect(uint32_t addr, uint32_t len, const std::vector<AddrRange>& ranges) {
    if (len == 0) return false;
    const uint64_t s = NormalizeCached(addr);
    const uint64_t e = s + len;
    for (const AddrRange& r : ranges) {
        if (s < r.end && e > r.start) return true;
    }
    return false;
}

bool IntersectsCodeRangeLocked(uint32_t addr, uint32_t len) {
    if (RangesIntersect(addr, len, g_mainDolText)) return true;
    for (const auto& [mod, ranges] : g_relText) {
        if (RangesIntersect(addr, len, ranges)) return true;
    }
    return false;
}

void TryLoadMainDolHeaderFromDiskLocked() {
    if (g_mainDolLoaded) return;
    const std::string dvdRoot = RuntimeConfigFile::DvdRoot();
    if (dvdRoot.empty()) return;
    const std::filesystem::path dolPath = RuntimeConfigFile::PathFromUtf8(dvdRoot) / "sys" / "main.dol";
    std::ifstream in(dolPath, std::ios::binary);
    if (!in) return;
    uint8_t header[0x100]{};
    in.read(reinterpret_cast<char*>(header), sizeof(header));
    if (in.gcount() < static_cast<std::streamsize>(sizeof(header))) return;
    g_mainDolText.clear();
    for (int i = 0; i < 7; ++i) {
        const uint32_t addr = ReadBe32(header + 0x48 + i * 4);
        const uint32_t size = ReadBe32(header + 0x90 + i * 4);
        if (size > 0 && addr != 0) {
            const uint32_t norm = NormalizeCached(addr);
            g_mainDolText.push_back({norm, norm + size});
        }
    }
    g_mainDolLoaded = !g_mainDolText.empty();
}

bool ParseHex8(std::string_view sv, uint32_t& out) {
    if (sv.size() != 8) return false;
    uint32_t val = 0;
    for (char c : sv) {
        val <<= 4;
        if (c >= '0' && c <= '9') val |= static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
        else return false;
    }
    out = val;
    return true;
}

bool ParseCodeLine(std::string_view raw, CodeLine& out) {
    // Strip optional trailing comments starting with '#', ';', or '//'.
    std::string_view s = raw;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '#' || s[i] == ';' || (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '/')) {
            s = s.substr(0, i);
            break;
        }
    }
    std::string trimmed = Trim(s);
    if (trimmed.empty()) return false;
    // Accept "XXXXXXXX YYYYYYYY" (any whitespace between) or compact "XXXXXXXXXXXXXXXX".
    std::string hex;
    hex.reserve(16);
    for (char c : trimmed) {
        if (std::isspace(static_cast<unsigned char>(c))) continue;
        hex.push_back(c);
    }
    if (hex.size() != 16) return false;
    return ParseHex8(std::string_view(hex).substr(0, 8), out.w0) &&
           ParseHex8(std::string_view(hex).substr(8, 8), out.w1);
}

std::string UnknownTypeReason(uint8_t ct) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "unknown code type %02X", static_cast<unsigned>(ct));
    return buf;
}

void ClassifyCodeLocked(CodeEntry& entry) {
    if (entry.parseError) {
        entry.supported = false;
        entry.reason = entry.parseErrorReason;
        return;
    }
    if (entry.runtimeBlocked) {
        entry.supported = false;
        entry.reason = Gecko::IsCodeFaulted(entry.name) ? kReasonInterpFault : kReasonChangesCode;
        return;
    }
    if (entry.lines.empty()) {
        entry.supported = false;
        entry.reason = "no code lines";
        return;
    }
    TryLoadMainDolHeaderFromDiskLocked();
    const bool asmOn = Gecko::AsmOn();

    bool baKnown = true;
    uint32_t ba = 0x80000000u;
    bool poKnown = true;
    uint32_t po = 0x80000000u;

    for (size_t i = 0; i < entry.lines.size(); ++i) {
        const uint32_t w0 = entry.lines[i].w0;
        const uint32_t w1 = entry.lines[i].w1;
        const uint8_t ct = static_cast<uint8_t>((w0 >> 24) & 0xFFu);
        const uint8_t ctEven = static_cast<uint8_t>(ct & 0xFEu);

        // ASM / hook / branch / checksum / search code types.
        if (ctEven == 0xC0u || ctEven == 0xC2u || ctEven == 0xD2u ||
            ctEven == 0xC6u || ctEven == 0xD6u ||
            ctEven == 0xF2u || ctEven == 0xF4u || ctEven == 0xF6u) {
            if (!asmOn) {
                entry.supported = false;
                entry.reason = kReasonChangesCode;
                return;
            }
            if (ctEven == 0xC0u || ctEven == 0xC2u || ctEven == 0xD2u) {
                if (w1 == 0u || i + w1 >= entry.lines.size()) {
                    entry.supported = false;
                    entry.reason = "invalid ASM payload length";
                    return;
                }
                i += w1;
                continue;
            }
            if (ctEven == 0xC6u || ctEven == 0xD6u) {
                continue;
            }
            if (ctEven == 0xF2u || ctEven == 0xF4u) {
                const uint32_t extra = w1 & 0xFFu;
                if (extra == 0u || i + extra >= entry.lines.size()) {
                    entry.supported = false;
                    entry.reason = "invalid XOR patch length";
                    return;
                }
                i += extra;
                continue;
            }
            if (ctEven == 0xF6u) {
                const uint32_t extra = w0 & 0xFFu;
                if (extra == 0u || i + extra >= entry.lines.size()) {
                    entry.supported = false;
                    entry.reason = "invalid F6 search length";
                    return;
                }
                poKnown = false;
                i += extra;
                continue;
            }
        }

        const uint8_t top3 = static_cast<uint8_t>((w0 >> 29) & 0x7u);
        const bool usePo = (w0 & 0x10000000u) != 0;

        if (top3 == 0) {
            // RAM writes: 00/02/04/06/08 (ba) and 10/12/14/16/18 (po).
            const uint8_t sub = static_cast<uint8_t>((w0 >> 25) & 0x7u);
            if (sub > 4) {
                entry.supported = false;
                entry.reason = UnknownTypeReason(ct);
                return;
            }
            const uint32_t offset = w0 & 0x01FFFFFFu;
            uint32_t writeLen = 0;
            if (sub == 0) {
                // 00/10: 8-bit write with 16-bit fill count.
                writeLen = ((w1 >> 16) & 0xFFFFu) + 1u;
            } else if (sub == 1) {
                // 02/12: 16-bit write with 16-bit fill count.
                writeLen = (((w1 >> 16) & 0xFFFFu) + 1u) * 2u;
            } else if (sub == 2) {
                // 04/14: 32-bit write.
                writeLen = 4u;
            } else if (sub == 3) {
                // 06/16: string write, followed by ceil(w1 / 8) payload lines.
                const uint32_t extra = (w1 + 7u) / 8u;
                if (w1 == 0 || i + extra >= entry.lines.size()) {
                    entry.supported = false;
                    entry.reason = "invalid string write length";
                    return;
                }
                i += extra;
                writeLen = w1;
            } else {
                // 08/18: serial write, followed by 1 control line.
                if (i + 1 >= entry.lines.size()) {
                    entry.supported = false;
                    entry.reason = "truncated serial write";
                    return;
                }
                const uint32_t w2 = entry.lines[i + 1].w0;
                const uint32_t sizeCode = (w2 >> 28) & 0xFu;
                if (sizeCode > 2u) {
                    entry.supported = false;
                    entry.reason = "invalid serial write size";
                    return;
                }
                const uint32_t elemSize = 1u << sizeCode;
                const uint32_t count = ((w2 >> 16) & 0xFFFu) + 1u;
                const uint32_t addrInc = w2 & 0xFFFFu;
                const uint64_t span = static_cast<uint64_t>(count - 1u) * addrInc + elemSize;
                writeLen = span > 0x01000000ull ? 0x01000000u : static_cast<uint32_t>(span);
                ++i;
            }
            if (!asmOn) {
                if (!usePo && baKnown) {
                    const uint32_t target = (ba & 0xFE000000u) + offset;
                    if (IntersectsCodeRangeLocked(target, writeLen)) {
                        entry.supported = false;
                        entry.reason = kReasonChangesCode;
                        return;
                    }
                } else if (usePo && poKnown) {
                    const uint32_t target = po + offset;
                    if (IntersectsCodeRangeLocked(target, writeLen)) {
                        entry.supported = false;
                        entry.reason = kReasonChangesCode;
                        return;
                    }
                }
            }
            continue;
        }

        if (top3 == 1) {
            // Conditionals: 20..2E (ba) and 30..3E (po). All 8 subtypes 0..7 are valid.
            continue;
        }

        if (top3 == 2) {
            // Base address / pointer operations: 40/42/48/4A (ba) and 50/52/58/5A (po).
            const uint8_t sub = static_cast<uint8_t>((w0 >> 25) & 0x7u);
            const bool addGr = ((w0 >> 20) & 0x1u) != 0;
            const bool addBase = ((w0 >> 16) & 0x1u) != 0;
            if ((sub != 0 && sub != 1 && sub != 4 && sub != 5) || addGr) {
                entry.supported = false;
                entry.reason = UnknownTypeReason(ct);
                return;
            }
            if (sub == 0) {
                // 40/50: load into ba from memory.
                baKnown = false;
            } else if (sub == 1) {
                // 42/52: set ba directly.
                if (addBase) {
                    if (usePo ? poKnown : baKnown) ba = (usePo ? po : ba) + w1;
                    else baKnown = false;
                } else {
                    ba = w1;
                    baKnown = true;
                }
            } else if (sub == 4) {
                // 48/58: load into po from memory.
                poKnown = false;
            } else {
                // 4A/5A: set po directly.
                if (addBase) {
                    if (usePo ? poKnown : baKnown) po = (usePo ? po : ba) + w1;
                    else poKnown = false;
                } else {
                    po = w1;
                    poKnown = true;
                }
            }
            continue;
        }

        if (ctEven == 0xCEu || ctEven == 0xDEu) {
            // ba / po range check (standard Dolphin pointer guard).
            continue;
        }

        if (ct == 0xE0u || ct == 0xE2u) {
            // E0: full terminator, E2: endif (+ optional else).
            const uint32_t newBa = (w1 >> 16) & 0xFFFFu;
            const uint32_t newPo = w1 & 0xFFFFu;
            if (newBa != 0) {
                ba = newBa << 16;
                baKnown = true;
            }
            if (newPo != 0) {
                po = newPo << 16;
                poKnown = true;
            }
            continue;
        }

        entry.supported = false;
        entry.reason = UnknownTypeReason(ct);
        return;
    }

    entry.supported = true;
    entry.reason.clear();
}

void UpdateActiveFlagLocked() {
    bool any = false;
    for (const auto& c : g_codes) {
        if (c.enabled && c.supported) {
            any = true;
            break;
        }
    }
    g_hasActiveCodes.store(any, std::memory_order_release);
}

void ReclassifyAllLocked(bool logResults) {
    for (auto& c : g_codes) {
        ClassifyCodeLocked(c);
        if (logResults) {
            if (c.supported) {
                RT_LOGF(RT_TAG_OS, "custom cheat: \"%s\" ok%s\n", c.name.c_str(), c.enabled ? " (enabled)" : "");
            } else {
                RT_LOGF(RT_TAG_OS, "custom cheat: \"%s\" unsupported (%s)\n", c.name.c_str(), c.reason.c_str());
            }
        }
    }
    UpdateActiveFlagLocked();
}

void ParseIniLocked(const std::filesystem::path& path) {
    g_codes.clear();
    g_otherSections.clear();

    std::ifstream in(path);
    if (!in) {
        g_hasMtime = false;
        UpdateActiveFlagLocked();
        return;
    }

    enum class Section { None, Gecko, GeckoEnabled, Other };
    Section section = Section::None;
    std::unordered_set<std::string> enabledNames;
    CodeEntry* current = nullptr;

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string trimmed = Trim(line);
        if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
            const std::string secName = Trim(std::string_view(trimmed).substr(1, trimmed.size() - 2));
            current = nullptr;
            if (EqualsIgnoreCase(secName, "Gecko")) {
                section = Section::Gecko;
            } else if (EqualsIgnoreCase(secName, "Gecko_Enabled")) {
                section = Section::GeckoEnabled;
            } else {
                section = Section::Other;
                g_otherSections.push_back(line);
            }
            continue;
        }

        if (section == Section::Other) {
            g_otherSections.push_back(line);
            continue;
        }
        if (trimmed.empty()) continue;

        if (section == Section::GeckoEnabled) {
            if (trimmed.front() == '$') {
                const std::string name = Trim(std::string_view(trimmed).substr(1));
                if (!name.empty()) enabledNames.insert(name);
            }
            continue;
        }

        if (section == Section::Gecko) {
            if (trimmed.front() == '$') {
                const std::string name = Trim(std::string_view(trimmed).substr(1));
                if (!name.empty()) {
                    g_codes.push_back(CodeEntry{});
                    current = &g_codes.back();
                    current->name = name;
                } else {
                    current = nullptr;
                }
                continue;
            }
            if (current == nullptr) continue;
            if (trimmed.front() == '*') {
                current->noteLines.push_back(trimmed);
                continue;
            }
            current->rawLines.push_back(trimmed);
            CodeLine cl{};
            if (ParseCodeLine(trimmed, cl)) {
                current->lines.push_back(cl);
            } else {
                current->parseError = true;
                current->parseErrorReason = "invalid code line";
            }
        }
    }

    for (auto& c : g_codes) {
        c.enabled = enabledNames.count(c.name) != 0;
    }

    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(path, ec);
    g_hasMtime = !ec;
    if (!ec) g_lastMtime = mtime;

    ReclassifyAllLocked(/*logResults=*/true);
}

bool SaveIniLocked() {
    const std::filesystem::path path = IniPath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const std::filesystem::path tmp = path.parent_path() / (path.filename().string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!out) return false;
        out << "[Gecko]\n";
        for (const auto& c : g_codes) {
            out << "$" << c.name << "\n";
            if (!c.rawLines.empty()) {
                for (const auto& raw : c.rawLines) out << raw << "\n";
            } else {
                for (const auto& l : c.lines) {
                    char buf[24];
                    std::snprintf(buf, sizeof(buf), "%08X %08X\n", l.w0, l.w1);
                    out << buf;
                }
            }
            for (const auto& note : c.noteLines) out << note << "\n";
        }
        out << "\n[Gecko_Enabled]\n";
        for (const auto& c : g_codes) {
            if (c.enabled) out << "$" << c.name << "\n";
        }
        if (!g_otherSections.empty()) {
            out << "\n";
            for (const auto& l : g_otherSections) out << l << "\n";
        }
        out.flush();
        if (!out) return false;
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    const auto mtime = std::filesystem::last_write_time(path, ec);
    g_hasMtime = !ec;
    if (!ec) g_lastMtime = mtime;
    return true;
}

bool SafeWrite8Locked(CodeEntry& code, uint32_t addr, uint8_t val) {
    if (!ValidGuestDataAddress(addr, 1)) return true;
    if (IntersectsCodeRangeLocked(addr, 1)) {
        if (Gecko::AsmOn()) {
            return Gecko::PatchTextBytes(code.name, addr, &val, 1u);
        }
        code.runtimeBlocked = true;
        code.supported = false;
        code.reason = kReasonChangesCode;
        RT_LOGF(RT_TAG_OS, "custom cheat: \"%s\" unsupported (%s)\n", code.name.c_str(), kReasonChangesCode);
        return false;
    }
    Memory::TryWrite8(addr, val);
    return true;
}

bool SafeWrite16Locked(CodeEntry& code, uint32_t addr, uint16_t val) {
    if (!ValidGuestDataAddress(addr, 2)) return true;
    if (IntersectsCodeRangeLocked(addr, 2)) {
        if (Gecko::AsmOn()) {
            const uint8_t bytes[2] = {
                static_cast<uint8_t>((val >> 8) & 0xFFu),
                static_cast<uint8_t>(val & 0xFFu),
            };
            return Gecko::PatchTextBytes(code.name, addr, bytes, 2u);
        }
        code.runtimeBlocked = true;
        code.supported = false;
        code.reason = kReasonChangesCode;
        RT_LOGF(RT_TAG_OS, "custom cheat: \"%s\" unsupported (%s)\n", code.name.c_str(), kReasonChangesCode);
        return false;
    }
    Memory::TryWrite16(addr, val);
    return true;
}

bool SafeWrite32Locked(CodeEntry& code, uint32_t addr, uint32_t val) {
    if (!ValidGuestDataAddress(addr, 4)) return true;
    if (IntersectsCodeRangeLocked(addr, 4)) {
        if (Gecko::AsmOn()) {
            const uint8_t bytes[4] = {
                static_cast<uint8_t>((val >> 24) & 0xFFu),
                static_cast<uint8_t>((val >> 16) & 0xFFu),
                static_cast<uint8_t>((val >> 8) & 0xFFu),
                static_cast<uint8_t>(val & 0xFFu),
            };
            return Gecko::PatchTextBytes(code.name, addr, bytes, 4u);
        }
        code.runtimeBlocked = true;
        code.supported = false;
        code.reason = kReasonChangesCode;
        RT_LOGF(RT_TAG_OS, "custom cheat: \"%s\" unsupported (%s)\n", code.name.c_str(), kReasonChangesCode);
        return false;
    }
    Memory::TryWrite32(addr, val);
    return true;
}

void ExecuteCodeLocked(CodeEntry& code) {
    uint32_t ba = 0x80000000u;
    uint32_t po = 0x80000000u;
    std::vector<bool> ifStack;
    ifStack.reserve(16);

    const auto executing = [&]() -> bool {
        for (bool cond : ifStack) {
            if (!cond) return false;
        }
        return true;
    };

    for (size_t i = 0; i < code.lines.size(); ++i) {
        const uint32_t w0 = code.lines[i].w0;
        const uint32_t w1 = code.lines[i].w1;
        const uint8_t ct = static_cast<uint8_t>((w0 >> 24) & 0xFFu);
        const uint8_t ctEven = static_cast<uint8_t>(ct & 0xFEu);
        const uint8_t top3 = static_cast<uint8_t>((w0 >> 29) & 0x7u);
        const bool usePo = (w0 & 0x10000000u) != 0;

        // Terminators always run regardless of if-stack state.
        if (ct == 0xE0u) {
            ifStack.clear();
            const uint32_t newBa = (w1 >> 16) & 0xFFFFu;
            const uint32_t newPo = w1 & 0xFFFFu;
            if (newBa != 0) ba = newBa << 16;
            if (newPo != 0) po = newPo << 16;
            continue;
        }
        if (ct == 0xE2u) {
            const uint32_t popCount = w0 & 0xFFu;
            const bool isElse = ((w0 >> 20) & 0xFu) != 0;
            for (uint32_t p = 0; p < popCount && !ifStack.empty(); ++p) ifStack.pop_back();
            if (isElse && !ifStack.empty()) {
                ifStack.back() = !ifStack.back();
            }
            const uint32_t newBa = (w1 >> 16) & 0xFFFFu;
            const uint32_t newPo = w1 & 0xFFFFu;
            if (newBa != 0) ba = newBa << 16;
            if (newPo != 0) po = newPo << 16;
            continue;
        }

        // Conditionals maintain stack depth even when nested inside a false branch.
        if (top3 == 1) {
            const bool endifFirst = (w0 & 1u) != 0;
            if (endifFirst && !ifStack.empty()) ifStack.pop_back();
            if (!executing()) {
                ifStack.push_back(false);
                continue;
            }
            const uint32_t offset = w0 & 0x01FFFFFEu;
            const uint32_t addr = usePo ? (po + offset) : ((ba & 0xFE000000u) + offset);
            const uint8_t sub = static_cast<uint8_t>((w0 >> 25) & 0x7u);
            bool cond = false;
            if (sub < 4) {
                uint32_t val = 0;
                if (ValidGuestDataAddress(addr, 4) && Memory::TryRead32(addr, val)) {
                    if (sub == 0) cond = (val == w1);
                    else if (sub == 1) cond = (val != w1);
                    else if (sub == 2) cond = (val > w1);
                    else cond = (val < w1);
                }
            } else {
                uint16_t val = 0;
                if (ValidGuestDataAddress(addr, 2) && Memory::TryRead16(addr, val)) {
                    const uint16_t mask = static_cast<uint16_t>(~((w1 >> 16) & 0xFFFFu));
                    const uint16_t masked = static_cast<uint16_t>(val & mask);
                    const uint16_t target = static_cast<uint16_t>(w1 & 0xFFFFu);
                    if (sub == 4) cond = (masked == target);
                    else if (sub == 5) cond = (masked != target);
                    else if (sub == 6) cond = (masked > target);
                    else cond = (masked < target);
                }
            }
            ifStack.push_back(cond);
            continue;
        }

        if (ctEven == 0xCEu || ctEven == 0xDEu) {
            if ((w0 & 1u) != 0 && !ifStack.empty()) ifStack.pop_back();
            if (!executing()) {
                ifStack.push_back(false);
                continue;
            }
            const uint32_t reg = (ctEven == 0xDEu) ? po : ba;
            const uint32_t lo = (w1 >> 16) << 16;
            const uint32_t hi = (w1 & 0xFFFFu) << 16;
            ifStack.push_back(reg >= lo && reg < hi);
            continue;
        }

        // Gecko ASM / hook / XOR patch / search code types (only active when Gecko::AsmOn()).
        if (ctEven == 0xC0u) {
            const uint32_t extra = w1;
            if (!executing() || !Gecko::AsmOn()) {
                i += extra;
                continue;
            }
            std::vector<uint32_t> insns;
            insns.reserve(extra * 2u);
            for (uint32_t e = 0; e < extra; ++e) {
                insns.push_back(code.lines[i + 1u + e].w0);
                insns.push_back(code.lines[i + 1u + e].w1);
            }
            i += extra;
            if (!Gecko::RunC0(code.name, insns)) {
                code.runtimeBlocked = true;
                code.supported = false;
                code.reason = kReasonInterpFault;
                return;
            }
            continue;
        }
        if (ctEven == 0xC2u || ctEven == 0xD2u) {
            const uint32_t extra = w1;
            if (!executing() || !Gecko::AsmOn()) {
                i += extra;
                continue;
            }
            const uint32_t offset = w0 & 0x01FFFFFCu;
            const uint32_t addr = (ctEven == 0xD2u) ? (po + offset) : ((ba & 0xFE000000u) + offset);
            std::vector<uint32_t> insns;
            insns.reserve(extra * 2u);
            for (uint32_t e = 0; e < extra; ++e) {
                insns.push_back(code.lines[i + 1u + e].w0);
                insns.push_back(code.lines[i + 1u + e].w1);
            }
            i += extra;
            Gecko::InstallC2(code.name, addr, insns);
            continue;
        }
        if (ctEven == 0xC6u || ctEven == 0xD6u) {
            if (!executing() || !Gecko::AsmOn()) continue;
            const uint32_t offset = w0 & 0x01FFFFFCu;
            const uint32_t addr = (ctEven == 0xD6u) ? (po + offset) : ((ba & 0xFE000000u) + offset);
            Gecko::InstallC6(code.name, addr, w1);
            continue;
        }
        if (ctEven == 0xF2u || ctEven == 0xF4u) {
            const uint32_t extra = w1 & 0xFFu;
            if (!executing() || !Gecko::AsmOn()) {
                i += extra;
                continue;
            }
            const uint32_t offset = w0 & 0x01FFFFFEu;
            const uint32_t addr = (ctEven == 0xF4u) ? (po + offset) : ((ba & 0xFE000000u) + offset);
            const int8_t halfCount = static_cast<int8_t>((w1 >> 24) & 0xFFu);
            const uint16_t expectedXor = static_cast<uint16_t>((w1 >> 8) & 0xFFFFu);
            uint16_t calcXor = 0u;
            bool readOk = true;
            const int countAbs = halfCount < 0 ? -static_cast<int>(halfCount) : static_cast<int>(halfCount);
            const uint32_t startAddr = halfCount < 0 ? (addr - static_cast<uint32_t>(countAbs * 2)) : addr;
            for (int k = 0; k < countAbs; ++k) {
                uint16_t hw = 0;
                if (!Memory::TryRead16(startAddr + static_cast<uint32_t>(k * 2), hw)) {
                    readOk = false;
                    break;
                }
                calcXor ^= hw;
            }
            if (readOk && (halfCount == 0 || calcXor == expectedXor)) {
                for (uint32_t e = 0; e < extra; ++e) {
                    const CodeLine& pl = code.lines[i + 1u + e];
                    if (!SafeWrite32Locked(code, addr + e * 8u, pl.w0)) return;
                    if (!SafeWrite32Locked(code, addr + e * 8u + 4u, pl.w1)) return;
                }
            }
            i += extra;
            continue;
        }
        if (ctEven == 0xF6u) {
            const uint32_t extra = w0 & 0xFFu;
            if (!executing() || !Gecko::AsmOn()) {
                ifStack.push_back(false);
                i += extra;
                continue;
            }
            std::vector<uint32_t> pattern;
            pattern.reserve(extra * 2u);
            for (uint32_t e = 0; e < extra; ++e) {
                pattern.push_back(code.lines[i + 1u + e].w0);
                pattern.push_back(code.lines[i + 1u + e].w1);
            }
            const uint32_t rangeStart = (w1 >> 16) << 16;
            uint32_t rangeEnd = (w1 & 0xFFFFu) << 16;
            if (rangeEnd <= rangeStart) {
                rangeEnd = (rangeStart >= 0x90000000u) ? 0x98000000u : 0x81800000u;
            }
            const uint64_t cacheKey = (static_cast<uint64_t>(std::hash<std::string>{}(code.name)) << 16) ^ i;
            const auto matchesAt = [&](uint32_t candidate) -> bool {
                for (size_t k = 0; k < pattern.size(); ++k) {
                    uint32_t v = 0;
                    if (!Memory::TryRead32(candidate + static_cast<uint32_t>(k * 4u), v) || v != pattern[k]) {
                        return false;
                    }
                }
                return true;
            };
            bool found = false;
            auto cit = g_f6SearchCache.find(cacheKey);
            if (cit != g_f6SearchCache.end() && matchesAt(cit->second)) {
                po = cit->second;
                found = true;
            } else {
                const uint32_t patBytes = static_cast<uint32_t>(pattern.size() * 4u);
                for (uint32_t cur = rangeStart; cur + patBytes <= rangeEnd; cur += 4u) {
                    uint32_t first = 0;
                    if (!Memory::TryRead32(cur, first)) {
                        cur = (cur & ~0xFFFu) + 0x1000u - 4u;
                        continue;
                    }
                    if (first == pattern[0] && matchesAt(cur)) {
                        po = cur;
                        g_f6SearchCache[cacheKey] = cur;
                        found = true;
                        break;
                    }
                }
            }
            ifStack.push_back(found);
            i += extra;
            continue;
        }

        // Skip multi-line payloads cleanly even when not executing.
        if (top3 == 0) {
            const uint8_t sub = static_cast<uint8_t>((w0 >> 25) & 0x7u);
            if (!executing()) {
                if (sub == 3) i += (w1 + 7u) / 8u;
                else if (sub == 4) ++i;
                continue;
            }
            const uint32_t offset = w0 & 0x01FFFFFFu;
            const uint32_t addr = usePo ? (po + offset) : ((ba & 0xFE000000u) + offset);
            if (sub == 0) {
                const uint32_t count = ((w1 >> 16) & 0xFFFFu) + 1u;
                const uint8_t val = static_cast<uint8_t>(w1 & 0xFFu);
                for (uint32_t k = 0; k < count; ++k) {
                    if (!SafeWrite8Locked(code, addr + k, val)) return;
                }
            } else if (sub == 1) {
                const uint32_t count = ((w1 >> 16) & 0xFFFFu) + 1u;
                const uint16_t val = static_cast<uint16_t>(w1 & 0xFFFFu);
                for (uint32_t k = 0; k < count; ++k) {
                    if (!SafeWrite16Locked(code, addr + k * 2u, val)) return;
                }
            } else if (sub == 2) {
                if (!SafeWrite32Locked(code, addr, w1)) return;
            } else if (sub == 3) {
                const uint32_t byteCount = w1;
                const uint32_t extra = (byteCount + 7u) / 8u;
                uint32_t written = 0;
                for (uint32_t e = 0; e < extra; ++e) {
                    const CodeLine& pl = code.lines[i + 1 + e];
                    const uint8_t bytes[8] = {
                        static_cast<uint8_t>((pl.w0 >> 24) & 0xFFu), static_cast<uint8_t>((pl.w0 >> 16) & 0xFFu),
                        static_cast<uint8_t>((pl.w0 >> 8) & 0xFFu),  static_cast<uint8_t>(pl.w0 & 0xFFu),
                        static_cast<uint8_t>((pl.w1 >> 24) & 0xFFu), static_cast<uint8_t>((pl.w1 >> 16) & 0xFFu),
                        static_cast<uint8_t>((pl.w1 >> 8) & 0xFFu),  static_cast<uint8_t>(pl.w1 & 0xFFu),
                    };
                    for (int b = 0; b < 8 && written < byteCount; ++b, ++written) {
                        if (!SafeWrite8Locked(code, addr + written, bytes[b])) return;
                    }
                }
                i += extra;
            } else if (sub == 4) {
                const CodeLine& ctrl = code.lines[++i];
                const uint32_t sizeCode = (ctrl.w0 >> 28) & 0xFu;
                const uint32_t count = ((ctrl.w0 >> 16) & 0xFFFu) + 1u;
                const uint32_t addrInc = ctrl.w0 & 0xFFFFu;
                const uint32_t valInc = ctrl.w1;
                uint32_t curAddr = addr;
                uint32_t curVal = w1;
                for (uint32_t k = 0; k < count; ++k) {
                    if (sizeCode == 0) {
                        if (!SafeWrite8Locked(code, curAddr, static_cast<uint8_t>(curVal & 0xFFu))) return;
                    } else if (sizeCode == 1) {
                        if (!SafeWrite16Locked(code, curAddr, static_cast<uint16_t>(curVal & 0xFFFFu))) return;
                    } else if (sizeCode == 2) {
                        if (!SafeWrite32Locked(code, curAddr, curVal)) return;
                    }
                    curAddr += addrInc;
                    curVal += valInc;
                }
            }
            continue;
        }

        if (!executing()) continue;

        if (top3 == 2) {
            const uint8_t sub = static_cast<uint8_t>((w0 >> 25) & 0x7u);
            const bool addBase = ((w0 >> 16) & 0x1u) != 0;
            const uint32_t base = addBase ? (usePo ? po : ba) : 0u;
            const uint32_t target = base + w1;
            if (sub == 0) {
                uint32_t loaded = 0;
                if (ValidGuestDataAddress(target, 4) && Memory::TryRead32(target, loaded)) ba = loaded;
                else ba = 0;
            } else if (sub == 1) {
                ba = target;
            } else if (sub == 4) {
                uint32_t loaded = 0;
                if (ValidGuestDataAddress(target, 4) && Memory::TryRead32(target, loaded)) po = loaded;
                else po = 0;
            } else if (sub == 5) {
                po = target;
            }
        }
    }
}

std::filesystem::path CrashMarkerPath() {
    return IniPath().parent_path() / ".custom_cheats_crashed";
}

void MaybeReloadLocked() {
    const auto now = std::chrono::steady_clock::now();
    const bool forced = g_reloadRequested.exchange(false, std::memory_order_acq_rel);
    if (!forced && g_loadedOnce) {
        if (now - g_lastStatCheck < std::chrono::seconds(1)) return;
        g_lastStatCheck = now;
        const std::filesystem::path path = IniPath();
        std::error_code ec;
        const bool exists = std::filesystem::is_regular_file(path, ec);
        if (!exists) {
            if (!g_codes.empty() || g_hasMtime) {
                g_codes.clear();
                g_otherSections.clear();
                g_hasMtime = false;
                UpdateActiveFlagLocked();
            }
            return;
        }
        const auto mtime = std::filesystem::last_write_time(path, ec);
        if (!ec && g_hasMtime && mtime == g_lastMtime) return;
    } else {
        g_lastStatCheck = now;
    }
    g_loadedOnce = true;
    ParseIniLocked(IniPath());
}

} // namespace

std::filesystem::path IniPath() {
    if (const char* overridePath = std::getenv("RE4_GECKO_INI"); overridePath != nullptr && *overridePath != '\0') {
        return RuntimeConfigFile::PathFromUtf8(overridePath);
    }
    return RuntimeConfigFile::ApplicationDataDirectory() / "GeckoCodes" / "RB4E08.ini";
}

void RegisterMainDolHeader(const uint8_t* header, size_t size) noexcept {
    if (header == nullptr || size < 0x100) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_mainDolText.clear();
    for (int i = 0; i < 7; ++i) {
        const uint32_t addr = ReadBe32(header + 0x48 + i * 4);
        const uint32_t len = ReadBe32(header + 0x90 + i * 4);
        if (len > 0 && addr != 0) {
            const uint32_t norm = NormalizeCached(addr);
            g_mainDolText.push_back({norm, norm + len});
        }
    }
    g_mainDolLoaded = !g_mainDolText.empty();
    if (g_loadedOnce && !g_codes.empty()) {
        ReclassifyAllLocked(/*logResults=*/false);
    }
}

void RegisterRelTextRanges(uint32_t moduleAddr, const std::vector<std::pair<uint32_t, uint32_t>>& ranges) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto& slot = g_relText[moduleAddr];
    slot.clear();
    for (const auto& [start, end] : ranges) {
        if (end > start) slot.push_back({NormalizeCached(start), NormalizeCached(end)});
    }
    if (g_loadedOnce && !g_codes.empty()) {
        ReclassifyAllLocked(/*logResults=*/false);
    }
}

void UnregisterRelTextRanges(uint32_t moduleAddr) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_relText.erase(moduleAddr);
}

void SetBuildCheatsEnabled(bool enabled) noexcept {
    g_buildCheatsEnabled.store(enabled, std::memory_order_release);
}

bool BuildCheatsEnabled() noexcept {
    return g_buildCheatsEnabled.load(std::memory_order_acquire);
}

void RequestReload() noexcept {
    g_reloadRequested.store(true, std::memory_order_release);
}

void OnGeckoAsmChanged() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    const bool asmOn = Gecko::AsmOn();
    g_lastAsmOn = asmOn;
    if (!asmOn) {
        Gecko::RestoreAllPatches();
        g_f6SearchCache.clear();
    }
    if (g_loadedOnce && !g_codes.empty()) {
        for (auto& c : g_codes) {
            if (!Gecko::IsCodeFaulted(c.name)) {
                c.runtimeBlocked = false;
            }
        }
        ReclassifyAllLocked(/*logResults=*/true);
    }
}

void Apply(bool allowed) noexcept {
    if (!allowed || NetplaySession::Active() || !g_buildCheatsEnabled.load(std::memory_order_acquire)) {
        Gecko::BeginFrame(false);
        return;
    }
    const bool asmOn = Gecko::AsmOn();
    // Fast path: when no codes are enabled, ASM state did not change, and no reload/1-second stat check is due, skip locking.
    static auto s_lastFastCheck = std::chrono::steady_clock::time_point{};
    if (!g_hasActiveCodes.load(std::memory_order_acquire) &&
        !g_reloadRequested.load(std::memory_order_acquire) &&
        asmOn == g_lastAsmOn &&
        !Gecko::HasPatchedFunctions()) {
        const auto now = std::chrono::steady_clock::now();
        if (s_lastFastCheck != std::chrono::steady_clock::time_point{} &&
            now - s_lastFastCheck < std::chrono::seconds(1)) {
            return;
        }
        s_lastFastCheck = now;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    MaybeReloadLocked();
    if (asmOn != g_lastAsmOn) {
        g_lastAsmOn = asmOn;
        if (!asmOn) {
            Gecko::RestoreAllPatches();
            g_f6SearchCache.clear();
        }
        for (auto& c : g_codes) {
            if (!Gecko::IsCodeFaulted(c.name)) {
                c.runtimeBlocked = false;
            }
        }
        ReclassifyAllLocked(/*logResults=*/true);
    }
    Gecko::BeginFrame(asmOn);
    if (!g_hasActiveCodes.load(std::memory_order_relaxed)) {
        Gecko::EndFrame();
        return;
    }
    bool anyBlocked = false;
    for (auto& code : g_codes) {
        if (!code.enabled || !code.supported) continue;
        if (asmOn && Gecko::IsCodeFaulted(code.name)) {
            code.enabled = false;
            code.runtimeBlocked = true;
            code.supported = false;
            code.reason = kReasonInterpFault;
            anyBlocked = true;
            continue;
        }
        g_codesRanThisSession.store(true, std::memory_order_release);
        ExecuteCodeLocked(code);
        if (code.runtimeBlocked) {
            if (Gecko::IsCodeFaulted(code.name)) {
                code.enabled = false;
            }
            anyBlocked = true;
        }
    }
    if (anyBlocked) UpdateActiveFlagLocked();
    Gecko::EndFrame();
}

std::vector<CodeInfo> ListCodes() {
    std::lock_guard<std::mutex> lock(g_mutex);
    MaybeReloadLocked();
    std::vector<CodeInfo> out;
    out.reserve(g_codes.size());
    for (const auto& c : g_codes) {
        CodeInfo info;
        info.name = c.name;
        info.enabled = c.enabled;
        info.supported = c.supported;
        info.reason = c.reason;
        for (const auto& n : c.noteLines) {
            if (!info.notes.empty()) info.notes.push_back('\n');
            info.notes += n;
        }
        for (const auto& r : c.rawLines) {
            if (!info.codeText.empty()) info.codeText.push_back('\n');
            info.codeText += r;
        }
        out.push_back(std::move(info));
    }
    return out;
}

bool SetEnabled(const std::string& name, bool enabled) {
    std::lock_guard<std::mutex> lock(g_mutex);
    MaybeReloadLocked();
    for (auto& c : g_codes) {
        if (c.name == name) {
            if (enabled) {
                if (!c.supported) return false;
                Gecko::ClearCodeFault(c.name);
                c.runtimeBlocked = false;
            }
            c.enabled = enabled;
            if (enabled) g_disabledAfterCrash.store(false, std::memory_order_release);
            UpdateActiveFlagLocked();
            return SaveIniLocked();
        }
    }
    return false;
}

bool AddCode(const std::string& name, const std::string& rawCodeText, std::string& errorOut) {
    const std::string cleanName = Trim(name);
    if (cleanName.empty()) {
        errorOut = "Enter a name for the code.";
        return false;
    }
    if (cleanName.find('\n') != std::string::npos || cleanName.find('\r') != std::string::npos) {
        errorOut = "Name must be a single line.";
        return false;
    }
    CodeEntry entry;
    entry.name = cleanName;
    std::istringstream ss(rawCodeText);
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string trimmed = Trim(line);
        if (trimmed.empty()) continue;
        if (trimmed.front() == '$') continue;  // ignore pasted $Name header if user included it
        if (trimmed.front() == '*') {
            entry.noteLines.push_back(trimmed);
            continue;
        }
        entry.rawLines.push_back(trimmed);
        CodeLine cl{};
        if (ParseCodeLine(trimmed, cl)) {
            entry.lines.push_back(cl);
        } else {
            entry.parseError = true;
            entry.parseErrorReason = "invalid code line";
        }
    }
    if (entry.lines.empty() && !entry.parseError) {
        errorOut = "Paste at least one 8+8 hex Gecko line (e.g. 04123456 00000001).";
        return false;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    MaybeReloadLocked();
    for (const auto& existing : g_codes) {
        if (existing.name == cleanName) {
            errorOut = "A code with that name already exists.";
            return false;
        }
    }
    ClassifyCodeLocked(entry);
    entry.enabled = false;  // new codes start off until the player enables them
    if (entry.supported) {
        RT_LOGF(RT_TAG_OS, "custom cheat: \"%s\" ok\n", entry.name.c_str());
    } else {
        RT_LOGF(RT_TAG_OS, "custom cheat: \"%s\" unsupported (%s)\n", entry.name.c_str(), entry.reason.c_str());
    }
    g_codes.push_back(std::move(entry));
    UpdateActiveFlagLocked();
    if (!SaveIniLocked()) {
        errorOut = "Could not save GeckoCodes/RB4E08.ini.";
        return false;
    }
    return true;
}

bool DeleteCode(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_mutex);
    MaybeReloadLocked();
    const auto it = std::remove_if(g_codes.begin(), g_codes.end(),
                                   [&](const CodeEntry& c) { return c.name == name; });
    if (it == g_codes.end()) return false;
    g_codes.erase(it, g_codes.end());
    UpdateActiveFlagLocked();
    return SaveIniLocked();
}

bool AnyEnabledAndSupported() noexcept {
    return g_hasActiveCodes.load(std::memory_order_acquire);
}

void OnNativeCrash() noexcept {
    if (!g_hasActiveCodes.load(std::memory_order_acquire) ||
        !g_codesRanThisSession.load(std::memory_order_acquire)) {
        return;
    }
    try {
        const std::filesystem::path marker = CrashMarkerPath();
        std::error_code ec;
        std::filesystem::create_directories(marker.parent_path(), ec);
        std::ofstream out(marker, std::ios::out | std::ios::trunc);
        if (out) out << "1\n";
    } catch (...) {
    }
}

void CheckCrashRecoveryAtStartup() noexcept {
    try {
        const std::filesystem::path marker = CrashMarkerPath();
        std::error_code ec;
        if (!std::filesystem::is_regular_file(marker, ec)) return;
        std::filesystem::remove(marker, ec);

        std::lock_guard<std::mutex> lock(g_mutex);
        ParseIniLocked(IniPath());
        bool turnedOffAny = false;
        for (auto& c : g_codes) {
            if (c.enabled) {
                c.enabled = false;
                turnedOffAny = true;
            }
        }
        if (turnedOffAny) {
            UpdateActiveFlagLocked();
            SaveIniLocked();
            g_disabledAfterCrash.store(true, std::memory_order_release);
            RT_LOGF(RT_TAG_OS, "custom cheat: disabled after previous crash\n");
        }
    } catch (...) {
    }
}

bool DisabledAfterCrash() noexcept {
    return g_disabledAfterCrash.load(std::memory_order_acquire);
}

void ClearDisabledAfterCrash() noexcept {
    g_disabledAfterCrash.store(false, std::memory_order_release);
}

} // namespace CustomCheats
