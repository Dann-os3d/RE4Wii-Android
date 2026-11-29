#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

#include <csetjmp>

#include "memory.h"

// Windows' SehLogger longjmps out of a vectored exception handler, where plain setjmp/longjmp is
// the norm. A POSIX signal handler jumping back to here must use the sig-prefixed pair instead:
// only sigsetjmp/siglongjmp save and restore the process signal mask, which is what keeps SIGSEGV
// from staying blocked (and a second fault during the same ctor loop from escalating instead of
// trapping) after the first recovered fault.
#if defined(_WIN32)
using MkwJmpBuf = jmp_buf;
#define MKW_SETJMP(buf) setjmp(buf)
#else
using MkwJmpBuf = sigjmp_buf;
#define MKW_SETJMP(buf) sigsetjmp(buf, 1)
#endif

// Global flag to suppress SEH reporting (caught by system_bridge)
extern bool g_suppressSehReporting;
#if defined(__cpp_constinit)
#define MKW_CONSTINIT constinit
#else
#define MKW_CONSTINIT
#endif
// Jump buffer for SEH recovery. `constinit` avoids weak _ZTH* TLS dynamic-init PLT stubs.
extern MKW_CONSTINIT thread_local MkwJmpBuf* g_sehJumpTarget;
// SEH details for the most recent trapped exception (used during ctor execution).
extern MKW_CONSTINIT thread_local uint32_t g_sehLastExceptionCode;
extern MKW_CONSTINIT thread_local uintptr_t g_sehLastExceptionAddress;
extern MKW_CONSTINIT thread_local uintptr_t g_sehLastAccessedAddress;
extern MKW_CONSTINIT thread_local uint32_t g_sehLastAccessType;

void WriteFatalLog(std::string_view reason);
void SetRuntimeExitCode(int code);
void MarkFatalErrorReported();

// Centralized crash reporting (defined in main.cpp). Every fatal path funnels
// through these so the per-run log folder always receives the same artifact
// set: crash_<reason>.txt with registers/backtrace/heuristics, plus MEM1/MEM2
// snapshots a developer can walk offline.
namespace RuntimeCrash {

// Writes crash_<reason>.txt (and, once per process, the guest memory
// snapshots) into the current run's log folder. Safe to call from any fatal
// path; never throws.
void WriteCrashArtifacts(std::string_view reason,
                         std::string_view extraDetails = {},
                         const uint32_t* missingGuestTarget = nullptr) noexcept;

// Full fatal path for a guest jump to an untranslated/invalid target:
// stderr diagnostics, crash artifacts, popup, exit.
[[noreturn]] void FatalMissingGuestTarget(uint32_t target, struct CpuContext* cpu) noexcept;

} // namespace RuntimeCrash

// Shows a user-facing explanation for a fatal runtime error. Declared here with
// its two siblings; all three are defined in main.cpp so translated dispatch,
// HLE, memory and Aurora callbacks share one popup and duplicate failures do
// not stack dialogs. (The ISA package declares this independently at
// isa/ppc_isa_context.h - that is its standalone host seam, not a duplicate.)
void ShowRuntimeFatalPopup(std::string_view category, std::string_view details) noexcept;

// Mario Kart Wii's translated entry point. The products always boot here, so
// this is applied as the default while parsing the command line; there is no
// flag to override it.
inline constexpr uint32_t kDefaultEntryAddress = 0x8000403Cu;

// 24 MiB MEM2 mod region below the REL homes (0x96000000), leaving 72 MiB (0x90000800..0x94800000)
// for the guest MEM2 arena (real Wii has 64 MiB total):
//   0x94800000..0x94900000 (1.00 MiB): remake reactions archive (melee/react.dat)
//   0x94900000..0x94940000 ( 256 KiB): generated remake reaction sequences
//   0x94940000..0x94AC0000 (1.50 MiB): remake melee archive (melee/melee.dat)
//   0x94AC0000..0x94B00000 ( 256 KiB): copied Ganado axe motion for Leon
//   0x94B00000..0x94D80000 (2.50 MiB): remake finishers archive (melee/finish.dat)
//   0x94D80000..0x95000000 (2.50 MiB): vanilla disc Leon archive for Remake cutscenes
//   0x95000000..0x95E00000 (14.0 MiB): oversized player .drs archives (e.g. Leon Remake mods)
//   0x95E00000..0x95F80000 (1.50 MiB): remake movement archive (melee/move.dat)
//   0x95F80000..0x96000000 ( 512 KiB): generated remake movement sequences
inline constexpr uint32_t kRemakeReactAddr = 0x94800000u;
inline constexpr uint32_t kRemakeReactSize = 0x00100000u;
inline constexpr uint32_t kRemakeReactSeqAddr = 0x94900000u;
inline constexpr uint32_t kRemakeReactSeqSize = 0x00040000u;
inline constexpr uint32_t kRemakeMeleeAddr = 0x94940000u;
inline constexpr uint32_t kRemakeMeleeSize = 0x00180000u;
inline constexpr uint32_t kRemakeMeleeAxeAddr = 0x94AC0000u;
inline constexpr uint32_t kRemakeMeleeAxeSize = 0x00040000u;
inline constexpr uint32_t kRemakeFinishAddr = 0x94B00000u;
inline constexpr uint32_t kRemakeFinishSize = 0x00280000u;
inline constexpr uint32_t kRemakeVanillaLeonAddr = 0x94D80000u;
inline constexpr uint32_t kRemakeVanillaLeonSize = 0x00280000u;
inline constexpr uint32_t kBigPlayerAddr = 0x95000000u;
inline constexpr uint32_t kBigPlayerSize = 0x00E00000u;
inline constexpr uint32_t kRemakeMoveAddr = 0x95E00000u;
inline constexpr uint32_t kRemakeMoveSize = 0x00180000u;
inline constexpr uint32_t kRemakeMoveSeqAddr = 0x95F80000u;
inline constexpr uint32_t kRemakeMoveSeqSize = 0x00080000u;

class SystemBridge {
public:
    static void Initialize();

private:
    static const Memory::RegionConfig* FindRegionConfig(const Memory::Config& config, std::string_view name);
    static void SeedLowMemDefaults(const Memory::Config& config);
    
public:
    static void DumpCpuState(const struct CpuContext* cpu);
    static void DumpCpuState(std::ostream& os, const struct CpuContext* cpu);

    // Crash-path helpers shared by the centralized reporter in main.cpp.
    // DumpCrashHeuristics prints plain-language "likely cause" hints derived
    // from the register state; WriteGuestMemorySnapshot writes MEM1 to
    // `mem1Path` and MEM2 to `mem1Path + ".mem2"`, logging outcomes to `os`.
    static void DumpCrashHeuristics(std::ostream& os, const struct CpuContext* cpu,
                                    const uint32_t* missingGuestTarget);
    // Stack hints and the guest backchain for `cpu` (also used for live stall diagnostics).
    static void DumpGuestStack(std::ostream& os, const struct CpuContext* cpu);
    static void WriteGuestMemorySnapshot(std::ostream& os, const std::filesystem::path& mem1Path);
};
