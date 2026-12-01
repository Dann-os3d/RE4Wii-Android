// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// PowerPC Gekko/Broadway interpreter adapted from Dolphin's PowerPC Interpreter
// (Source/Core/Core/PowerPC/Interpreter/, via refs/moderngekko-template /
// RecompCore / Dolphin) to operate directly on CpuContext, Memory::TryRead* /
// Memory::TryWrite*, and runtime/include/isa/ppc_isa_float.h so integer,
// branch, load/store, floating-point, and paired-single semantics match the
// statically translated code.

#include "ppc_interpreter.h"

#include "isa/ppc_isa_cr.h"
#include "isa/ppc_isa_float.h"
#include "isa/ppc_isa_int.h"
#include "memory.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace Gecko {
namespace {

constexpr uint32_t kXerSoBit = 0x80000000u;
constexpr uint32_t kXerOvBit = 0x40000000u;
constexpr uint32_t kXerCaBit = 0x20000000u;

inline bool InRange(uint32_t addr, uint32_t start, uint32_t end) noexcept {
    return start < end && addr >= start && addr < end;
}

inline bool IsLocalPc(uint32_t addr, const InterpRunOptions& opts) noexcept {
    return InRange(addr, opts.localRangeStart, opts.localRangeEnd) ||
           InRange(addr, opts.auxRange1Start, opts.auxRange1End) ||
           InRange(addr, opts.auxRange2Start, opts.auxRange2End);
}

inline int32_t SignExtend16(uint32_t v) noexcept {
    return static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu));
}

inline int32_t SignExtend26(uint32_t v) noexcept {
    const uint32_t s = v & 0x03FFFFFFu;
    return static_cast<int32_t>((s & 0x02000000u) ? (s | 0xFC000000u) : s);
}

inline uint32_t Rotl32(uint32_t v, uint32_t n) noexcept {
    n &= 31u;
    return n == 0u ? v : ((v << n) | (v >> (32u - n)));
}

inline uint32_t MakeMask(uint32_t mb, uint32_t me) noexcept {
    const uint32_t m1 = 0xFFFFFFFFu >> mb;
    const uint32_t m2 = 0xFFFFFFFFu << (31u - me);
    return (mb <= me) ? (m1 & m2) : (m1 | m2);
}

inline void SetCarry(CpuContext& ctx, bool ca) noexcept {
    if (ca) ctx.xer |= kXerCaBit;
    else ctx.xer &= ~kXerCaBit;
}

inline uint32_t GetCarry(const CpuContext& ctx) noexcept {
    return (ctx.xer & kXerCaBit) ? 1u : 0u;
}

inline void SetOverflow(CpuContext& ctx, bool ov) noexcept {
    if (ov) ctx.xer |= (kXerOvBit | kXerSoBit);
    else ctx.xer &= ~kXerOvBit;
}

inline void UpdateCr0(CpuContext& ctx, uint32_t value) noexcept {
    SetCRResident(ctx.cr, ctx.xer, 0, static_cast<int32_t>(value), int32_t{0});
}

inline void UpdateCr1FromFpscr(CpuContext& ctx) noexcept {
    const uint32_t nib = (ctx.fpscr >> 28) & 0xFu;
    ctx.cr = (ctx.cr & 0xF0FFFFFFu) | (nib << 24);
}

inline bool TryRead64(uint32_t addr, uint64_t& out) noexcept {
    uint32_t hi = 0;
    uint32_t lo = 0;
    if (!Memory::TryRead32(addr, hi) || !Memory::TryRead32(addr + 4u, lo)) {
        return false;
    }
    out = (static_cast<uint64_t>(hi) << 32) | lo;
    return true;
}

inline bool TryWrite64(uint32_t addr, uint64_t val) noexcept {
    const uint32_t hi = static_cast<uint32_t>(val >> 32);
    const uint32_t lo = static_cast<uint32_t>(val & 0xFFFFFFFFu);
    return Memory::TryWrite32(addr, hi) && Memory::TryWrite32(addr + 4u, lo);
}

inline uint32_t Swap32(uint32_t v) noexcept {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
}

inline uint16_t Swap16(uint16_t v) noexcept {
    return static_cast<uint16_t>((v << 8) | (v >> 8));
}

// Quantization scale factor 2^(-scale) for Gekko/Broadway psq_l / psq_st.
inline float PsqDequantScale(uint32_t scale) noexcept {
    const int exp = (scale & 0x20u) ? static_cast<int>(scale | ~0x3Fu) : static_cast<int>(scale & 0x1Fu);
    return std::ldexp(1.0f, -exp);
}

inline float PsqQuantScale(uint32_t scale) noexcept {
    const int exp = (scale & 0x20u) ? static_cast<int>(scale | ~0x3Fu) : static_cast<int>(scale & 0x1Fu);
    return std::ldexp(1.0f, exp);
}

inline bool PsqLoadElem(uint32_t addr, uint32_t type, uint32_t scale, float& out, uint32_t& step) noexcept {
    switch (type) {
        case 0: {
            uint32_t bits = 0;
            if (!Memory::TryRead32(addr, bits)) return false;
            out = PpcBitCastToFloatInline(bits);
            step = 4;
            return true;
        }
        case 4: {
            uint8_t v = 0;
            if (!Memory::TryRead8(addr, v)) return false;
            out = static_cast<float>(v) * PsqDequantScale(scale);
            step = 1;
            return true;
        }
        case 5: {
            uint16_t v = 0;
            if (!Memory::TryRead16(addr, v)) return false;
            out = static_cast<float>(v) * PsqDequantScale(scale);
            step = 2;
            return true;
        }
        case 6: {
            uint8_t v = 0;
            if (!Memory::TryRead8(addr, v)) return false;
            out = static_cast<float>(static_cast<int8_t>(v)) * PsqDequantScale(scale);
            step = 1;
            return true;
        }
        case 7: {
            uint16_t v = 0;
            if (!Memory::TryRead16(addr, v)) return false;
            out = static_cast<float>(static_cast<int16_t>(v)) * PsqDequantScale(scale);
            step = 2;
            return true;
        }
        default:
            return false;
    }
}

template <typename IntT>
inline IntT ClampQuant(float v) noexcept {
    constexpr float kMin = static_cast<float>(std::numeric_limits<IntT>::min());
    constexpr float kMax = static_cast<float>(std::numeric_limits<IntT>::max());
    if (std::isnan(v) || v <= kMin) return std::numeric_limits<IntT>::min();
    if (v >= kMax) return std::numeric_limits<IntT>::max();
    return static_cast<IntT>(v);
}

inline bool PsqStoreElem(uint32_t addr, uint32_t type, uint32_t scale, float val, uint32_t& step) noexcept {
    switch (type) {
        case 0: {
            const uint32_t bits = PpcBitCastToU32Inline(val);
            step = 4;
            return Memory::TryWrite32(addr, bits);
        }
        case 4:
            step = 1;
            return Memory::TryWrite8(addr, ClampQuant<uint8_t>(val * PsqQuantScale(scale)));
        case 5:
            step = 2;
            return Memory::TryWrite16(addr, ClampQuant<uint16_t>(val * PsqQuantScale(scale)));
        case 6:
            step = 1;
            return Memory::TryWrite8(addr, static_cast<uint8_t>(ClampQuant<int8_t>(val * PsqQuantScale(scale))));
        case 7:
            step = 2;
            return Memory::TryWrite16(addr, static_cast<uint16_t>(ClampQuant<int16_t>(val * PsqQuantScale(scale))));
        default:
            return false;
    }
}

