// Unit tests for runtime/src/gecko/ppc_interpreter.cpp against the translated
// ISA helpers (ppc_isa_float.h, ppc_isa_int.h, ppc_isa_cr.h).
//
// Build (llvm-mingw clang++ on Windows):
//   clang++ -std=gnu++17 -O2 -fno-fast-math -ffp-contract=off -march=x86-64-v3
//       -I runtime/include -I runtime/src/gecko
//       runtime/tests/ppc_interpreter_tests.cpp runtime/src/gecko/ppc_interpreter.cpp
//       -o generated/tasks/2.0/gecko-asm/ppc_interpreter_tests.exe

#include "isa/ppc_isa_cr.h"
#include "isa/ppc_isa_float.h"
#include "isa/ppc_isa_int.h"
#include "memory.h"
#include "ppc_interpreter.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

// Minimal in-memory big-endian Memory:: implementation for standalone testing.
namespace {
constexpr uint32_t kRamBase = 0x80000000u;
constexpr uint32_t kRamSize = 0x00020000u;
uint8_t g_ram[kRamSize]{};

inline bool InRam(uint32_t addr, uint32_t len) noexcept {
    return addr >= kRamBase && (addr - kRamBase) + len <= kRamSize;
}

uint32_t g_extCallCount = 0;
uint32_t g_extLastTarget = 0;
void MockExternalCall(uint32_t target, CpuContext* ctx, bool /*isJump*/) {
    ++g_extCallCount;
    g_extLastTarget = target;
    // Simulate a callee that returns r3 * 10.
    ctx->gpr[3] = ctx->gpr[3] * 10u;
}

} // namespace

namespace RecompMod {
std::atomic<uint8_t> g_executableWriteGuardPages[kExecutableWriteGuardPageCount]{};
} // namespace RecompMod

namespace MemoryInline {
PageEntry g_pageTable[kPageCount]{};
uintptr_t g_fullReadablePageBias[kPageCount]{};
uintptr_t g_fullWritablePageBias[kPageCount]{};
const SparseWritablePageTable* g_sparseWritablePageTables[kPageCount]{};
uint8_t Read8Slow(uint32_t addr) {
    if (!InRam(addr, 1)) throw Memory::AccessViolation(addr, 1, "oob");
    return g_ram[addr - kRamBase];
}
uint16_t Read16Slow(uint32_t addr) {
    if (!InRam(addr, 2)) throw Memory::AccessViolation(addr, 2, "oob");
    const uint32_t o = addr - kRamBase;
    return static_cast<uint16_t>((uint16_t(g_ram[o]) << 8) | g_ram[o + 1]);
}
uint32_t Read32Slow(uint32_t addr) {
    if (!InRam(addr, 4)) throw Memory::AccessViolation(addr, 4, "oob");
    const uint32_t o = addr - kRamBase;
    return (uint32_t(g_ram[o]) << 24) | (uint32_t(g_ram[o + 1]) << 16) |
           (uint32_t(g_ram[o + 2]) << 8) | uint32_t(g_ram[o + 3]);
}
void Write8Slow(uint32_t addr, uint8_t v) {
    if (!InRam(addr, 1)) throw Memory::AccessViolation(addr, 1, "oob");
    g_ram[addr - kRamBase] = v;
}
void Write16Slow(uint32_t addr, uint16_t v) {
    if (!InRam(addr, 2)) throw Memory::AccessViolation(addr, 2, "oob");
    const uint32_t o = addr - kRamBase;
    g_ram[o] = static_cast<uint8_t>(v >> 8);
    g_ram[o + 1] = static_cast<uint8_t>(v);
}
void Write32Slow(uint32_t addr, uint32_t v) {
    if (!InRam(addr, 4)) throw Memory::AccessViolation(addr, 4, "oob");
    const uint32_t o = addr - kRamBase;
    g_ram[o] = static_cast<uint8_t>(v >> 24);
    g_ram[o + 1] = static_cast<uint8_t>(v >> 16);
    g_ram[o + 2] = static_cast<uint8_t>(v >> 8);
    g_ram[o + 3] = static_cast<uint8_t>(v);
}
} // namespace MemoryInline
Memory::AccessViolation::AccessViolation(uint32_t address, size_t length, std::string_view reason)
    : std::runtime_error(std::string(reason)), address_(address), length_(length), reason_(reason) {}

