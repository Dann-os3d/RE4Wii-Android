// Gate, patch manager, and interpreter bridge for Gecko ASM codes.
#include "gecko_gate.h"

#include "abi_bridge.h"
#include "memory.h"
#include "ppc_interpreter.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Gecko {

std::atomic<bool> g_hasPatchedFunctions{false};

namespace {

// Proven unused guest memory windows (see .agents/handoff.md Step 1):
// 1) Low MEM1 0x80001800..0x80003000 (6 KiB, matching Dolphin GeckoCode.cpp;
//    OS globals end at 0x800000FC / resume at 0x80003100, main.dol text0 starts at 0x80004000).
//    Distance to all main.dol .text (0x80004000..0x802AF380) is < 3 MiB (fits 26-bit PPC branch).
constexpr uint32_t kMainBufBase = 0x80001800u;
constexpr uint32_t kMainBufEnd = 0x80003000u;
constexpr uint32_t kSentinelReturnLr = 0x80001800u;
constexpr uint32_t kC0CodeBase = 0x80001810u;
constexpr uint32_t kC0CodeLimit = 0x80001C00u;     // ~1 KiB for C0 payload
constexpr uint32_t kMainC2Base = 0x80001C00u;
constexpr uint32_t kMainC2Limit = 0x80002400u;     // 2 KiB for main.dol C2 handlers
constexpr uint32_t kC0StackTop = 0x80002FE0u;      // ~3 KiB scratch stack (0x80002400..0x80002FE0)

// 2) Above the last REL home (wep54.rel ends at 0x96EADF28; kRelRegionLimit = 0x97000000,
//    kept out of MEM2 arena by system_bridge.cpp). Distance to all 146 RELs is < 16 MiB.
constexpr uint32_t kRelC2Base = 0x96F00000u;
constexpr uint32_t kRelC2Limit = 0x96F80000u;      // 512 KiB for REL C2 handlers

constexpr uint32_t kPpcBlr = 0x4E800020u;

struct PatchedFuncInfo {
    uint32_t start = 0;
    uint32_t end = 0;
    std::string ownerCode;
};

struct WordBackup {
    uint32_t origWord = 0;
    uint32_t funcStart = 0;
    uint32_t funcEnd = 0;
    std::string ownerCode;
};

struct C2Slot {
    uint32_t patchAddr = 0;
    uint32_t handlerAddr = 0;
    uint32_t handlerBytes = 0;
    uint32_t branchInsn = 0;
    std::vector<uint32_t> instructions;
    std::string ownerCode;
};

std::atomic<bool> g_asmSetting{false};
std::atomic<bool> g_asmSettingExplicit{false};
std::atomic<uint64_t> g_interpInsns{0};

std::mutex g_mutex;
std::unordered_map<uint32_t, WordBackup> g_wordBackups;       // aligned word addr -> original word
std::unordered_map<uint32_t, PatchedFuncInfo> g_patchedFuncs; // funcStart -> info
std::unordered_map<uint32_t, C2Slot> g_c2Slots;               // patchAddr -> installed C2
std::unordered_set<std::string> g_activeCodesThisFrame;
std::unordered_set<std::string> g_faultedCodes;
uint32_t g_mainC2Cursor = kMainC2Base;
uint32_t g_relC2Cursor = kRelC2Base;
FaultCallbackFn g_faultCallback = nullptr;

// Telemetry state (guest thread only)
std::chrono::steady_clock::time_point g_lastStatsLog{};
uint64_t g_lastStatsInsns = 0;

bool EnvGeckoAsmOn() noexcept {
    const char* v = std::getenv("RE4_GECKO_ASM");
    return v != nullptr && v[0] == '1';
}

bool EnvGeckoAsmOff() noexcept {
    const char* v = std::getenv("RE4_GECKO_ASM");
    return v != nullptr && v[0] == '0';
}

const char* StatusName(InterpStatus st) noexcept {
    switch (st) {
        case InterpStatus::Returned: return "ok";
        case InterpStatus::StepLimitExceeded: return "step limit exceeded";
        case InterpStatus::UnsupportedInstruction: return "unsupported instruction";
        case InterpStatus::MemoryFault: return "memory fault";
    }
    return "unknown";
}

// Encodes an unconditional relative PPC branch `b target` from `fromAddr`.
bool EncodeRelativeBranch(uint32_t fromAddr, uint32_t targetAddr, uint32_t& outInsn) noexcept {
    const int64_t diff = static_cast<int64_t>(targetAddr) - static_cast<int64_t>(fromAddr);
    if ((diff & 3) != 0) return false;
    if (diff < -0x02000000ll || diff >= 0x02000000ll) return false;
    outInsn = 0x48000000u | (static_cast<uint32_t>(diff) & 0x03FFFFFCu);
    return true;
}

void RebuildPatchedFuncMapLocked() {
    g_patchedFuncs.clear();
    for (const auto& [wordAddr, backup] : g_wordBackups) {
        if (backup.funcStart != 0u) {
            g_patchedFuncs[backup.funcStart] = {backup.funcStart, backup.funcEnd, backup.ownerCode};
        }
    }
    g_hasPatchedFunctions.store(!g_patchedFuncs.empty(), std::memory_order_release);
}

void RestoreCodePatchesLocked(const std::string& codeName) {
    bool removedAny = false;
    for (auto it = g_wordBackups.begin(); it != g_wordBackups.end();) {
        if (it->second.ownerCode == codeName) {
            Memory::TryWrite32(it->first, it->second.origWord);
            it = g_wordBackups.erase(it);
            removedAny = true;
        } else {
            ++it;
        }
    }
    for (auto it = g_c2Slots.begin(); it != g_c2Slots.end();) {
        if (it->second.ownerCode == codeName) {
            it = g_c2Slots.erase(it);
            removedAny = true;
        } else {
            ++it;
        }
    }
    if (g_c2Slots.empty()) {
        g_mainC2Cursor = kMainC2Base;
        g_relC2Cursor = kRelC2Base;
    }
    if (removedAny) {
        RebuildPatchedFuncMapLocked();
    }
}

void RecordFaultLocked(const std::string& codeName, uint32_t pc, uint32_t opcode, InterpStatus st) {
    RT_LOGF(RT_TAG_OS, "gecko: fault in \"%s\" at pc=0x%08X opcode=0x%08X (%s) - disabling code\n",
            codeName.c_str(), pc, opcode, StatusName(st));
    g_faultedCodes.insert(codeName);
    RestoreCodePatchesLocked(codeName);
}

bool BackupAndRegisterWordLocked(const std::string& codeName, uint32_t wordAddr) {
    uint32_t funcStart = 0u;
    uint32_t funcEnd = 0u;
    if (!TranslatedFunctionRegistry::FindOwningFunction(wordAddr, funcStart, funcEnd)) {
        RT_LOGF(RT_TAG_OS, "gecko: cannot find owning function for .text patch at 0x%08X (\"%s\")\n",
                wordAddr, codeName.c_str());
        return false;
    }
    auto it = g_wordBackups.find(wordAddr);
    if (it == g_wordBackups.end()) {
        uint32_t orig = 0u;
        if (!Memory::TryRead32(wordAddr, orig)) return false;
        g_wordBackups.emplace(wordAddr, WordBackup{orig, funcStart, funcEnd, codeName});
    } else {
        it->second.ownerCode = codeName;
        it->second.funcStart = funcStart;
        it->second.funcEnd = funcEnd;
    }
    g_patchedFuncs[funcStart] = {funcStart, funcEnd, codeName};
    g_hasPatchedFunctions.store(true, std::memory_order_release);
    return true;
}

void ExternalCallFromInterp(uint32_t target, CpuContext* ctx, bool isJump) {
    if (isJump) {
        InvokeIndirectJump(target, ctx);
    } else {
        InvokeIndirectCpu(target, ctx);
    }
}

} // namespace