inline bool ExecPsqLoad(CpuContext& ctx, uint32_t fd, uint32_t ea, uint32_t w, uint32_t gqrIdx) noexcept {
    const uint32_t gqr = ctx.gqr[gqrIdx & 7u];
    const uint32_t ldType = (gqr >> 16) & 0x7u;
    const uint32_t ldScale = (gqr >> 24) & 0x3Fu;
    float ps0 = 0.0f;
    float ps1 = 1.0f;
    uint32_t step = 0;
    if (!PsqLoadElem(ea, ldType, ldScale, ps0, step)) return false;
    if (w == 0u) {
        uint32_t step2 = 0;
        if (!PsqLoadElem(ea + step, ldType, ldScale, ps1, step2)) return false;
    }
    ctx.fpr[fd].d = PpcPackPairedInline(ps0, ps1);
    return true;
}

inline bool ExecPsqStore(CpuContext& ctx, uint32_t fs, uint32_t ea, uint32_t w, uint32_t gqrIdx) noexcept {
    const uint32_t gqr = ctx.gqr[gqrIdx & 7u];
    const uint32_t stType = gqr & 0x7u;
    const uint32_t stScale = (gqr >> 8) & 0x3Fu;
    const float ps0 = PpcGetPs0Inline(ctx.fpr[fs].d);
    const float ps1 = PpcGetPs1Inline(ctx.fpr[fs].d);
    uint32_t step = 0;
    if (!PsqStoreElem(ea, stType, stScale, ps0, step)) return false;
    if (w == 0u) {
        uint32_t step2 = 0;
        if (!PsqStoreElem(ea + step, stType, stScale, ps1, step2)) return false;
    }
    return true;
}

inline bool BranchConditionMet(CpuContext& ctx, uint32_t bo, uint32_t bi) noexcept {
    const bool ctrOk = ((bo & 0x04u) != 0u) ||
                       (([&]() noexcept {
                           ctx.ctr -= 1u;
                           return ((bo & 0x02u) != 0u) ? (ctx.ctr == 0u) : (ctx.ctr != 0u);
                       })());
    const uint32_t crBit = (ctx.cr >> (31u - (bi & 31u))) & 1u;
    const bool condOk = ((bo & 0x10u) != 0u) || (crBit == ((bo >> 3) & 1u));
    return ctrOk && condOk;
}

inline void SetFpCompareCr(CpuContext& ctx, uint32_t crfd, double a, double b) noexcept {
    const uint32_t flags = SetCRFloatField(a, b);
    const int shift = (7 - static_cast<int>(crfd & 7u)) * 4;
    ctx.cr = (ctx.cr & ~(0xFu << shift)) | (flags << shift);
    ctx.fpscr = (ctx.fpscr & ~0x0000F000u) | (flags << 12);
}