extern "C" uint32_t PPC_Mftb() { return 0x12345678u; }
extern "C" uint32_t PPC_Mftbu() { return 0x00000001u; }
extern "C" uint32_t PPC_ReadSpr(uint32_t) { return 0u; }
extern "C" void PPC_WriteSpr(uint32_t, uint32_t) {}

namespace {

int g_failures = 0;

void Check(bool cond, const char* name) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        ++g_failures;
    }
}

void WriteCode(uint32_t base, const std::vector<uint32_t>& insns) {
    for (size_t i = 0; i < insns.size(); ++i) {
        Memory::Write32(base + static_cast<uint32_t>(i * 4u), insns[i]);
    }
}

Gecko::InterpResult RunBuf(CpuContext& ctx, uint32_t base, const std::vector<uint32_t>& insns,
                           Gecko::ExternalCallFn ext = nullptr) {
    WriteCode(base, insns);
    ctx.lr = 0x80000100u;
    Gecko::InterpRunOptions opts{};
    opts.entryPc = base;
    opts.returnLr = 0x80000100u;
    opts.localRangeStart = base;
    opts.localRangeEnd = base + static_cast<uint32_t>(insns.size() * 4u);
    opts.maxSteps = 10000;
    opts.externalCall = ext;
    return Gecko::RunInterpreter(ctx, opts);
}

void TestIntegerAndBranch() {
    CpuContext ctx{};
    // li r3, 7; li r4, 5; add r5, r3, r4; mullw r6, r5, r3; rlwinm r7, r6, 2, 0, 29;
    // cmpwi r7, 336; beq +8; li r8, 1; li r8, 99; blr
    const std::vector<uint32_t> code = {
        0x38600007u, // li r3, 7
        0x38800005u, // li r4, 5
        0x7CA32214u, // add r5, r3, r4 (= 12)
        0x7CC519D6u, // mullw r6, r5, r3 (= 84)
        0x54C7103Au, // rlwinm r7, r6, 2, 0, 29 (= 336)
        0x2C070150u, // cmpwi cr0, r7, 336
        0x41820008u, // beq +8 (skip li r8, 1)
        0x39000001u, // li r8, 1
        0x39000063u, // li r8, 99
        0x4E800020u, // blr
    };
    const auto res = RunBuf(ctx, 0x80001000u, code);
    Check(res.status == Gecko::InterpStatus::Returned, "int_branch status");
    Check(ctx.gpr[5] == 12u, "int add");
    Check(ctx.gpr[6] == 84u, "int mullw");
    Check(ctx.gpr[7] == 336u, "int rlwinm");
    Check(ctx.gpr[8] == 99u, "branch beq taken");
}

void TestExternalCallAndReturn() {
    CpuContext ctx{};
    g_extCallCount = 0;
    g_extLastTarget = 0;
    // mflr r12; li r3, 4; bl 0x80005000 (external); addi r3, r3, 2; mtlr r12; blr
    const uint32_t base = 0x80001100u;
    const uint32_t extTarget = 0x80005000u;
    const uint32_t blInsn = 0x48000001u | ((extTarget - (base + 8u)) & 0x03FFFFFCu);
    const std::vector<uint32_t> code = {
        0x7D8802A6u, // mflr r12
        0x38600004u, // li r3, 4
        blInsn,      // bl 0x80005000 -> r3 becomes 40
        0x38630002u, // addi r3, r3, 2 -> 42
        0x7D8803A6u, // mtlr r12
        0x4E800020u, // blr
    };
    const auto res = RunBuf(ctx, base, code, MockExternalCall);
    Check(res.status == Gecko::InterpStatus::Returned, "ext_call status");
    Check(g_extCallCount == 1u && g_extLastTarget == extTarget, "ext_call invoked");
    Check(ctx.gpr[3] == 42u, "ext_call resumed after return");
}

