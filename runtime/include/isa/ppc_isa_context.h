#pragma once
#include "ppc_isa_fpenv.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string_view>

void ShowRuntimeFatalPopup(std::string_view category, std::string_view details) noexcept;

union PPC_FPR {
    uint64_t raw;
    double d;
    struct {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        float ps1; // Low word (Least Significant)
        float ps0; // High word (Most Significant)
#else
        float ps0; // High word
        float ps1; // Low word
#endif
    } paired;
};

// PowerPC CPU Context
struct CpuContext {
    // Standard GPRs
    uint32_t gpr[32];

    // Special Purpose Registers defined by standard PPC
    uint32_t cr;        // Condition Register
    uint32_t lr;        // Link Register
    uint32_t ctr;       // Count Register
    uint32_t xer;       // Integer Exception Register
    uint32_t fpscr;     // Floating-Point Status and Control Register

    // Program State
    uint32_t pc;        // Program Counter (not used alot tho)

    // Floating Point Registers (Modified for Paired Single support)
    PPC_FPR  fpr[32];

    // Broadway Specific Extensions
    uint32_t gqr[8];    // Graphics Quantization Registers
    uint32_t hid0;      // HID0
    uint32_t hid1;      // HID1
    uint32_t hid2;      // HID2

    uint32_t srr0;      // Save/Restore Register 0
    uint32_t srr1;      // Save/Restore Register 1
    uint32_t msr;       // Machine State Register

    // The host thread that has this context ambient (CpuContextScope), as its thread pointer; 0 when
    // none. Lets the call-site check skip the dynamic TLS lookup of g_currentCpuContext (libmain is
    // dlopen'd on Android, so every thread_local read goes through the TLSDESC resolver). Never
    // copied: a copy of a context is a different context.
    struct AmbientThread {
        std::atomic<uintptr_t> tp{0};
        AmbientThread() = default;
        AmbientThread(const AmbientThread&) noexcept {}
        AmbientThread& operator=(const AmbientThread&) noexcept { return *this; }
    } ambientThread;
};

inline thread_local CpuContext* g_currentCpuContext = nullptr;

inline uintptr_t HostThreadPointer() noexcept
{
#if defined(__aarch64__)
    return reinterpret_cast<uintptr_t>(__builtin_thread_pointer());
#else
    return 0;
#endif
}

// Kill switch for single-owner HostThreadPointer() TLS fast paths (RE4_TLS_FAST_OWNER=0 restores
// pure thread_local access). Checked only once on first owner claim, so zero cost on the hot path.
inline bool MkwTlsFastOwnerEnabled() noexcept
{
    static const bool enabled = [] {
        const char* v = std::getenv("RE4_TLS_FAST_OWNER");
        return v == nullptr || v[0] != '0';
    }();
    return enabled;
}

// Moves the ambient mark from one context to the next on this thread. A context is marked with this
// thread only while it is this thread's g_currentCpuContext, so a match below is always right; a miss
// (another thread used the context since) falls back to the TLS read.
inline void MoveAmbientCpuContext(CpuContext* from, CpuContext* to) noexcept
{
#if defined(__aarch64__)
    if (from)
        from->ambientThread.tp.store(0, std::memory_order_relaxed);
    if (to)
        to->ambientThread.tp.store(HostThreadPointer(), std::memory_order_relaxed);
#else
    (void)from;
    (void)to;
#endif
}

class CpuContextScope {
public:
    explicit CpuContextScope(CpuContext* ctx)
        : previous_(g_currentCpuContext), ctx_(ctx)
    {
        g_currentCpuContext = ctx;
        MoveAmbientCpuContext(previous_, ctx);

        savedMxcsr_ = MkwGetHostFpControl();
        if (ctx != nullptr)
            MkwApplyHostNiMode(ctx->fpscr);
    }

    ~CpuContextScope()
    {
        g_currentCpuContext = previous_;
        MoveAmbientCpuContext(ctx_, previous_);
        if (previous_ != nullptr)
            MkwApplyHostNiMode(previous_->fpscr);
        else
            MkwRestoreHostMxcsr(savedMxcsr_);
    }

    CpuContextScope(const CpuContextScope&) = delete;
    CpuContextScope& operator=(const CpuContextScope&) = delete;

private:
    CpuContext* previous_ = nullptr;
    CpuContext* ctx_ = nullptr;
    uint32_t savedMxcsr_ = 0;
};

inline CpuContext* TryGetCpuContext() noexcept
{
    return g_currentCpuContext;
}

// Same as TryGetCpuContext() == cpu (cpu non-null), without the TLS read on the usual path.
inline bool IsCurrentCpuContext(const CpuContext* cpu) noexcept
{
#if defined(__aarch64__)
    if (cpu->ambientThread.tp.load(std::memory_order_relaxed) == HostThreadPointer())
        return true;
#endif
    return g_currentCpuContext == cpu;
}

