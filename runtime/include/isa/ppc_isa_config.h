#pragma once

#include <atomic>
#include <cstdint>

#define MKW_RESTRICT __restrict
#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#else
#error "ppc_isa_config.h has no SIMD intrinsics header for this architecture"
#endif

// AArch64 only: rewrite NaN results of paired NEON ops to the x86 answer (operand priority, sign
// and payload of the default NaN). Off by default, like Dolphin's "Accurate NaNs" which only two
// games (R7G, RJ3) turn on; RE4 needs no exact NaN bits. The check (fcmeq + vector-to-GPR move +
// branch per op) cost about a tenth of the matrix code on a Snapdragon 730.
#ifndef MKW_PPC_ACCURATE_NANS
#define MKW_PPC_ACCURATE_NANS 0
#endif

inline constexpr bool MkwStateFreeAbiEnabled(uint32_t) noexcept
{
    return true;
}

#if defined(_WIN32)
#define MKW_PPC_FORCE_INLINE __forceinline
#define MKW_PPC_NO_INLINE __declspec(noinline)
#define MKW_PPC_INTERNAL_CALL __regcall
#else
// __forceinline/__declspec are MS-extension keywords Clang only recognizes when targeting
// Windows (MSVC or mingw); native Linux Clang needs the GNU-attribute spellings instead.
// __regcall has no portable non-Windows equivalent worth chasing here - the extra register
// args it saves matter for the hot PPC interpreter loop on Windows, but plain calls are fine
// elsewhere.
#define MKW_PPC_FORCE_INLINE __attribute__((always_inline)) inline
#define MKW_PPC_NO_INLINE __attribute__((noinline))
#define MKW_PPC_INTERNAL_CALL
#endif
#define MKW_PPC_ALWAYS_INLINE_BODY __attribute__((always_inline))
#define MKW_PPC_COLD __attribute__((cold))

// Single-precision fast paths (ported from SB3Utage f297f34): fadds/fsubs/fdivs/frsp narrow with
// a plain float conversion on AArch64, and fmuls, the fmadds family and stfs use float arithmetic
// when every input already is exactly a float (ppc_isa_float.h, memory_access.h). Compile-time
// switch (-DMKW_FP_SINGLE_FAST=0 keeps the double-precision paths everywhere for A/B).
#ifndef MKW_FP_SINGLE_FAST
#define MKW_FP_SINGLE_FAST 1
#endif

using MkwStateFreeResult2 = uint64_t __attribute__((ext_vector_type(2)));