void TestLoadStore() {
    CpuContext ctx{};
    ctx.gpr[10] = 0x80010000u;
    ctx.gpr[3] = 0xDEADBEEFu;
    ctx.gpr[4] = 0x00008001u;
    // stw r3, 0(r10); sth r4, 4(r10); stb r4, 6(r10); lwz r5, 0(r10); lha r6, 4(r10); lbz r7, 6(r10); blr
    const std::vector<uint32_t> code = {
        0x906A0000u, // stw r3, 0(r10)
        0xB08A0004u, // sth r4, 4(r10)
        0x988A0006u, // stb r4, 6(r10)
        0x80AA0000u, // lwz r5, 0(r10)
        0xA8CA0004u, // lha r6, 4(r10)
        0x88EA0006u, // lbz r7, 6(r10)
        0x4E800020u, // blr
    };
    const auto res = RunBuf(ctx, 0x80001200u, code);
    Check(res.status == Gecko::InterpStatus::Returned, "load_store status");
    Check(ctx.gpr[5] == 0xDEADBEEFu, "lwz/stw");
    Check(ctx.gpr[6] == 0xFFFF8001u, "lha sign-extend");
    Check(ctx.gpr[7] == 0x01u, "lbz/stb");
}

void TestFpSingleAndDouble() {
    CpuContext ctx{};
    const double a = 3.141592653589793;
    const double b = 2.718281828459045;
    const double c = -1.5;
    ctx.fpr[1].d = a;
    ctx.fpr[2].d = b;
    ctx.fpr[3].d = c;
    ctx.gpr[10] = 0x80010100u;

    // fadds f4, f1, f2; fmuls f5, f1, f3; fmadds f6, f1, f3, f2;
    // fadd f7, f1, f2; fmadd f8, f1, f3, f2; stfs f6, 0(r10); lfs f9, 0(r10); blr
    const std::vector<uint32_t> code = {
        (59u << 26) | (4u << 21) | (1u << 16) | (2u << 11) | (21u << 1),             // fadds f4, f1, f2
        (59u << 26) | (5u << 21) | (1u << 16) | (3u << 6)  | (25u << 1),             // fmuls f5, f1, f3
        (59u << 26) | (6u << 21) | (1u << 16) | (2u << 11) | (3u << 6) | (29u << 1), // fmadds f6, f1, f3, f2
        (63u << 26) | (7u << 21) | (1u << 16) | (2u << 11) | (21u << 1),             // fadd f7, f1, f2
        (63u << 26) | (8u << 21) | (1u << 16) | (2u << 11) | (3u << 6) | (29u << 1), // fmadd f8, f1, f3, f2
        (52u << 26) | (6u << 21) | (10u << 16) | 0u,                                  // stfs f6, 0(r10)
        (48u << 26) | (9u << 21) | (10u << 16) | 0u,                                  // lfs f9, 0(r10)
        0x4E800020u,
    };
    const auto res = RunBuf(ctx, 0x80001300u, code);
    Check(res.status == Gecko::InterpStatus::Returned, "fp status");
    const double expFadds = static_cast<double>(PpcForceSingleValueInline(a + b));
    const double expFmuls = PpcFmulsInline(a, c);
    const double expFmadds = PpcFmaddsInline(a, c, b);
    const double expFadd = a + b;
    const double expFmadd = PpcFmaddInline(a, c, b);
    Check(ctx.fpr[4].raw == PpcBitCastToU64Inline(expFadds), "fadds bit-exact vs ppc_isa_float");
    Check(ctx.fpr[5].raw == PpcBitCastToU64Inline(expFmuls), "fmuls bit-exact vs ppc_isa_float");
    Check(ctx.fpr[6].raw == PpcBitCastToU64Inline(expFmadds), "fmadds bit-exact vs ppc_isa_float");
    Check(ctx.fpr[7].raw == PpcBitCastToU64Inline(expFadd), "fadd bit-exact");
    Check(ctx.fpr[8].raw == PpcBitCastToU64Inline(expFmadd), "fmadd bit-exact");
    Check(ctx.fpr[9].raw == ctx.fpr[6].raw, "stfs/lfs roundtrip");
}