inline CpuContext* CurrentCpuContext()
{
    CpuContext* cpu = TryGetCpuContext();
    if (!cpu) {
        std::cerr << "[runtime] CRITICAL: CurrentCpuContext is NULL. "
                  << "Did you forget to create a CpuContextScope?" << std::endl;
        ShowRuntimeFatalPopup("Runtime context failure",
                              "The game stopped because a translated function tried to run without a CPU context.");
        std::abort();
    }

    if (cpu->gpr[1] == 0) {
        std::cerr << "[runtime] CRITICAL: Guest Stack Pointer (r1) is NULL (0x00000000). "
                  << "The emulated program has crashed." << std::endl;
        ShowRuntimeFatalPopup("Guest execution failure",
                              "The game stopped because the guest stack pointer became null while translated code was running.");
        std::abort(); // Stop immediately so you can debug the cause.
    }
    return cpu;
}

// Condition Register Fields
#define CR_LT 0
#define CR_GT 1
#define CR_EQ 2
#define CR_SO 3

extern "C" void DumpHostStackTraceForRuntimeHelper();
void MarkFatalErrorReported();

[[noreturn]] inline void PPC_Undefined(uint32_t pc, uint32_t rawInstruction, const char* details)
{
    std::fprintf(stderr,
                 "[runtime] UNDEFINED guest instruction: pc=0x%08X raw=0x%08X %s\n",
                 pc,
                 rawInstruction,
                 details ? details : "");
    char message[256]{};
    std::snprintf(message, sizeof(message),
                  "The game stopped because it reached an unsupported guest instruction at PC 0x%08X (instruction 0x%08X).\n\n%s",
                  pc, rawInstruction, details ? details : "No additional details were provided.");
    ShowRuntimeFatalPopup("Unsupported guest instruction", message);
    std::abort();
}

// Used by generated code when the translator encounters privileged/unmodeled PPC instructions
// (e.g. rfi). This is intentionally loud so missing HLE hooks are easy to find.
#define UNDEFINED(pc, rawInstruction, details) PPC_Undefined((pc), (rawInstruction), (details))

// Helper to set CR bits (Signed)
inline void SetCR(CpuContext* cpu, int field, int32_t a, int32_t b) {
    uint32_t crField = 0;
    if (a < b) crField |= 0x8; // LT
    if (a > b) crField |= 0x4; // GT
    if (a == b) crField |= 0x2; // EQ
    crField |= (cpu->xer >> 31) & 1u; // SO
    
    int shift = (7 - field) * 4;
    uint32_t mask = 0xF << shift;
    cpu->cr = (cpu->cr & ~mask) | (crField << shift);
}

// Helper to set CR bits (Unsigned)
inline void SetCR(CpuContext* cpu, int field, uint32_t a, uint32_t b) {
    uint32_t crField = 0;
    if (a < b) crField |= 0x8; // LT
    if (a > b) crField |= 0x4; // GT
    if (a == b) crField |= 0x2; // EQ
    crField |= (cpu->xer >> 31) & 1u; // SO
    
    int shift = (7 - field) * 4;
    uint32_t mask = 0xF << shift;
    cpu->cr = (cpu->cr & ~mask) | (crField << shift);
}

// Helper to set CR bits when XER[SO] is proven permanently zero (Signed / Unsigned)
inline void SetCRNoSo(CpuContext* cpu, int field, int32_t a, int32_t b) {
    uint32_t crField = (a < b ? 0x8u : 0u) | (a > b ? 0x4u : 0u) | (a == b ? 0x2u : 0u);
    int shift = (7 - field) * 4;
    cpu->cr = (cpu->cr & ~(0xFu << shift)) | (crField << shift);
}

inline void SetCRNoSo(CpuContext* cpu, int field, uint32_t a, uint32_t b) {
    uint32_t crField = (a < b ? 0x8u : 0u) | (a > b ? 0x4u : 0u) | (a == b ? 0x2u : 0u);
    int shift = (7 - field) * 4;
    cpu->cr = (cpu->cr & ~(0xFu << shift)) | (crField << shift);
}

// Helper to set CR bits (Floating-point)
inline void SetCRFloat(CpuContext* cpu, int field, double a, double b) {
    uint32_t crField = 0;
    if (std::isnan(a) || std::isnan(b)) {
        // Unordered: LT/GT/EQ clear, SO set.
        crField = 0x1;
    } else {
        if (a < b) crField |= 0x8; // LT
        if (a > b) crField |= 0x4; // GT
        if (a == b) crField |= 0x2; // EQ
    }

    int shift = (7 - field) * 4;
    uint32_t mask = 0xF << shift;
    cpu->cr = (cpu->cr & ~mask) | (crField << shift);
}

// Helper to get CR bit
inline bool GetCRBit(CpuContext* cpu, int field, int bit) {
    int shift = (7 - field) * 4 + (3 - bit);
    return (cpu->cr >> shift) & 1;
}