bool AsmOn() noexcept {
    if (EnvGeckoAsmOn()) return true;
    if (EnvGeckoAsmOff()) return false;
    if (g_asmSettingExplicit.load(std::memory_order_acquire)) {
        return g_asmSetting.load(std::memory_order_relaxed);
    }
#if !defined(__ANDROID__)
    return RuntimeConfigFile::GameValue("gecko_asm", 0.0) > 0.5;
#else
    return false;
#endif
}

void SetAsmSetting(bool on) noexcept {
    g_asmSetting.store(on, std::memory_order_relaxed);
    g_asmSettingExplicit.store(true, std::memory_order_release);
    if (!on) {
        RestoreAllPatches();
    }
}

bool AsmSetting() noexcept {
    return AsmOn();
}

void SetFaultCallback(FaultCallbackFn cb) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_faultCallback = cb;
}

bool IsCodeFaulted(const std::string& codeName) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_faultedCodes.count(codeName) != 0;
}

void ClearCodeFault(const std::string& codeName) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_faultedCodes.erase(codeName);
}

void TouchCode(const std::string& codeName) noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_activeCodesThisFrame.insert(codeName);
}

void BeginFrame(bool active) noexcept {
    if (!active || !AsmOn()) {
        if (g_hasPatchedFunctions.load(std::memory_order_relaxed)) {
            RestoreAllPatches();
        }
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_activeCodesThisFrame.clear();
}

void EndFrame() noexcept {
    if (!AsmOn()) {
        return;
    }

    // Remove patches for any code that was disabled or removed since last frame.
    std::vector<uint32_t> patchedList;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        bool removedAny = false;
        for (auto it = g_wordBackups.begin(); it != g_wordBackups.end();) {
            if (g_activeCodesThisFrame.count(it->second.ownerCode) == 0) {
                Memory::TryWrite32(it->first, it->second.origWord);
                it = g_wordBackups.erase(it);
                removedAny = true;
            } else {
                ++it;
            }
        }
        for (auto it = g_c2Slots.begin(); it != g_c2Slots.end();) {
            if (g_activeCodesThisFrame.count(it->second.ownerCode) == 0) {
                it = g_c2Slots.erase(it);
                removedAny = true;
            } else {
                ++it;
            }
        }
        if (g_c2Slots.empty()) {
            g_mainC2Cursor = kMainC2Base;
            g_relC2Cursor = kRelC2Base;
        }
        if (removedAny) {
            RebuildPatchedFuncMapLocked();
        }

        // Periodic 30-second telemetry while AsmOn() is active.
        const auto now = std::chrono::steady_clock::now();
        if (g_lastStatsLog == std::chrono::steady_clock::time_point{}) {
            g_lastStatsLog = now;
            g_lastStatsInsns = g_interpInsns.load(std::memory_order_relaxed);
        } else if (now - g_lastStatsLog >= std::chrono::seconds(30)) {
            const double secs = std::chrono::duration<double>(now - g_lastStatsLog).count();
            const uint64_t total = g_interpInsns.load(std::memory_order_relaxed);
            const double rate = secs > 0.0 ? static_cast<double>(total - g_lastStatsInsns) / secs : 0.0;
            g_lastStatsLog = now;
            g_lastStatsInsns = total;
            patchedList.reserve(g_patchedFuncs.size());
            for (const auto& [addr, _] : g_patchedFuncs) patchedList.push_back(addr);
            std::sort(patchedList.begin(), patchedList.end());
            std::string fnStr;
            for (size_t i = 0; i < patchedList.size() && i < 8; ++i) {
                char buf[16];
                std::snprintf(buf, sizeof(buf), "%s0x%08X", i ? "," : "", patchedList[i]);
                fnStr += buf;
            }
            if (patchedList.size() > 8) fnStr += ",...";
            RT_LOGF(RT_TAG_OS, "gecko: interp %.1f insns/s (%zu patched fn(s)%s%s)\n",
                    rate, patchedList.size(), fnStr.empty() ? "" : ": ", fnStr.c_str());
        }
    }
}