void TestPairedSingles() {
    CpuContext ctx{};
    ctx.gqr[0] = 0u; // float/float
    ctx.gpr[10] = 0x80010200u;
    const double pa = PpcPackPairedInline(1.5f, -2.25f);
    const double pb = PpcPackPairedInline(4.0f, 3.0f);
    const double pc = PpcPackPairedInline(0.5f, -1.0f);
    ctx.fpr[1].d = pa;
    ctx.fpr[2].d = pb;
    ctx.fpr[3].d = pc;

    // ps_add f4, f1, f2; ps_madd f5, f1, f3, f2; ps_merge01 f6, f1, f2;
    // psq_st f5, 0(r10), 0, 0; psq_l f7, 0(r10), 0, 0; blr
    const std::vector<uint32_t> code = {
        (4u << 26) | (4u << 21) | (1u << 16) | (2u << 11) | (21u << 1),              // ps_add
        (4u << 26) | (5u << 21) | (1u << 16) | (2u << 11) | (3u << 6) | (29u << 1),  // ps_madd
        (4u << 26) | (6u << 21) | (1u << 16) | (2u << 11) | (560u << 1),             // ps_merge01
        (60u << 26) | (5u << 21) | (10u << 16) | 0u,                                  // psq_st
        (56u << 26) | (7u << 21) | (10u << 16) | 0u,                                  // psq_l
        0x4E800020u,
    };
    const auto res = RunBuf(ctx, 0x80001400u, code);
    Check(res.status == Gecko::InterpStatus::Returned, "ps status");
    Check(ctx.fpr[4].raw == PpcBitCastToU64Inline(PPC_PsAddInline(pa, pb)), "ps_add bit-exact");
    Check(ctx.fpr[5].raw == PpcBitCastToU64Inline(PPC_PsMaddInline(pa, pc, pb)), "ps_madd bit-exact");
    Check(ctx.fpr[6].raw == PpcBitCastToU64Inline(PPC_PsMerge01Inline(pa, pb)), "ps_merge01 bit-exact");
    Check(ctx.fpr[7].raw == ctx.fpr[5].raw, "psq_st/psq_l roundtrip");
}

void TestFaultSafety() {
    CpuContext ctx{};
    // Illegal opcode 0x00000000
    auto res1 = RunBuf(ctx, 0x80001500u, {0x00000000u});
    Check(res1.status == Gecko::InterpStatus::UnsupportedInstruction && res1.faultPc == 0x80001500u,
          "unsupported opcode fault");

    // Memory fault: lwz r3, 0(r4) with r4 = 0x70000000
    CpuContext ctx2{};
    ctx2.gpr[4] = 0x70000000u;
    auto res2 = RunBuf(ctx2, 0x80001520u, {0x80640000u, 0x4E800020u});
    Check(res2.status == Gecko::InterpStatus::MemoryFault && res2.faultPc == 0x80001520u,
          "memory fault");
}

} // namespace

int main() {
    TestIntegerAndBranch();
    TestExternalCallAndReturn();
    TestLoadStore();
    TestFpSingleAndDouble();
    TestPairedSingles();
    TestFaultSafety();
    if (g_failures == 0) {
        std::printf("ppc_interpreter_tests: ALL PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "ppc_interpreter_tests: %d FAILED\n", g_failures);
    return 1;
}
