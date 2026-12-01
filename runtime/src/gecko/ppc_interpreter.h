// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// PowerPC Gekko/Broadway interpreter adapted from Dolphin's PowerPC Interpreter
// (via refs/moderngekko-template / RecompCore / Dolphin) to operate directly on
// CpuContext, Memory::TryRead*/TryWrite*, and runtime/include/isa/ppc_isa_float.h.
#pragma once

#include "isa/ppc_isa_context.h"

#include <cstdint>

namespace Gecko {

enum class InterpStatus : uint8_t {
    Returned = 0,
    StepLimitExceeded,
    UnsupportedInstruction,
    MemoryFault,
};

struct InterpResult {
    InterpStatus status = InterpStatus::Returned;
    uint32_t faultPc = 0;
    uint32_t faultOpcode = 0;
    uint64_t instructionsExecuted = 0;
};

// Callback invoked when an interpreted function calls out to a translated
// function (bl/bctrl or tail-call b/bctr leaving the interpreted range).
using ExternalCallFn = void (*)(uint32_t target, CpuContext* ctx, bool isJump);

struct InterpRunOptions {
    uint32_t entryPc = 0;
    uint32_t returnLr = 0;      // blr matching this LR exits with Returned
    uint32_t localRangeStart = 0;
    uint32_t localRangeEnd = 0; // [start, end) stays in interpreter
    uint32_t auxRange1Start = 0;
    uint32_t auxRange1End = 0;  // e.g. main.dol C0/C2 handler buffer
    uint32_t auxRange2Start = 0;
    uint32_t auxRange2End = 0;  // e.g. REL C2 handler buffer
    uint64_t maxSteps = 2000000;
    ExternalCallFn externalCall = nullptr;
};

// Executes a single PowerPC instruction at ctx.pc. Advances ctx.pc (or sets it
// to the branch target). If externalCall is provided and a branch leaves the
// local/aux ranges, invokes externalCall. Used by both Run() and unit tests.
InterpStatus StepInstruction(CpuContext& ctx,
                             const InterpRunOptions& opts,
                             bool& outReturned,
                             uint32_t& outOpcode) noexcept;

// Runs the interpreter from opts.entryPc until blr to opts.returnLr, a tail
// call out of the local range, a fault, or opts.maxSteps.
InterpResult RunInterpreter(CpuContext& ctx, const InterpRunOptions& opts) noexcept;

} // namespace Gecko