void RestoreAllPatches() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const auto& [wordAddr, backup] : g_wordBackups) {
        Memory::TryWrite32(wordAddr, backup.origWord);
    }
    g_wordBackups.clear();
    g_c2Slots.clear();
    g_patchedFuncs.clear();
    g_activeCodesThisFrame.clear();
    g_mainC2Cursor = kMainC2Base;
    g_relC2Cursor = kRelC2Base;
    g_hasPatchedFunctions.store(false, std::memory_order_release);
}

bool RunC0(const std::string& codeName, const std::vector<uint32_t>& instructions) noexcept {
    if (!AsmOn() || instructions.empty()) return false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_faultedCodes.count(codeName) != 0) return false;
        g_activeCodesThisFrame.insert(codeName);
    }

    // Trim trailing 0x00000000 padding word(s) and ensure the buffer ends with blr.
    size_t count = instructions.size();
    while (count > 0 && instructions[count - 1] == 0u) --count;
    if (count == 0) return true;
    const bool needsBlr = (instructions[count - 1] != kPpcBlr);
    const uint32_t totalBytes = static_cast<uint32_t>((count + (needsBlr ? 1u : 0u)) * 4u);
    if (kC0CodeBase + totalBytes > kC0CodeLimit) {
        FaultCallbackFn cb = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            RecordFaultLocked(codeName, kC0CodeBase, 0u, InterpStatus::MemoryFault);
            cb = g_faultCallback;
        }
        if (cb) cb(codeName);
        return false;
    }

    if (!Memory::TryWrite32(kSentinelReturnLr, kPpcBlr)) return false;
    for (size_t i = 0; i < count; ++i) {
        if (!Memory::TryWrite32(kC0CodeBase + static_cast<uint32_t>(i * 4u), instructions[i])) {
            return false;
        }
    }
    if (needsBlr) {
        if (!Memory::TryWrite32(kC0CodeBase + static_cast<uint32_t>(count * 4u), kPpcBlr)) {
            return false;
        }
    }

    CpuContext scratch{};
    const CpuContext* base = g_currentCpuContext ? g_currentCpuContext : &GetPersistentCpuContext();
    scratch.gpr[1] = kC0StackTop;
    scratch.gpr[2] = base->gpr[2];
    scratch.gpr[13] = base->gpr[13];
    scratch.lr = kSentinelReturnLr;
    scratch.msr = base->msr;
    scratch.fpscr = base->fpscr;
    for (int i = 0; i < 8; ++i) scratch.gqr[i] = base->gqr[i];

    InterpRunOptions opts{};
    opts.entryPc = kC0CodeBase;
    opts.returnLr = kSentinelReturnLr;
    opts.localRangeStart = kC0CodeBase;
    opts.localRangeEnd = kC0CodeBase + totalBytes;
    opts.auxRange1Start = kMainBufBase;
    opts.auxRange1End = kMainBufEnd;
    opts.auxRange2Start = kRelC2Base;
    opts.auxRange2End = kRelC2Limit;
    opts.maxSteps = 500000;
    opts.externalCall = ExternalCallFromInterp;

    const InterpResult res = RunInterpreter(scratch, opts);
    g_interpInsns.fetch_add(res.instructionsExecuted, std::memory_order_relaxed);
    if (res.status != InterpStatus::Returned) {
        FaultCallbackFn cb = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            RecordFaultLocked(codeName, res.faultPc, res.faultOpcode, res.status);
            cb = g_faultCallback;
        }
        if (cb) cb(codeName);
        return false;
    }
    return true;
}

