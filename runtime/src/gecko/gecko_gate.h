// Gate, patch manager, and interpreter bridge for Gecko ASM codes (C0/C2/C6/F2/F4/F6 and .text writes).
// Default Off: when Off, no memory is reserved, no patches are installed, and g_hasPatchedFunctions stays false.
#pragma once

#include "isa/ppc_isa_context.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace Gecko {

// Fast relaxed check used at the entry of every translated function (MKW_GECKO_FUNCTION_ENTRY).
extern std::atomic<bool> g_hasPatchedFunctions;

inline bool HasPatchedFunctions() noexcept {
    return g_hasPatchedFunctions.load(std::memory_order_relaxed);
}

// Single gate: true when RE4_GECKO_ASM=1 or the Gecko ASM Codes setting is enabled. Default Off.
bool AsmOn() noexcept;
void SetAsmSetting(bool on) noexcept;
bool AsmSetting() noexcept;

// Called by MKW_GECKO_FUNCTION_ENTRY(addr, ctx) when g_hasPatchedFunctions is true.
// Returns true if funcAddr was patched and executed in the interpreter.
bool TryRunPatchedFunction(uint32_t funcAddr, CpuContext* ctx) noexcept;

// Frame lifecycle called from CustomCheats::Apply() on the guest thread (VI retrace).
void BeginFrame(bool active) noexcept;
void EndFrame() noexcept;

// Restores all patched .text words and clears all C2/C6/text hooks.
void RestoreAllPatches() noexcept;

// Marks a code as active this frame so its patches stay installed across EndFrame().
void TouchCode(const std::string& codeName) noexcept;

// Returns true if the code faulted in the interpreter and was automatically disabled.
bool IsCodeFaulted(const std::string& codeName) noexcept;
void ClearCodeFault(const std::string& codeName) noexcept;

// Runs a C0 code payload (32-bit big-endian instructions) on the guest thread.
// Returns false if the code faulted (and was disabled).
bool RunC0(const std::string& codeName, const std::vector<uint32_t>& instructions) noexcept;

// Installs a C2/D2 ASM insert hook at patchAddr (must be 4-byte aligned in .text).
// Returns false on range/alignment error or fault.
bool InstallC2(const std::string& codeName, uint32_t patchAddr, const std::vector<uint32_t>& instructions) noexcept;

// Installs a C6/D6 unconditional branch from patchAddr to targetAddr.
bool InstallC6(const std::string& codeName, uint32_t patchAddr, uint32_t targetAddr) noexcept;

// Patches .text bytes/halfwords/words (00/02/04/06/08/F2/F4) while backing up originals
// and redirecting the owning function to the interpreter.
bool PatchTextBytes(const std::string& codeName, uint32_t addr, const uint8_t* data, uint32_t len) noexcept;

// Callback registration so a faulted code is also marked disabled in CustomCheats.
using FaultCallbackFn = void (*)(const std::string& codeName);
void SetFaultCallback(FaultCallbackFn cb) noexcept;

} // namespace Gecko