inline InterpStatus StepOpcode4(CpuContext& ctx, uint32_t inst) noexcept {
    const uint32_t fd = (inst >> 21) & 31u;
    const uint32_t fa = (inst >> 16) & 31u;
    const uint32_t fb = (inst >> 11) & 31u;
    const uint32_t fc = (inst >> 6) & 31u;
    const uint32_t sub5 = (inst >> 1) & 0x1Fu;
    const uint32_t sub6 = (inst >> 1) & 0x3Fu;
    const uint32_t sub10 = (inst >> 1) & 0x3FFu;
    const bool rc = (inst & 1u) != 0u;

    // Indexed psq loads/stores (sub6 = 6, 7, 38, 39)
    if (sub6 == 6u || sub6 == 7u || sub6 == 38u || sub6 == 39u) {
        const uint32_t w = (inst >> 10) & 1u;
        const uint32_t i = (inst >> 7) & 7u;
        const uint32_t base = (fa == 0u) ? 0u : ctx.gpr[fa];
        const uint32_t ea = base + ctx.gpr[fb];
        const bool isLoad = (sub6 == 6u || sub6 == 38u);
        const bool update = (sub6 == 38u || sub6 == 39u);
        const bool ok = isLoad ? ExecPsqLoad(ctx, fd, ea, w, i) : ExecPsqStore(ctx, fd, ea, w, i);
        if (!ok) return InterpStatus::MemoryFault;
        if (update) ctx.gpr[fa] = ea;
        return InterpStatus::Returned;
    }

    // 5-bit A-form paired-single arithmetic
    switch (sub5) {
        case 10u: // ps_sum0
            ctx.fpr[fd].d = PPC_PsSum0Inline(ctx.fpr[fa].d, ctx.fpr[fb].d, ctx.fpr[fc].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 11u: // ps_sum1
            ctx.fpr[fd].d = PPC_PsSum1Inline(ctx.fpr[fa].d, ctx.fpr[fb].d, ctx.fpr[fc].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 12u: // ps_muls0
            ctx.fpr[fd].d = PPC_PsMuls0Inline(ctx.fpr[fa].d, ctx.fpr[fc].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 13u: // ps_muls1
            ctx.fpr[fd].d = PPC_PsMuls1Inline(ctx.fpr[fa].d, ctx.fpr[fc].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 14u: // ps_madds0
            ctx.fpr[fd].d = PPC_PsMadds0Inline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 15u: // ps_madds1
            ctx.fpr[fd].d = PPC_PsMadds1Inline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 18u: // ps_div
            ctx.fpr[fd].d = PPC_PsDivInline(ctx.fpr[fa].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 20u: // ps_sub
            ctx.fpr[fd].d = PPC_PsSubInline(ctx.fpr[fa].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 21u: // ps_add
            ctx.fpr[fd].d = PPC_PsAddInline(ctx.fpr[fa].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 23u: // ps_sel
            ctx.fpr[fd].d = PPC_PsSelInline(ctx.fpr[fc].d, ctx.fpr[fa].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 24u: { // ps_res
            const float r0 = PpcForceSingleValueInline(
                PpcApproximateReciprocalInline(static_cast<double>(PpcGetPs0Inline(ctx.fpr[fb].d))));
            const float r1 = PpcForceSingleValueInline(
                PpcApproximateReciprocalInline(static_cast<double>(PpcGetPs1Inline(ctx.fpr[fb].d))));
            ctx.fpr[fd].d = PpcPackPairedInline(r0, r1);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        }
        case 25u: // ps_mul
            ctx.fpr[fd].d = PPC_PsMulInline(ctx.fpr[fa].d, ctx.fpr[fc].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 26u: { // ps_rsqrte
            const float r0 = PpcForceSingleValueInline(
                PpcApproximateReciprocalSquareRootInline(static_cast<double>(PpcGetPs0Inline(ctx.fpr[fb].d))));
            const float r1 = PpcForceSingleValueInline(
                PpcApproximateReciprocalSquareRootInline(static_cast<double>(PpcGetPs1Inline(ctx.fpr[fb].d))));
            ctx.fpr[fd].d = PpcPackPairedInline(r0, r1);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        }
        case 28u: // ps_msub
            ctx.fpr[fd].d = PPC_PsMsubInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 29u: // ps_madd
            ctx.fpr[fd].d = PPC_PsMaddInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 30u: // ps_nmsub
            ctx.fpr[fd].d = PPC_PsNmsubInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 31u: // ps_nmadd
            ctx.fpr[fd].d = PPC_PsNmaddInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        default:
            break;
    }

    // 10-bit X-form paired-single ops
    switch (sub10) {
        case 0u: // ps_cmpu0
        case 32u: // ps_cmpo0
            SetFpCompareCr(ctx, (inst >> 23) & 7u,
                           static_cast<double>(PpcGetPs0Inline(ctx.fpr[fa].d)),
                           static_cast<double>(PpcGetPs0Inline(ctx.fpr[fb].d)));
            return InterpStatus::Returned;
        case 64u: // ps_cmpu1
        case 96u: // ps_cmpo1
            SetFpCompareCr(ctx, (inst >> 23) & 7u,
                           static_cast<double>(PpcGetPs1Inline(ctx.fpr[fa].d)),
                           static_cast<double>(PpcGetPs1Inline(ctx.fpr[fb].d)));
            return InterpStatus::Returned;
        case 40u: // ps_neg
            ctx.fpr[fd].d = PPC_PsNegInline(ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 72u: // ps_mr
            ctx.fpr[fd].raw = ctx.fpr[fb].raw;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 136u: // ps_nabs
            ctx.fpr[fd].d = PPC_PsNegInline(PPC_PsAbsInline(ctx.fpr[fb].d));
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 264u: // ps_abs
            ctx.fpr[fd].d = PPC_PsAbsInline(ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 528u: // ps_merge00
            ctx.fpr[fd].d = PPC_PsMerge00Inline(ctx.fpr[fa].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 560u: // ps_merge01
            ctx.fpr[fd].d = PPC_PsMerge01Inline(ctx.fpr[fa].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 592u: // ps_merge10
            ctx.fpr[fd].d = PPC_PsMerge10Inline(ctx.fpr[fa].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 624u: // ps_merge11
            ctx.fpr[fd].d = PPC_PsMerge11Inline(ctx.fpr[fa].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 1014u: { // dcbz_l
            const uint32_t ea = (((fa == 0u) ? 0u : ctx.gpr[fa]) + ctx.gpr[fb]) & ~31u;
            for (uint32_t o = 0; o < 32u; o += 4u) {
                if (!Memory::TryWrite32(ea + o, 0u)) return InterpStatus::MemoryFault;
            }
            return InterpStatus::Returned;
        }
        default:
            return InterpStatus::UnsupportedInstruction;
    }
}

inline InterpStatus StepOpcode31(CpuContext& ctx, uint32_t inst) noexcept {
    const uint32_t rd = (inst >> 21) & 31u;
    const uint32_t ra = (inst >> 16) & 31u;
    const uint32_t rb = (inst >> 11) & 31u;
    const uint32_t sub10 = (inst >> 1) & 0x3FFu;
    const bool rc = (inst & 1u) != 0u;
    const bool oe = (inst & 0x400u) != 0u;
    const uint32_t sub9 = sub10 & 0x1FFu;

    const auto eaIndexed = [&]() noexcept -> uint32_t {
        return ((ra == 0u) ? 0u : ctx.gpr[ra]) + ctx.gpr[rb];
    };

    switch (sub10) {
        case 0u: // cmp
            SetCRResident(ctx.cr, ctx.xer, (inst >> 23) & 7u,
                          static_cast<int32_t>(ctx.gpr[ra]), static_cast<int32_t>(ctx.gpr[rb]));
            return InterpStatus::Returned;
        case 32u: // cmpl
            SetCRResident(ctx.cr, ctx.xer, (inst >> 23) & 7u, ctx.gpr[ra], ctx.gpr[rb]);
            return InterpStatus::Returned;
        case 19u: // mfcr
            ctx.gpr[rd] = ctx.cr;
            return InterpStatus::Returned;
        case 144u: { // mtcrf
            const uint32_t crm = (inst >> 12) & 0xFFu;
            uint32_t mask = 0u;
            for (int f = 0; f < 8; ++f) {
                if (crm & (0x80u >> f)) mask |= (0xFu << ((7 - f) * 4));
            }
            ctx.cr = (ctx.cr & ~mask) | (ctx.gpr[rd] & mask);
            return InterpStatus::Returned;
        }
        case 512u: { // mcrxr
            const uint32_t crfd = (inst >> 23) & 7u;
            const uint32_t nib = (ctx.xer >> 28) & 0xFu;
            const int shift = (7 - static_cast<int>(crfd)) * 4;
            ctx.cr = (ctx.cr & ~(0xFu << shift)) | (nib << shift);
            ctx.xer &= 0x0FFFFFFFu;
            return InterpStatus::Returned;
        }
        case 83u: // mfmsr
            ctx.gpr[rd] = ctx.msr;
            return InterpStatus::Returned;
        case 146u: // mtmsr
            ctx.msr = ctx.gpr[rd];
            return InterpStatus::Returned;
        case 339u: { // mfspr
            const uint32_t spr = ((inst >> 16) & 0x1Fu) | (((inst >> 11) & 0x1Fu) << 5);
            if (spr == 1u) ctx.gpr[rd] = ctx.xer;
            else if (spr == 8u) ctx.gpr[rd] = ctx.lr;
            else if (spr == 9u) ctx.gpr[rd] = ctx.ctr;
            else if (spr == 26u) ctx.gpr[rd] = ctx.srr0;
            else if (spr == 27u) ctx.gpr[rd] = ctx.srr1;
            else if (spr >= 912u && spr <= 919u) ctx.gpr[rd] = ctx.gqr[spr - 912u];
            else if (spr == 920u) ctx.gpr[rd] = ctx.hid2;
            else if (spr == 1008u) ctx.gpr[rd] = ctx.hid0;
            else if (spr == 1009u) ctx.gpr[rd] = ctx.hid1;
            else if (spr == 268u) ctx.gpr[rd] = PPC_Mftb();
            else if (spr == 269u) ctx.gpr[rd] = PPC_Mftbu();
            else ctx.gpr[rd] = PPC_ReadSpr(spr);
            return InterpStatus::Returned;
        }
        case 467u: { // mtspr
            const uint32_t spr = ((inst >> 16) & 0x1Fu) | (((inst >> 11) & 0x1Fu) << 5);
            const uint32_t v = ctx.gpr[rd];
            if (spr == 1u) ctx.xer = v;
            else if (spr == 8u) ctx.lr = v;
            else if (spr == 9u) ctx.ctr = v;
            else if (spr == 26u) ctx.srr0 = v;
            else if (spr == 27u) ctx.srr1 = v;
            else if (spr >= 912u && spr <= 919u) ctx.gqr[spr - 912u] = v;
            else if (spr == 920u) ctx.hid2 = v;
            else if (spr == 1008u) ctx.hid0 = v;
            else if (spr == 1009u) ctx.hid1 = v;
            else PPC_WriteSpr(spr, v);
            return InterpStatus::Returned;
        }
        case 371u: { // mftb
            const uint32_t tbr = ((inst >> 16) & 0x1Fu) | (((inst >> 11) & 0x1Fu) << 5);
            ctx.gpr[rd] = (tbr == 269u) ? PPC_Mftbu() : PPC_Mftb();
            return InterpStatus::Returned;
        }
        case 11u: { // mulhwu
            const uint64_t prod = static_cast<uint64_t>(ctx.gpr[ra]) * static_cast<uint64_t>(ctx.gpr[rb]);
            ctx.gpr[rd] = static_cast<uint32_t>(prod >> 32);
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 75u: { // mulhw
            const int64_t prod = static_cast<int64_t>(static_cast<int32_t>(ctx.gpr[ra])) *
                                 static_cast<int64_t>(static_cast<int32_t>(ctx.gpr[rb]));
            ctx.gpr[rd] = static_cast<uint32_t>(static_cast<uint64_t>(prod) >> 32);
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 24u: // slw
            ctx.gpr[ra] = PPC_Slw(ctx.gpr[rd], ctx.gpr[rb]);
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 26u: // cntlzw
            ctx.gpr[ra] = PPC_CntlzwInline(ctx.gpr[rd]);
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 28u: // and
            ctx.gpr[ra] = ctx.gpr[rd] & ctx.gpr[rb];
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 60u: // andc
            ctx.gpr[ra] = ctx.gpr[rd] & ~ctx.gpr[rb];
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 124u: // nor
            ctx.gpr[ra] = ~(ctx.gpr[rd] | ctx.gpr[rb]);
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 284u: // eqv
            ctx.gpr[ra] = ~(ctx.gpr[rd] ^ ctx.gpr[rb]);
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 316u: // xor
            ctx.gpr[ra] = ctx.gpr[rd] ^ ctx.gpr[rb];
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 412u: // orc
            ctx.gpr[ra] = ctx.gpr[rd] | ~ctx.gpr[rb];
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 444u: // or
            ctx.gpr[ra] = ctx.gpr[rd] | ctx.gpr[rb];
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 476u: // nand
            ctx.gpr[ra] = ~(ctx.gpr[rd] & ctx.gpr[rb]);
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 536u: // srw
            ctx.gpr[ra] = PPC_Srw(ctx.gpr[rd], ctx.gpr[rb]);
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 792u: { // sraw
            const uint32_t s = ctx.gpr[rd];
            const uint32_t sh = ctx.gpr[rb];
            const uint32_t r = PPC_Sraw(s, sh);
            const bool neg = (s & 0x80000000u) != 0u;
            bool ca = false;
            if (neg) {
                if ((sh & 0x20u) != 0u) ca = (s != 0u);
                else if ((sh & 0x1Fu) != 0u) ca = (s & ((1u << (sh & 0x1Fu)) - 1u)) != 0u;
            }
            SetCarry(ctx, ca);
            ctx.gpr[ra] = r;
            if (rc) UpdateCr0(ctx, r);
            return InterpStatus::Returned;
        }
        case 824u: { // srawi
            const uint32_t s = ctx.gpr[rd];
            const uint32_t sh = rb;
            const uint32_t r = static_cast<uint32_t>(static_cast<int32_t>(s) >> sh);
            const bool neg = (s & 0x80000000u) != 0u;
            const bool ca = neg && (sh != 0u) && ((s & ((1u << sh) - 1u)) != 0u);
            SetCarry(ctx, ca);
            ctx.gpr[ra] = r;
            if (rc) UpdateCr0(ctx, r);
            return InterpStatus::Returned;
        }
        case 922u: // extsh
            ctx.gpr[ra] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(ctx.gpr[rd] & 0xFFFFu)));
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 954u: // extsb
            ctx.gpr[ra] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(ctx.gpr[rd] & 0xFFu)));
            if (rc) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        // Indexed loads & stores
        case 20u: // lwarx
        case 23u: { // lwzx
            uint32_t v = 0;
            if (!Memory::TryRead32(eaIndexed(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            return InterpStatus::Returned;
        }
        case 55u: { // lwzux
            const uint32_t ea = eaIndexed();
            uint32_t v = 0;
            if (!Memory::TryRead32(ea, v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 87u: { // lbzx
            uint8_t v = 0;
            if (!Memory::TryRead8(eaIndexed(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            return InterpStatus::Returned;
        }
        case 119u: { // lbzux
            const uint32_t ea = eaIndexed();
            uint8_t v = 0;
            if (!Memory::TryRead8(ea, v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 150u: { // stwcx.
            if (!Memory::TryWrite32(eaIndexed(), ctx.gpr[rd])) return InterpStatus::MemoryFault;
            const uint32_t so = (ctx.xer >> 31) & 1u;
            ctx.cr = (ctx.cr & 0x0FFFFFFFu) | ((0x2u | so) << 28);
            return InterpStatus::Returned;
        }
        case 151u: // stwx
            return Memory::TryWrite32(eaIndexed(), ctx.gpr[rd]) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 183u: { // stwux
            const uint32_t ea = eaIndexed();
            if (!Memory::TryWrite32(ea, ctx.gpr[rd])) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 215u: // stbx
            return Memory::TryWrite8(eaIndexed(), static_cast<uint8_t>(ctx.gpr[rd])) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 247u: { // stbux
            const uint32_t ea = eaIndexed();
            if (!Memory::TryWrite8(ea, static_cast<uint8_t>(ctx.gpr[rd]))) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 279u: { // lhzx
            uint16_t v = 0;
            if (!Memory::TryRead16(eaIndexed(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            return InterpStatus::Returned;
        }
        case 311u: { // lhzux
            const uint32_t ea = eaIndexed();
            uint16_t v = 0;
            if (!Memory::TryRead16(ea, v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 343u: { // lhax
            uint16_t v = 0;
            if (!Memory::TryRead16(eaIndexed(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v)));
            return InterpStatus::Returned;
        }
        case 375u: { // lhaux
            const uint32_t ea = eaIndexed();
            uint16_t v = 0;
            if (!Memory::TryRead16(ea, v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v)));
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 407u: // sthx
            return Memory::TryWrite16(eaIndexed(), static_cast<uint16_t>(ctx.gpr[rd])) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 439u: { // sthux
            const uint32_t ea = eaIndexed();
            if (!Memory::TryWrite16(ea, static_cast<uint16_t>(ctx.gpr[rd]))) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 534u: { // lwbrx
            uint32_t v = 0;
            if (!Memory::TryRead32(eaIndexed(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = Swap32(v);
            return InterpStatus::Returned;
        }
        case 662u: // stwbrx
            return Memory::TryWrite32(eaIndexed(), Swap32(ctx.gpr[rd])) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 790u: { // lhbrx
            uint16_t v = 0;
            if (!Memory::TryRead16(eaIndexed(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = Swap16(v);
            return InterpStatus::Returned;
        }
        case 918u: // sthbrx
            return Memory::TryWrite16(eaIndexed(), Swap16(static_cast<uint16_t>(ctx.gpr[rd]))) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 535u: { // lfsx
            uint32_t bits = 0;
            if (!Memory::TryRead32(eaIndexed(), bits)) return InterpStatus::MemoryFault;
            ctx.fpr[rd].d = static_cast<double>(PpcBitCastToFloatInline(bits));
            return InterpStatus::Returned;
        }
        case 567u: { // lfsux
            const uint32_t ea = eaIndexed();
            uint32_t bits = 0;
            if (!Memory::TryRead32(ea, bits)) return InterpStatus::MemoryFault;
            ctx.fpr[rd].d = static_cast<double>(PpcBitCastToFloatInline(bits));
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 599u: { // lfdx
            uint64_t raw = 0;
            if (!TryRead64(eaIndexed(), raw)) return InterpStatus::MemoryFault;
            ctx.fpr[rd].raw = raw;
            return InterpStatus::Returned;
        }
        case 631u: { // lfdux
            const uint32_t ea = eaIndexed();
            uint64_t raw = 0;
            if (!TryRead64(ea, raw)) return InterpStatus::MemoryFault;
            ctx.fpr[rd].raw = raw;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 663u: { // stfsx
            const uint32_t bits = PpcConvertToSingleFTZInline(ctx.fpr[rd].raw);
            return Memory::TryWrite32(eaIndexed(), bits) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        }
        case 695u: { // stfsux
            const uint32_t ea = eaIndexed();
            const uint32_t bits = PpcConvertToSingleFTZInline(ctx.fpr[rd].raw);
            if (!Memory::TryWrite32(ea, bits)) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 727u: // stfdx
            return TryWrite64(eaIndexed(), ctx.fpr[rd].raw) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 759u: { // stfdux
            const uint32_t ea = eaIndexed();
            if (!TryWrite64(ea, ctx.fpr[rd].raw)) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 983u: // stfiwx
            return Memory::TryWrite32(eaIndexed(), static_cast<uint32_t>(ctx.fpr[rd].raw)) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        // Cache / sync instructions
        case 54u:  // dcbst
        case 86u:  // dcbf
        case 246u: // dcbtst
        case 278u: // dcbt
        case 470u: // dcbi
        case 598u: // sync
        case 854u: // eieio
        case 982u: // icbi
            return InterpStatus::Returned;
        case 1014u: { // dcbz
            const uint32_t ea = eaIndexed() & ~31u;
            for (uint32_t o = 0; o < 32u; o += 4u) {
                if (!Memory::TryWrite32(ea + o, 0u)) return InterpStatus::MemoryFault;
            }
            return InterpStatus::Returned;
        }
        default:
            break;
    }

    // XO-form arithmetic (9-bit subopcode, optional OE)
    switch (sub9) {
        case 8u: { // subfc
            const uint32_t a = ctx.gpr[ra];
            const uint32_t b = ctx.gpr[rb];
            const uint64_t sum = static_cast<uint64_t>(~a) + static_cast<uint64_t>(b) + 1ull;
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (oe) {
                const int64_t sdiff = static_cast<int64_t>(static_cast<int32_t>(b)) -
                                      static_cast<int64_t>(static_cast<int32_t>(a));
                SetOverflow(ctx, sdiff < INT32_MIN || sdiff > INT32_MAX);
            }
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 10u: { // addc
            const uint32_t a = ctx.gpr[ra];
            const uint32_t b = ctx.gpr[rb];
            const uint64_t sum = static_cast<uint64_t>(a) + static_cast<uint64_t>(b);
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (oe) {
                const int64_t ssum = static_cast<int64_t>(static_cast<int32_t>(a)) +
                                     static_cast<int64_t>(static_cast<int32_t>(b));
                SetOverflow(ctx, ssum < INT32_MIN || ssum > INT32_MAX);
            }
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 40u: { // subf
            const uint32_t a = ctx.gpr[ra];
            const uint32_t b = ctx.gpr[rb];
            ctx.gpr[rd] = b - a;
            if (oe) {
                const int64_t sdiff = static_cast<int64_t>(static_cast<int32_t>(b)) -
                                      static_cast<int64_t>(static_cast<int32_t>(a));
                SetOverflow(ctx, sdiff < INT32_MIN || sdiff > INT32_MAX);
            }
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 104u: { // neg
            const uint32_t a = ctx.gpr[ra];
            ctx.gpr[rd] = static_cast<uint32_t>(-static_cast<int32_t>(a));
            if (oe) SetOverflow(ctx, a == 0x80000000u);
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 136u: { // subfe
            const uint32_t a = ctx.gpr[ra];
            const uint32_t b = ctx.gpr[rb];
            const uint32_t ca = GetCarry(ctx);
            const uint64_t sum = static_cast<uint64_t>(~a) + static_cast<uint64_t>(b) + ca;
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (oe) {
                const int64_t s = static_cast<int64_t>(static_cast<int32_t>(~a)) +
                                  static_cast<int64_t>(static_cast<int32_t>(b)) + ca;
                SetOverflow(ctx, s < INT32_MIN || s > INT32_MAX);
            }
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 138u: { // adde
            const uint32_t a = ctx.gpr[ra];
            const uint32_t b = ctx.gpr[rb];
            const uint32_t ca = GetCarry(ctx);
            const uint64_t sum = static_cast<uint64_t>(a) + static_cast<uint64_t>(b) + ca;
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (oe) {
                const int64_t s = static_cast<int64_t>(static_cast<int32_t>(a)) +
                                  static_cast<int64_t>(static_cast<int32_t>(b)) + ca;
                SetOverflow(ctx, s < INT32_MIN || s > INT32_MAX);
            }
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 200u: { // subfze
            const uint32_t a = ctx.gpr[ra];
            const uint32_t ca = GetCarry(ctx);
            const uint64_t sum = static_cast<uint64_t>(~a) + ca;
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (oe) SetOverflow(ctx, (~a == 0x7FFFFFFFu && ca != 0u));
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 202u: { // addze
            const uint32_t a = ctx.gpr[ra];
            const uint32_t ca = GetCarry(ctx);
            const uint64_t sum = static_cast<uint64_t>(a) + ca;
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (oe) SetOverflow(ctx, (a == 0x7FFFFFFFu && ca != 0u));
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 232u: { // subfme
            const uint32_t a = ctx.gpr[ra];
            const uint32_t ca = GetCarry(ctx);
            const uint64_t sum = static_cast<uint64_t>(~a) + 0xFFFFFFFFull + ca;
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (oe) SetOverflow(ctx, (~a == 0x80000000u && ca == 0u));
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 234u: { // addme
            const uint32_t a = ctx.gpr[ra];
            const uint32_t ca = GetCarry(ctx);
            const uint64_t sum = static_cast<uint64_t>(a) + 0xFFFFFFFFull + ca;
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (oe) SetOverflow(ctx, (a == 0x80000000u && ca == 0u));
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 235u: { // mullw
            const int64_t prod = static_cast<int64_t>(static_cast<int32_t>(ctx.gpr[ra])) *
                                 static_cast<int64_t>(static_cast<int32_t>(ctx.gpr[rb]));
            ctx.gpr[rd] = static_cast<uint32_t>(prod);
            if (oe) SetOverflow(ctx, prod < INT32_MIN || prod > INT32_MAX);
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 266u: { // add
            const uint32_t a = ctx.gpr[ra];
            const uint32_t b = ctx.gpr[rb];
            ctx.gpr[rd] = a + b;
            if (oe) {
                const int64_t ssum = static_cast<int64_t>(static_cast<int32_t>(a)) +
                                     static_cast<int64_t>(static_cast<int32_t>(b));
                SetOverflow(ctx, ssum < INT32_MIN || ssum > INT32_MAX);
            }
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 459u: { // divwu
            const uint32_t a = ctx.gpr[ra];
            const uint32_t b = ctx.gpr[rb];
            ctx.gpr[rd] = PPC_Divwu(a, b);
            if (oe) SetOverflow(ctx, b == 0u);
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 491u: { // divw
            const int32_t a = static_cast<int32_t>(ctx.gpr[ra]);
            const int32_t b = static_cast<int32_t>(ctx.gpr[rb]);
            if (b == 0 || (a == INT32_MIN && b == -1)) {
                ctx.gpr[rd] = (a < 0 && b == 0) ? 0xFFFFFFFFu : 0u;
                if (oe) SetOverflow(ctx, true);
            } else {
                ctx.gpr[rd] = static_cast<uint32_t>(a / b);
                if (oe) SetOverflow(ctx, false);
            }
            if (rc) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        default:
            return InterpStatus::UnsupportedInstruction;
    }
}

inline InterpStatus StepOpcode59(CpuContext& ctx, uint32_t inst) noexcept {
    const uint32_t fd = (inst >> 21) & 31u;
    const uint32_t fa = (inst >> 16) & 31u;
    const uint32_t fb = (inst >> 11) & 31u;
    const uint32_t fc = (inst >> 6) & 31u;
    const uint32_t sub5 = (inst >> 1) & 0x1Fu;
    const bool rc = (inst & 1u) != 0u;

    switch (sub5) {
        case 18u: { // fdivs
            const float res = PpcForceSingleValueInline(ctx.fpr[fa].d / ctx.fpr[fb].d);
            ctx.fpr[fd].d = static_cast<double>(res);
            break;
        }
        case 20u: { // fsubs
            const float res = PpcForceSingleValueInline(ctx.fpr[fa].d - ctx.fpr[fb].d);
            ctx.fpr[fd].d = static_cast<double>(res);
            break;
        }
        case 21u: { // fadds
            const float res = PpcForceSingleValueInline(ctx.fpr[fa].d + ctx.fpr[fb].d);
            ctx.fpr[fd].d = static_cast<double>(res);
            break;
        }
        case 24u: { // fres
            const float res = PpcForceSingleValueInline(PpcApproximateReciprocalInline(ctx.fpr[fb].d));
            ctx.fpr[fd].d = static_cast<double>(res);
            break;
        }
        case 25u: // fmuls
            ctx.fpr[fd].d = PpcFmulsInline(ctx.fpr[fa].d, ctx.fpr[fc].d);
            break;
        case 28u: // fmsubs
            ctx.fpr[fd].d = PpcFmsubsInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            break;
        case 29u: // fmadds
            ctx.fpr[fd].d = PpcFmaddsInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            break;
        case 30u: // fnmsubs
            ctx.fpr[fd].d = PpcFnmsubsInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            break;
        case 31u: // fnmadds
            ctx.fpr[fd].d = PpcFnmaddsInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            break;
        default:
            return InterpStatus::UnsupportedInstruction;
    }
    if (rc) UpdateCr1FromFpscr(ctx);
    return InterpStatus::Returned;
}

inline InterpStatus StepOpcode63(CpuContext& ctx, uint32_t inst) noexcept {
    const uint32_t fd = (inst >> 21) & 31u;
    const uint32_t fa = (inst >> 16) & 31u;
    const uint32_t fb = (inst >> 11) & 31u;
    const uint32_t fc = (inst >> 6) & 31u;
    const uint32_t sub5 = (inst >> 1) & 0x1Fu;
    const uint32_t sub10 = (inst >> 1) & 0x3FFu;
    const bool rc = (inst & 1u) != 0u;

    switch (sub5) {
        case 18u: // fdiv
            ctx.fpr[fd].d = ctx.fpr[fa].d / ctx.fpr[fb].d;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 20u: // fsub
            ctx.fpr[fd].d = ctx.fpr[fa].d - ctx.fpr[fb].d;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 21u: // fadd
            ctx.fpr[fd].d = ctx.fpr[fa].d + ctx.fpr[fb].d;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 23u: // fsel
            ctx.fpr[fd].d = (ctx.fpr[fa].d >= 0.0) ? ctx.fpr[fc].d : ctx.fpr[fb].d;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 25u: // fmul
            ctx.fpr[fd].d = ctx.fpr[fa].d * ctx.fpr[fc].d;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 26u: // frsqrte
            ctx.fpr[fd].d = PpcApproximateReciprocalSquareRootInline(ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 28u: // fmsub
            ctx.fpr[fd].d = PpcFmsubInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 29u: // fmadd
            ctx.fpr[fd].d = PpcFmaddInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 30u: // fnmsub
            ctx.fpr[fd].d = PpcFnmsubInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 31u: // fnmadd
            ctx.fpr[fd].d = PpcFnmaddInline(ctx.fpr[fa].d, ctx.fpr[fc].d, ctx.fpr[fb].d);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        default:
            break;
    }

    switch (sub10) {
        case 0u:  // fcmpu
        case 32u: // fcmpo
            SetFpCompareCr(ctx, (inst >> 23) & 7u, ctx.fpr[fa].d, ctx.fpr[fb].d);
            return InterpStatus::Returned;
        case 12u: // frsp
            ctx.fpr[fd].d = static_cast<double>(PpcForceSingleValueInline(ctx.fpr[fb].d));
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 14u: // fctiw
            ctx.fpr[fd].d = PpcPackIntegerWordInline(PpcClampIntegerWordInline(std::nearbyint(ctx.fpr[fb].d)));
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 15u: // fctiwz
            ctx.fpr[fd].d = PpcPackIntegerWordInline(PpcClampIntegerWordInline(std::trunc(ctx.fpr[fb].d)));
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 40u: // fneg
            ctx.fpr[fd].raw = ctx.fpr[fb].raw ^ 0x8000000000000000ull;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 72u: // fmr
            ctx.fpr[fd].raw = ctx.fpr[fb].raw;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 136u: // fnabs
            ctx.fpr[fd].raw = ctx.fpr[fb].raw | 0x8000000000000000ull;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 264u: // fabs
            ctx.fpr[fd].raw = ctx.fpr[fb].raw & 0x7FFFFFFFFFFFFFFFull;
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 64u: { // mcrfs
            const uint32_t crfd = (inst >> 23) & 7u;
            const uint32_t crfs = (inst >> 18) & 7u;
            const uint32_t nib = (ctx.fpscr >> ((7 - crfs) * 4)) & 0xFu;
            const int shift = (7 - static_cast<int>(crfd)) * 4;
            ctx.cr = (ctx.cr & ~(0xFu << shift)) | (nib << shift);
            return InterpStatus::Returned;
        }
        case 583u: // mffs
            ctx.fpr[fd].raw = 0xFFF8000000000000ull | static_cast<uint64_t>(ctx.fpscr);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        case 38u: { // mtfsb1
            const uint32_t bit = 31u - ((inst >> 21) & 31u);
            ctx.fpscr |= (1u << bit);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        }
        case 70u: { // mtfsb0
            const uint32_t bit = 31u - ((inst >> 21) & 31u);
            ctx.fpscr &= ~(1u << bit);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        }
        case 134u: { // mtfsfi
            const uint32_t crfd = (inst >> 23) & 7u;
            const uint32_t imm = (inst >> 12) & 0xFu;
            const int shift = (7 - static_cast<int>(crfd)) * 4;
            ctx.fpscr = (ctx.fpscr & ~(0xFu << shift)) | (imm << shift);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        }
        case 711u: { // mtfsf
            const uint32_t fm = (inst >> 17) & 0xFFu;
            const uint32_t src = static_cast<uint32_t>(ctx.fpr[fb].raw);
            uint32_t mask = 0u;
            for (int f = 0; f < 8; ++f) {
                if (fm & (0x80u >> f)) mask |= (0xFu << ((7 - f) * 4));
            }
            ctx.fpscr = (ctx.fpscr & ~mask) | (src & mask);
            if (rc) UpdateCr1FromFpscr(ctx);
            return InterpStatus::Returned;
        }
        default:
            return InterpStatus::UnsupportedInstruction;
    }
}

} // namespace

InterpStatus StepInstruction(CpuContext& ctx,
                             const InterpRunOptions& opts,
                             bool& outReturned,
                             uint32_t& outOpcode) noexcept {
    outReturned = false;
    outOpcode = 0u;

    const uint32_t pc = ctx.pc;
    uint32_t inst = 0u;
    if (!Memory::TryRead32(pc, inst)) {
        return InterpStatus::MemoryFault;
    }
    outOpcode = inst;
    const uint32_t nextPc = pc + 4u;
    ctx.pc = nextPc;

    const uint32_t op = inst >> 26;
    const uint32_t rd = (inst >> 21) & 31u;
    const uint32_t ra = (inst >> 16) & 31u;
    const uint32_t simm = static_cast<uint32_t>(SignExtend16(inst));
    const uint32_t uimm = inst & 0xFFFFu;

    const auto eaDForm = [&]() noexcept -> uint32_t {
        return ((ra == 0u) ? 0u : ctx.gpr[ra]) + simm;
    };

    switch (op) {
        case 4u:
            return StepOpcode4(ctx, inst);
        case 7u: // mulli
            ctx.gpr[rd] = static_cast<uint32_t>(
                static_cast<int32_t>(ctx.gpr[ra]) * SignExtend16(inst));
            return InterpStatus::Returned;
        case 8u: { // subfic
            const uint32_t a = ctx.gpr[ra];
            const uint64_t sum = static_cast<uint64_t>(~a) + static_cast<uint64_t>(simm) + 1ull;
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            return InterpStatus::Returned;
        }
        case 10u: // cmpli
            SetCRResident(ctx.cr, ctx.xer, (inst >> 23) & 7u, ctx.gpr[ra], uimm);
            return InterpStatus::Returned;
        case 11u: // cmpi
            SetCRResident(ctx.cr, ctx.xer, (inst >> 23) & 7u,
                          static_cast<int32_t>(ctx.gpr[ra]), SignExtend16(inst));
            return InterpStatus::Returned;
        case 12u: // addic
        case 13u: { // addic.
            const uint32_t a = ctx.gpr[ra];
            const uint64_t sum = static_cast<uint64_t>(a) + static_cast<uint64_t>(simm);
            ctx.gpr[rd] = static_cast<uint32_t>(sum);
            SetCarry(ctx, (sum >> 32) != 0ull);
            if (op == 13u) UpdateCr0(ctx, ctx.gpr[rd]);
            return InterpStatus::Returned;
        }
        case 14u: // addi / li
            ctx.gpr[rd] = ((ra == 0u) ? 0u : ctx.gpr[ra]) + simm;
            return InterpStatus::Returned;
        case 15u: // addis / lis
            ctx.gpr[rd] = ((ra == 0u) ? 0u : ctx.gpr[ra]) + (uimm << 16);
            return InterpStatus::Returned;
        case 16u: { // bc / bca / bcl / bcla
            const uint32_t bo = (inst >> 21) & 31u;
            const uint32_t bi = (inst >> 16) & 31u;
            const bool aa = (inst & 2u) != 0u;
            const bool lk = (inst & 1u) != 0u;
            if (BranchConditionMet(ctx, bo, bi)) {
                const uint32_t bd = static_cast<uint32_t>(SignExtend16(inst & 0xFFFCu));
                const uint32_t target = aa ? bd : (pc + bd);
                if (lk) ctx.lr = nextPc;
                if (opts.externalCall != nullptr && !IsLocalPc(target, opts)) {
                    opts.externalCall(target, &ctx, !lk);
                    if (!lk) {
                        outReturned = true;
                    } else {
                        ctx.pc = nextPc;
                    }
                    return InterpStatus::Returned;
                }
                ctx.pc = target;
            }
            return InterpStatus::Returned;
        }
        case 18u: { // b / ba / bl / bla
            const bool aa = (inst & 2u) != 0u;
            const bool lk = (inst & 1u) != 0u;
            const uint32_t li = static_cast<uint32_t>(SignExtend26(inst & 0x03FFFFFCu));
            const uint32_t target = aa ? li : (pc + li);
            if (lk) ctx.lr = nextPc;
            if (opts.externalCall != nullptr && !IsLocalPc(target, opts)) {
                opts.externalCall(target, &ctx, !lk);
                if (!lk) {
                    outReturned = true;
                } else {
                    ctx.pc = nextPc;
                }
                return InterpStatus::Returned;
            }
            ctx.pc = target;
            return InterpStatus::Returned;
        }
        case 19u: { // CR logical, bclr, bcctr, mcrf, isync
            const uint32_t sub10 = (inst >> 1) & 0x3FFu;
            const bool lk = (inst & 1u) != 0u;
            switch (sub10) {
                case 0u: // mcrf
                    ctx.cr = PpcMcrfResident(ctx.cr, (inst >> 23) & 7u, (inst >> 18) & 7u);
                    return InterpStatus::Returned;
                case 16u: { // bclr / bclrl
                    const uint32_t bo = (inst >> 21) & 31u;
                    const uint32_t bi = (inst >> 16) & 31u;
                    if (BranchConditionMet(ctx, bo, bi)) {
                        const uint32_t target = ctx.lr & ~3u;
                        if (lk) ctx.lr = nextPc;
                        if (!lk && target == opts.returnLr) {
                            ctx.pc = target;
                            outReturned = true;
                            return InterpStatus::Returned;
                        }
                        if (opts.externalCall != nullptr && !IsLocalPc(target, opts)) {
                            opts.externalCall(target, &ctx, !lk);
                            if (!lk) outReturned = true;
                            else ctx.pc = nextPc;
                            return InterpStatus::Returned;
                        }
                        ctx.pc = target;
                    }
                    return InterpStatus::Returned;
                }
                case 528u: { // bcctr / bcctrl
                    const uint32_t bo = (inst >> 21) & 31u;
                    const uint32_t bi = (inst >> 16) & 31u;
                    const uint32_t crBit = (ctx.cr >> (31u - (bi & 31u))) & 1u;
                    const bool condOk = ((bo & 0x10u) != 0u) || (crBit == ((bo >> 3) & 1u));
                    if (condOk) {
                        const uint32_t target = ctx.ctr & ~3u;
                        if (lk) ctx.lr = nextPc;
                        if (opts.externalCall != nullptr && !IsLocalPc(target, opts)) {
                            opts.externalCall(target, &ctx, !lk);
                            if (!lk) outReturned = true;
                            else ctx.pc = nextPc;
                            return InterpStatus::Returned;
                        }
                        ctx.pc = target;
                    }
                    return InterpStatus::Returned;
                }
                case 150u: // isync
                    return InterpStatus::Returned;
                case 33u:  ctx.cr = PpcCrLogicalResident(ctx.cr, 0u, (inst >> 21) & 31u, (inst >> 16) & 31u, (inst >> 11) & 31u); return InterpStatus::Returned; // crnor
                case 129u: ctx.cr = PpcCrLogicalResident(ctx.cr, 1u, (inst >> 21) & 31u, (inst >> 16) & 31u, (inst >> 11) & 31u); return InterpStatus::Returned; // crandc
                case 193u: ctx.cr = PpcCrLogicalResident(ctx.cr, 2u, (inst >> 21) & 31u, (inst >> 16) & 31u, (inst >> 11) & 31u); return InterpStatus::Returned; // crxor
                case 225u: ctx.cr = PpcCrLogicalResident(ctx.cr, 3u, (inst >> 21) & 31u, (inst >> 16) & 31u, (inst >> 11) & 31u); return InterpStatus::Returned; // crnand
                case 257u: ctx.cr = PpcCrLogicalResident(ctx.cr, 4u, (inst >> 21) & 31u, (inst >> 16) & 31u, (inst >> 11) & 31u); return InterpStatus::Returned; // crand
                case 289u: ctx.cr = PpcCrLogicalResident(ctx.cr, 5u, (inst >> 21) & 31u, (inst >> 16) & 31u, (inst >> 11) & 31u); return InterpStatus::Returned; // creqv
                case 417u: ctx.cr = PpcCrLogicalResident(ctx.cr, 6u, (inst >> 21) & 31u, (inst >> 16) & 31u, (inst >> 11) & 31u); return InterpStatus::Returned; // crorc
                case 449u: ctx.cr = PpcCrLogicalResident(ctx.cr, 7u, (inst >> 21) & 31u, (inst >> 16) & 31u, (inst >> 11) & 31u); return InterpStatus::Returned; // cror
                default:
                    return InterpStatus::UnsupportedInstruction;
            }
        }
        case 20u: { // rlwimi
            const uint32_t sh = (inst >> 11) & 31u;
            const uint32_t mb = (inst >> 6) & 31u;
            const uint32_t me = (inst >> 1) & 31u;
            const uint32_t mask = MakeMask(mb, me);
            const uint32_t rot = Rotl32(ctx.gpr[rd], sh);
            ctx.gpr[ra] = (rot & mask) | (ctx.gpr[ra] & ~mask);
            if (inst & 1u) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        }
        case 21u: { // rlwinm
            const uint32_t sh = (inst >> 11) & 31u;
            const uint32_t mb = (inst >> 6) & 31u;
            const uint32_t me = (inst >> 1) & 31u;
            const uint32_t mask = MakeMask(mb, me);
            ctx.gpr[ra] = Rotl32(ctx.gpr[rd], sh) & mask;
            if (inst & 1u) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        }
        case 23u: { // rlwnm
            const uint32_t sh = ctx.gpr[(inst >> 11) & 31u] & 31u;
            const uint32_t mb = (inst >> 6) & 31u;
            const uint32_t me = (inst >> 1) & 31u;
            const uint32_t mask = MakeMask(mb, me);
            ctx.gpr[ra] = Rotl32(ctx.gpr[rd], sh) & mask;
            if (inst & 1u) UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        }
        case 24u: // ori
            ctx.gpr[ra] = ctx.gpr[rd] | uimm;
            return InterpStatus::Returned;
        case 25u: // oris
            ctx.gpr[ra] = ctx.gpr[rd] | (uimm << 16);
            return InterpStatus::Returned;
        case 26u: // xori
            ctx.gpr[ra] = ctx.gpr[rd] ^ uimm;
            return InterpStatus::Returned;
        case 27u: // xoris
            ctx.gpr[ra] = ctx.gpr[rd] ^ (uimm << 16);
            return InterpStatus::Returned;
        case 28u: // andi.
            ctx.gpr[ra] = ctx.gpr[rd] & uimm;
            UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 29u: // andis.
            ctx.gpr[ra] = ctx.gpr[rd] & (uimm << 16);
            UpdateCr0(ctx, ctx.gpr[ra]);
            return InterpStatus::Returned;
        case 31u:
            return StepOpcode31(ctx, inst);
        // D-form loads & stores
        case 32u: { // lwz
            uint32_t v = 0;
            if (!Memory::TryRead32(eaDForm(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            return InterpStatus::Returned;
        }
        case 33u: { // lwzu
            const uint32_t ea = eaDForm();
            uint32_t v = 0;
            if (!Memory::TryRead32(ea, v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 34u: { // lbz
            uint8_t v = 0;
            if (!Memory::TryRead8(eaDForm(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            return InterpStatus::Returned;
        }
        case 35u: { // lbzu
            const uint32_t ea = eaDForm();
            uint8_t v = 0;
            if (!Memory::TryRead8(ea, v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 36u: // stw
            return Memory::TryWrite32(eaDForm(), ctx.gpr[rd]) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 37u: { // stwu
            const uint32_t ea = eaDForm();
            if (!Memory::TryWrite32(ea, ctx.gpr[rd])) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 38u: // stb
            return Memory::TryWrite8(eaDForm(), static_cast<uint8_t>(ctx.gpr[rd])) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 39u: { // stbu
            const uint32_t ea = eaDForm();
            if (!Memory::TryWrite8(ea, static_cast<uint8_t>(ctx.gpr[rd]))) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 40u: { // lhz
            uint16_t v = 0;
            if (!Memory::TryRead16(eaDForm(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            return InterpStatus::Returned;
        }
        case 41u: { // lhzu
            const uint32_t ea = eaDForm();
            uint16_t v = 0;
            if (!Memory::TryRead16(ea, v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = v;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 42u: { // lha
            uint16_t v = 0;
            if (!Memory::TryRead16(eaDForm(), v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v)));
            return InterpStatus::Returned;
        }
        case 43u: { // lhau
            const uint32_t ea = eaDForm();
            uint16_t v = 0;
            if (!Memory::TryRead16(ea, v)) return InterpStatus::MemoryFault;
            ctx.gpr[rd] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(v)));
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 44u: // sth
            return Memory::TryWrite16(eaDForm(), static_cast<uint16_t>(ctx.gpr[rd])) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 45u: { // sthu
            const uint32_t ea = eaDForm();
            if (!Memory::TryWrite16(ea, static_cast<uint16_t>(ctx.gpr[rd]))) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 46u: { // lmw
            uint32_t ea = eaDForm();
            for (uint32_t r = rd; r < 32u; ++r, ea += 4u) {
                uint32_t v = 0;
                if (!Memory::TryRead32(ea, v)) return InterpStatus::MemoryFault;
                ctx.gpr[r] = v;
            }
            return InterpStatus::Returned;
        }
        case 47u: { // stmw
            uint32_t ea = eaDForm();
            for (uint32_t r = rd; r < 32u; ++r, ea += 4u) {
                if (!Memory::TryWrite32(ea, ctx.gpr[r])) return InterpStatus::MemoryFault;
            }
            return InterpStatus::Returned;
        }
        case 48u: { // lfs
            uint32_t bits = 0;
            if (!Memory::TryRead32(eaDForm(), bits)) return InterpStatus::MemoryFault;
            ctx.fpr[rd].d = static_cast<double>(PpcBitCastToFloatInline(bits));
            return InterpStatus::Returned;
        }
        case 49u: { // lfsu
            const uint32_t ea = eaDForm();
            uint32_t bits = 0;
            if (!Memory::TryRead32(ea, bits)) return InterpStatus::MemoryFault;
            ctx.fpr[rd].d = static_cast<double>(PpcBitCastToFloatInline(bits));
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 50u: { // lfd
            uint64_t raw = 0;
            if (!TryRead64(eaDForm(), raw)) return InterpStatus::MemoryFault;
            ctx.fpr[rd].raw = raw;
            return InterpStatus::Returned;
        }
        case 51u: { // lfdu
            const uint32_t ea = eaDForm();
            uint64_t raw = 0;
            if (!TryRead64(ea, raw)) return InterpStatus::MemoryFault;
            ctx.fpr[rd].raw = raw;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 52u: { // stfs
            const uint32_t bits = PpcConvertToSingleFTZInline(ctx.fpr[rd].raw);
            return Memory::TryWrite32(eaDForm(), bits) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        }
        case 53u: { // stfsu
            const uint32_t ea = eaDForm();
            const uint32_t bits = PpcConvertToSingleFTZInline(ctx.fpr[rd].raw);
            if (!Memory::TryWrite32(ea, bits)) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 54u: // stfd
            return TryWrite64(eaDForm(), ctx.fpr[rd].raw) ? InterpStatus::Returned : InterpStatus::MemoryFault;
        case 55u: { // stfdu
            const uint32_t ea = eaDForm();
            if (!TryWrite64(ea, ctx.fpr[rd].raw)) return InterpStatus::MemoryFault;
            ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 56u: // psq_l
        case 57u: { // psq_lu
            const int32_t disp = static_cast<int32_t>(static_cast<int16_t>((inst & 0xFFFu) << 4)) >> 4;
            const uint32_t ea = ((ra == 0u) ? 0u : ctx.gpr[ra]) + static_cast<uint32_t>(disp);
            const uint32_t w = (inst >> 15) & 1u;
            const uint32_t i = (inst >> 12) & 7u;
            if (!ExecPsqLoad(ctx, rd, ea, w, i)) return InterpStatus::MemoryFault;
            if (op == 57u) ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 59u:
            return StepOpcode59(ctx, inst);
        case 60u: // psq_st
        case 61u: { // psq_stu
            const int32_t disp = static_cast<int32_t>(static_cast<int16_t>((inst & 0xFFFu) << 4)) >> 4;
            const uint32_t ea = ((ra == 0u) ? 0u : ctx.gpr[ra]) + static_cast<uint32_t>(disp);
            const uint32_t w = (inst >> 15) & 1u;
            const uint32_t i = (inst >> 12) & 7u;
            if (!ExecPsqStore(ctx, rd, ea, w, i)) return InterpStatus::MemoryFault;
            if (op == 61u) ctx.gpr[ra] = ea;
            return InterpStatus::Returned;
        }
        case 63u:
            return StepOpcode63(ctx, inst);
        default:
            return InterpStatus::UnsupportedInstruction;
    }
}

InterpResult RunInterpreter(CpuContext& ctx, const InterpRunOptions& opts) noexcept {
    InterpResult res{};
    ctx.pc = opts.entryPc;
    while (res.instructionsExecuted < opts.maxSteps) {
        const uint32_t stepPc = ctx.pc;
        bool returned = false;
        uint32_t opcode = 0u;
        const InterpStatus st = StepInstruction(ctx, opts, returned, opcode);
        ++res.instructionsExecuted;
        if (st != InterpStatus::Returned) {
            res.status = st;
            res.faultPc = stepPc;
            res.faultOpcode = opcode;
            return res;
        }
        if (returned) {
            res.status = InterpStatus::Returned;
            return res;
        }
    }
    res.status = InterpStatus::StepLimitExceeded;
    res.faultPc = ctx.pc;
    uint32_t op = 0u;
    Memory::TryRead32(ctx.pc, op);
    res.faultOpcode = op;
    return res;
}

} // namespace Gecko