bool InstallC2(const std::string& codeName, uint32_t patchAddr, const std::vector<uint32_t>& instructions) noexcept {
    if (!AsmOn() || (patchAddr & 3u) != 0u || instructions.empty()) return false;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_faultedCodes.count(codeName) != 0) return false;
    g_activeCodesThisFrame.insert(codeName);

    // Fast path: identical C2 already installed at patchAddr.
    auto existing = g_c2Slots.find(patchAddr);
    if (existing != g_c2Slots.end() &&
        existing->second.ownerCode == codeName &&
        existing->second.instructions == instructions) {
        uint32_t cur = 0u;
        if (Memory::TryRead32(patchAddr, cur) && cur != existing->second.branchInsn) {
            Memory::TryWrite32(patchAddr, existing->second.branchInsn);
        }
        return true;
    }

    // Trim trailing 0x00000000 placeholder word (replaced by branch back to patchAddr + 4).
    size_t bodyCount = instructions.size();
    while (bodyCount > 0 && instructions[bodyCount - 1] == 0u) --bodyCount;
    const uint32_t handlerWords = static_cast<uint32_t>(bodyCount + 1u);
    const uint32_t handlerBytes = handlerWords * 4u;

    const bool isRel = (patchAddr >= 0x90000000u);
    uint32_t& cursor = isRel ? g_relC2Cursor : g_mainC2Cursor;
    const uint32_t limit = isRel ? kRelC2Limit : kMainC2Limit;
    if (cursor + handlerBytes > limit) {
        RT_LOGF(RT_TAG_OS, "gecko: C2 buffer full for \"%s\" at 0x%08X\n", codeName.c_str(), patchAddr);
        return false;
    }

    const uint32_t handlerAddr = cursor;
    uint32_t branchToHandler = 0u;
    uint32_t branchBack = 0u;
    if (!EncodeRelativeBranch(patchAddr, handlerAddr, branchToHandler) ||
        !EncodeRelativeBranch(handlerAddr + static_cast<uint32_t>(bodyCount * 4u), patchAddr + 4u, branchBack)) {
        RT_LOGF(RT_TAG_OS, "gecko: C2 branch out of range for \"%s\" at 0x%08X -> 0x%08X\n",
                codeName.c_str(), patchAddr, handlerAddr);
        return false;
    }

    if (!BackupAndRegisterWordLocked(codeName, patchAddr)) {
        return false;
    }

    for (size_t i = 0; i < bodyCount; ++i) {
        if (!Memory::TryWrite32(handlerAddr + static_cast<uint32_t>(i * 4u), instructions[i])) {
            return false;
        }
    }
    if (!Memory::TryWrite32(handlerAddr + static_cast<uint32_t>(bodyCount * 4u), branchBack)) {
        return false;
    }
    if (!Memory::TryWrite32(patchAddr, branchToHandler)) {
        return false;
    }

    cursor += handlerBytes;
    g_c2Slots[patchAddr] = C2Slot{patchAddr, handlerAddr, handlerBytes, branchToHandler, instructions, codeName};
    return true;
}

bool InstallC6(const std::string& codeName, uint32_t patchAddr, uint32_t targetAddr) noexcept {
    if (!AsmOn() || (patchAddr & 3u) != 0u || (targetAddr & 3u) != 0u) return false;
    uint32_t branchInsn = 0u;
    if (!EncodeRelativeBranch(patchAddr, targetAddr, branchInsn)) return false;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_faultedCodes.count(codeName) != 0) return false;
    g_activeCodesThisFrame.insert(codeName);
    if (!BackupAndRegisterWordLocked(codeName, patchAddr)) return false;
    return Memory::TryWrite32(patchAddr, branchInsn);
}

bool PatchTextBytes(const std::string& codeName, uint32_t addr, const uint8_t* data, uint32_t len) noexcept {
    if (!AsmOn() || data == nullptr || len == 0u) return false;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_faultedCodes.count(codeName) != 0) return false;
    g_activeCodesThisFrame.insert(codeName);

    const uint32_t firstWord = addr & ~3u;
    const uint32_t lastWord = (addr + len - 1u) & ~3u;
    for (uint32_t w = firstWord; w <= lastWord; w += 4u) {
        if (!BackupAndRegisterWordLocked(codeName, w)) {
            return false;
        }
    }
    for (uint32_t i = 0; i < len; ++i) {
        if (!Memory::TryWrite8(addr + i, data[i])) {
            return false;
        }
    }
    return true;
}

bool TryRunPatchedFunction(uint32_t funcAddr, CpuContext* ctx) noexcept {
    if (ctx == nullptr || !g_hasPatchedFunctions.load(std::memory_order_acquire)) {
        return false;
    }

    PatchedFuncInfo info{};
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_patchedFuncs.find(funcAddr);
        if (it == g_patchedFuncs.end()) {
            return false;
        }
        info = it->second;
    }

    InterpRunOptions opts{};
    opts.entryPc = funcAddr;
    opts.returnLr = ctx->lr & ~3u;
    opts.localRangeStart = info.start;
    opts.localRangeEnd = info.end;
    opts.auxRange1Start = kMainC2Base;
    opts.auxRange1End = kMainC2Limit;
    opts.auxRange2Start = kRelC2Base;
    opts.auxRange2End = kRelC2Limit;
    opts.maxSteps = 2000000;
    opts.externalCall = ExternalCallFromInterp;

    const InterpResult res = RunInterpreter(*ctx, opts);
    g_interpInsns.fetch_add(res.instructionsExecuted, std::memory_order_relaxed);
    if (res.status != InterpStatus::Returned) {
        FaultCallbackFn cb = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            RecordFaultLocked(info.ownerCode, res.faultPc, res.faultOpcode, res.status);
            cb = g_faultCallback;
        }
        if (cb) cb(info.ownerCode);
    }
    return true;
}

} // namespace Gecko
