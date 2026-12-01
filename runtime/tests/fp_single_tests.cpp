// Bit-exact check of the single-precision fast paths (MKW_FP_SINGLE_FAST: ppc_isa_float.h and
// memory_access.h) against the double-precision helpers they stand in for, which are copied below
// as they were. Every op runs on a grid of special values and on random patterns, with NI off and
// on, both from doubles the compiler cannot see through and from widened floats: the form most
// translated code has, where clang folds the fast paths down to float instructions.
//
// x86-64 (any clang with FMA, e.g. llvm-mingw):
//   clang++ -std=gnu++17 -O2 -fno-fast-math -ffp-contract=off -fno-slp-vectorize -march=x86-64-v3
//       -I runtime/include runtime/tests/fp_single_tests.cpp -o fp_single_tests
// Android arm64, where the float conversion itself is the NI rule, which only a phone can confirm
// (NDK clang, the shards' flags):
//   clang++ --target=aarch64-none-linux-android30 --sysroot=<NDK>/sysroot -std=gnu++17 -O2
//       -fno-fast-math -ffp-contract=off -fno-slp-vectorize -march=armv8-a -static-libstdc++
//       -I runtime/include runtime/tests/fp_single_tests.cpp -o fp_single_tests
//   adb push fp_single_tests /data/local/tmp/ && adb shell /data/local/tmp/fp_single_tests
//   fp_single_tests [millions of random patterns per NI state, default 100]
// On Linux and Android every CPU then runs the grid and 2 million patterns pinned to it, so each
// core type of a big.LITTLE phone is covered. Exit code 0 when nothing differs but two
// accepted classes: under NI, a denormal that lfs loads and stfs stores with no arithmetic between
// keeps its bits (as on the console), where the old path flushed it while widening it to double;
// and with a NaN input, where both sides run the same double path, which NaN comes out (its sign,
// or which of two NaN inputs wins), which the compiler picks per call site, as it does today.

#include "isa/ppc_isa_float.h"
#include "memory.h"

#include <cfloat>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#include <unistd.h>
#endif

#if !MKW_FP_SINGLE_FAST
#error "fp_single_tests compares the fast paths with the old ones: build it with MKW_FP_SINGLE_FAST=1"
#endif

#define TEST_INLINE __attribute__((always_inline)) inline

namespace old {
// The helpers as they were before the fast paths (1.0.6), the reference.
TEST_INLINE float ForceSingle(double value)
{
    const float converted = static_cast<float>(value);
    if ((PpcBitCastToU32Inline(converted) & 0x7FFFFFFFu) - 1u < 0x00800000u) [[unlikely]]
        return PpcForceSingleValueSlowInline(value);
    return converted;
}

TEST_INLINE double Fmuls(double a, double c)
{
    return static_cast<double>(ForceSingle(a * PpcForce25BitInline(c)));
}

template <bool Subtract, bool Negate>
TEST_INLINE double Fmadds(double a, double c, double b)
{
    const float result = ForceSingle(PpcAccurateSingleMaddIntermediateInline<Subtract>(a, c, b));
    if (!Negate)
        return static_cast<double>(result);
    return static_cast<double>(std::isnan(result) ? result : -result);
}

TEST_INLINE uint32_t Stfs(double value)
{
    return MemoryInline::ConvertPpcDoubleToSingleBits(value);
}
} // namespace old

namespace {

enum Op {
    kFrsp, kFadds, kFsubs, kFdivs, kFmuls, kFmadds, kFmsubs, kFnmadds, kFnmsubs, kStfs,
    kStfsOfFadds, kStfsOfFmuls, kStfsOfFmadds, kFaddsOfFmuls, kOpCount
};
const char* const kOpNames[kOpCount] = {
    "frsp", "fadds", "fsubs", "fdivs", "fmuls", "fmadds", "fmsubs", "fnmadds", "fnmsubs", "stfs",
    "stfs(fadds)", "stfs(fmuls)", "stfs(fmadds)", "fadds(fmuls)"};

struct Tally {
    uint64_t checks = 0;
    uint64_t unexpected[kOpCount][2] = {};  // by op, by input form (0 doubles, 1 widened floats)
    uint64_t accepted = 0;                  // the lfs -> stfs denormal class
    uint64_t nanChoice = 0;                 // NaN in: the double path's NaN, as compiled
    uint64_t nanTaken = 0;                  // a NaN the exact-float tests let through (must stay 0)
    unsigned printed = 0;
};
Tally g_tally;
bool g_ni = false;

uint64_t Bits(double value) { return PpcBitCastToU64Inline(value); }
uint32_t Bits(float value) { return PpcBitCastToU32Inline(value); }
float F(uint32_t bits) { return PpcBitCastToFloatInline(bits); }
double D(uint64_t bits) { return PpcBitCastToDoubleInline(bits); }

bool IsFloatDenormal(float value)
{
    const uint32_t bits = Bits(value);
    return (bits & 0x7F800000u) == 0 && (bits & 0x007FFFFFu) != 0;
}

bool IsStore(Op op) { return op == kStfs || op == kStfsOfFadds || op == kStfsOfFmuls || op == kStfsOfFmadds; }

// A result as float bits without the sign: the stored word, or the float an FPR result widens.
uint32_t ResultMagnitude(Op op, uint64_t bits)
{
    if (IsStore(op))
        return static_cast<uint32_t>(bits) & 0x7FFFFFFFu;
    return static_cast<uint32_t>(((bits >> 52) & 0x7FFu) == 0x7FFu ? 0x7F800000u : 0u) |
           static_cast<uint32_t>((bits >> 29) & 0x007FFFFFu);
}

// The quiet NaN an arithmetic op hands on for a NaN input, as float bits without the sign.
uint32_t QuietNan(double value)
{
    return 0x7FC00000u | static_cast<uint32_t>((Bits(value) >> 29) & 0x003FFFFFu);
}

// With a NaN input no fast path runs (none takes a NaN), so both sides run the same double-path
// code. Which NaN that code returns is left open by LLVM: the sign of a NaN result, and with two
// NaN inputs which one wins, follow the instruction form and operand order picked for the code
// around it (fma(a, c, -b) as vfmsub of b or as vfmadd of -b, say), and so already differ between
// call sites today. Accepted when both results are quiet NaNs carrying an input's payload or the
// default NaN's; an SNaN passed on unquieted, or any other value, is still a difference.
template <typename T>
bool IsNanChoice(Op op, uint64_t got, uint64_t want, T a, T c, T b)
{
    if (!std::isnan(a) && !std::isnan(c) && !std::isnan(b))
        return false;
    const auto candidate = [&](uint32_t magnitude) {
        if (magnitude == 0x7FC00000u)
            return true;
        for (const T input : {a, c, b})
            if (std::isnan(input) && magnitude == QuietNan(input))
                return true;
        return false;
    };
    return candidate(ResultMagnitude(op, got)) && candidate(ResultMagnitude(op, want));
}

template <typename T>
__attribute__((noinline, cold)) void Report(Op op, uint64_t got, uint64_t want, T a, T c, T b)
{
    const int form = sizeof(T) == 4 ? 1 : 0;
    if (IsNanChoice(op, got, want, a, c, b)) {
        ++g_tally.nanChoice;
        return;
    }
    // Accepted: lfs of a denormal, stfs of it, under NI. The old path widened it to double first,
    // which the host's flush-to-zero turned into a zero; the folded fast path stores the bits.
    if (op == kStfs && form == 1 && g_ni && IsFloatDenormal(static_cast<float>(a)) &&
        got == Bits(static_cast<float>(a)) && want == (Bits(static_cast<float>(a)) & 0x80000000u)) {
        ++g_tally.accepted;
        return;
    }
    ++g_tally.unexpected[op][form];
    if (g_tally.printed++ < 40) {
        // Inputs as their own bits (a float's 8 hex digits), results as FPR bits (stfs: 8 digits).
        std::printf("  MISMATCH %-12s %s NI=%d a=%" PRIx64 " c=%" PRIx64 " b=%" PRIx64
                    " new=%016" PRIx64 " old=%016" PRIx64 "\n",
                    kOpNames[op], form ? "floats " : "doubles", g_ni ? 1 : 0,
                    static_cast<uint64_t>(Bits(a)), static_cast<uint64_t>(Bits(c)), static_cast<uint64_t>(Bits(b)),
                    got, want);
    }
}

// Every op on one (a, c, b), the new helpers and the old ones in separate passes, so that neither
// shares a subexpression with the other (an old double add left the new fadds no float add to
// make). T = double: values the compiler knows nothing about (an FPR read from the context, an
// lfd). T = float: values it sees widened from a float (lfs, a single-precision op).
template <typename T>
TEST_INLINE void ComputeNew(T ia, T ic, T ib, uint64_t* r)
{
    const double a = ia, c = ic, b = ib;
    r[kFrsp] = Bits(static_cast<double>(PpcForceSingleValueInline(a)));
    r[kFadds] = Bits(static_cast<double>(PpcForceSingleValueInline(a + b)));
    r[kFsubs] = Bits(static_cast<double>(PpcForceSingleValueInline(a - b)));
    r[kFdivs] = Bits(static_cast<double>(PpcForceSingleValueInline(a / c)));
    r[kFmuls] = Bits(PpcFmulsInline(a, c));
    r[kFmadds] = Bits(PPC_Fmadds(a, c, b));
    r[kFmsubs] = Bits(PPC_Fmsubs(a, c, b));
    r[kFnmadds] = Bits(PPC_Fnmadds(a, c, b));
    r[kFnmsubs] = Bits(PPC_Fnmsubs(a, c, b));
    r[kStfs] = MemoryInline::ConvertPpcStfsBits(a);
    // Chains, as translated code has them: one helper's result straight into the next.
    r[kStfsOfFadds] = MemoryInline::ConvertPpcStfsBits(static_cast<double>(PpcForceSingleValueInline(a + b)));
    r[kStfsOfFmuls] = MemoryInline::ConvertPpcStfsBits(PpcFmulsInline(a, c));
    r[kStfsOfFmadds] = MemoryInline::ConvertPpcStfsBits(PPC_Fmadds(a, c, b));
    r[kFaddsOfFmuls] = Bits(static_cast<double>(PpcForceSingleValueInline(PpcFmulsInline(a, c) + b)));
}

template <typename T>
TEST_INLINE void ComputeOld(T ia, T ic, T ib, uint64_t* r)
{
    const double a = ia, c = ic, b = ib;
    r[kFrsp] = Bits(static_cast<double>(old::ForceSingle(a)));
    r[kFadds] = Bits(static_cast<double>(old::ForceSingle(a + b)));
    r[kFsubs] = Bits(static_cast<double>(old::ForceSingle(a - b)));
    r[kFdivs] = Bits(static_cast<double>(old::ForceSingle(a / c)));
    r[kFmuls] = Bits(old::Fmuls(a, c));
    r[kFmadds] = Bits(old::Fmadds<false, false>(a, c, b));
    r[kFmsubs] = Bits(old::Fmadds<true, false>(a, c, b));
    r[kFnmadds] = Bits(old::Fmadds<false, true>(a, c, b));
    r[kFnmsubs] = Bits(old::Fmadds<true, true>(a, c, b));
    r[kStfs] = old::Stfs(a);
    r[kStfsOfFadds] = old::Stfs(static_cast<double>(old::ForceSingle(a + b)));
    r[kStfsOfFmuls] = old::Stfs(old::Fmuls(a, c));
    r[kStfsOfFmadds] = old::Stfs(old::Fmadds<false, false>(a, c, b));
    r[kFaddsOfFmuls] = Bits(static_cast<double>(old::ForceSingle(old::Fmuls(a, c) + b)));
}

// Out of line, so that the doubles really are opaque and the two passes stay apart.
template <typename T>
__attribute__((noinline)) void RunNew(const T* values, size_t count, uint64_t* out)
{
    for (size_t i = 0; i + 2 < count; i += 3, out += kOpCount)
        ComputeNew<T>(values[i], values[i + 1], values[i + 2], out);
}

template <typename T>
__attribute__((noinline)) void RunOld(const T* values, size_t count, uint64_t* out)
{
    for (size_t i = 0; i + 2 < count; i += 3, out += kOpCount)
        ComputeOld<T>(values[i], values[i + 1], values[i + 2], out);
}

template <typename T>
void Check(const T* values, size_t count)
{
    static std::vector<uint64_t> newResults, oldResults;
    newResults.resize(count / 3 * kOpCount);
    oldResults.resize(count / 3 * kOpCount);
    RunNew(values, count, newResults.data());
    RunOld(values, count, oldResults.data());
    for (size_t t = 0; t < count / 3; ++t) {
        for (int op = 0; op < kOpCount; ++op) {
            const size_t k = t * kOpCount + op;
            if (newResults[k] != oldResults[k]) [[unlikely]]
                Report(static_cast<Op>(op), newResults[k], oldResults[k], values[3 * t], values[3 * t + 1],
                       values[3 * t + 2]);
        }
    }
    g_tally.checks += count / 3 * kOpCount;
}

// The NaN rule above relies on no fast path taking a NaN: the tests they all start with must say
// no to every NaN, from a double or a widened float.
template <typename T>
__attribute__((noinline)) void CheckNanRejected(const T* values, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        float single;
        const double value = values[i];
        if (std::isnan(values[i]) &&
            (PpcIsSingleExactInline(value, single) || PpcIsSingleExactBitsInline(value, single))) [[unlikely]]
            ++g_tally.nanTaken;
    }
}

void CheckDoubles(const double* values, size_t count)
{
    CheckNanRejected(values, count);
    Check(values, count);
}

void CheckFloats(const float* values, size_t count)
{
    CheckNanRejected(values, count);
    Check(values, count);
}

std::vector<float> GridFloats()
{
    const uint32_t bits[] = {
        0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x00000002u, 0x00000003u, 0x00012345u,
        0x00400000u, 0x007FFFFFu, 0x807FFFFFu, 0x00800000u, 0x80800000u, 0x00800001u, 0x00FFFFFFu,
        0x01000000u, 0x0C000000u, 0x0D800000u, 0x8D800000u, 0x1F800000u, 0x20000000u, 0x26800000u,
        0x33800000u, 0x34000000u, 0x3DCCCCCDu, 0x3EAAAAABu, 0x3F000000u, 0x3F7FFFFFu, 0x3F800000u,
        0xBF800000u, 0x3F800001u, 0x3F800002u, 0x3FC00000u, 0x3FFFFFFFu, 0x40400000u, 0x42C80000u,
        0x4B000000u, 0x4B800000u, 0x5F000000u, 0x7F000000u, 0x7F7FFFFEu, 0x7F7FFFFFu, 0xFF7FFFFFu,
        0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00000u, 0x7FC00001u, 0xFFC12345u, 0x7F800001u,
        0x7FBFFFFFu, 0xFF812345u,
    };
    std::vector<float> out;
    for (uint32_t b : bits)
        out.push_back(F(b));
    return out;
}

std::vector<double> GridDoubles()
{
    std::vector<double> out;
    for (float f : GridFloats())
        out.push_back(f);
    const uint64_t bits[] = {
        // Double denormals (an lfd of one, fctiwz's integer word), among them ones Force25 rounds
        // up to the smallest normal double.
        0x0000000000000001ull, 0x8000000000000001ull, 0x000000000000002Aull, 0x00000000FFFFFFFFull,
        0x0000000080000000ull, 0x0008000000000000ull, 0x000FFFFFF8000000ull, 0x000FFFFFFC000000ull,
        0x800FFFFFFC000000ull, 0x000FFFFFFFFFFFFFull, 0x0010000000000000ull, 0x7FEFFFFFFFFFFFFFull,
        // Not floats: float midpoints and their neighbours, low bits set, the int->float magic.
        0x3FF0000000000001ull, 0x3FF0000010000000ull, 0x3FF0000010000001ull, 0x3FF000000FFFFFFFull,
        0x3FF0000030000000ull, 0x400921FB54442D18ull, 0x3FB999999999999Aull, 0x4330000080000000ull,
        0x4330000000000000ull, 0x4330000080001234ull,
        // Around FLT_MIN: 2^-126 and just below it, the 2^-150 midpoint, the overflow threshold.
        0x3810000000000000ull, 0x380FFFFFFFFFFFFFull, 0x380FFFFFF0000000ull, 0x380FFFFFE0000000ull,
        0x380FFFFFE0000001ull, 0x3690000000000000ull, 0x3690000000000001ull, 0x368FFFFFFFFFFFFFull,
        0x36A8000000000000ull, 0x47EFFFFFF0000000ull, 0x47EFFFFFEFFFFFFFull, 0x47F0000000000000ull,
        0x7E37E43C8800759Cull, 0xFE37E43C8800759Cull,
        // NaNs: signalling, quiet with payload bits a float cannot hold, quiet that round-trips.
        0x7FF0000000000001ull, 0x7FF4000000000000ull, 0xFFF0000020000000ull, 0x7FF8000000000001ull,
        0x7FF8000020000000ull, 0x7FFC000000000000ull, 0xFFF8000000000000ull,
    };
    for (uint64_t b : bits)
        out.push_back(D(b));
    return out;
}

template <typename T, typename Check>
void RunGrid(const std::vector<T>& grid, Check check)
{
    // Every (a, c, b) of the grid, a chunk at a time.
    std::vector<T> triples;
    triples.reserve(3 * grid.size() * grid.size());
    for (T a : grid) {
        triples.clear();
        for (T c : grid)
            for (T b : grid) {
                triples.push_back(a);
                triples.push_back(c);
                triples.push_back(b);
            }
        check(triples.data(), triples.size());
    }
}

struct Rng {
    uint64_t state;
    uint64_t Next()
    {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    uint32_t Below(uint32_t n) { return static_cast<uint32_t>((Next() >> 32) * n >> 32); }
};

float FloatWithExponent(Rng& rng, int exponent)  // biased exponent 0..255, random sign and fraction
{
    const uint32_t r = static_cast<uint32_t>(rng.Next());
    return F((r & 0x807FFFFFu) | (static_cast<uint32_t>(exponent) << 23));
}

// A float b and a product a*c just short of, at, or just past the midpoint between b and its
// neighbour: the double FMA rounds such sums to the midpoint and the tie fix-up has to recover
// the direction. Results anywhere from the subnormals to FLT_MAX.
void NearTie(Rng& rng, float& a, float& c, float& b)
{
    const int eb = 1 + static_cast<int>(rng.Below(254));
    b = FloatWithExponent(rng, eb);
    const int halfExponent = eb - 127 - 24;                // half an ulp of b
    const uint32_t i = rng.Below(8) == 0 ? 0 : 1 + rng.Below(361);
    const int k = static_cast<int>(rng.Below(21)) - 10;
    const float s = (rng.Next() & 1) ? 1.0f : -1.0f;
    const float delta = std::ldexp(static_cast<float>(i), -23);
    a = std::ldexp(1.0f + s * delta, k);
    c = std::ldexp(std::ldexp(1.0f - s * delta, halfExponent), -k);
    if (rng.Next() & 1) a = -a;
    if (!std::isfinite(a) || !std::isfinite(c) || c == 0.0f)
        c = std::ldexp(1.0f, halfExponent);
}

// Sums that cancel to just under or over FLT_MIN (verify_B's 2^-100 * -2^-100 + 2^-126 among them).
void NearFltMin(Rng& rng, float& a, float& c, float& b)
{
    b = std::ldexp(1.0f + std::ldexp(static_cast<float>(rng.Below(4)), -23), -126 + static_cast<int>(rng.Below(3)));
    if (rng.Next() & 1) b = -b;
    const int m = 20 + static_cast<int>(rng.Below(90));
    const int ea = -static_cast<int>(rng.Below(60)) - 10;
    a = std::ldexp(1.0f + std::ldexp(static_cast<float>(rng.Below(1u << 23)), -23), ea);
    c = std::ldexp(1.0f + std::ldexp(static_cast<float>(rng.Below(1u << 23)), -23), -126 - m - ea);
    if (rng.Next() & 1) c = -c;
}

float RandomFloat(Rng& rng, unsigned kind)
{
    switch (kind) {
    case 0: return F(static_cast<uint32_t>(rng.Next()));                     // any bits
    case 1: return FloatWithExponent(rng, 107 + static_cast<int>(rng.Below(41)));  // everyday values
    case 2: return FloatWithExponent(rng, static_cast<int>(rng.Below(28)));        // denormals, near FLT_MIN
    default: return FloatWithExponent(rng, 220 + static_cast<int>(rng.Below(35))); // near overflow
    }
}

double RandomDouble(Rng& rng, unsigned kind)
{
    const uint64_t r = rng.Next();
    switch (kind) {
    case 0: return D(r);                                                     // any bits
    case 1: return RandomFloat(rng, rng.Below(4));                           // a float, opaque
    case 2: {                                                                // a float +- a few double ulps
        const double f = RandomFloat(rng, 1 + rng.Below(3));
        return D(Bits(f) + static_cast<uint64_t>(static_cast<int64_t>(rng.Below(7)) - 3));
    }
    case 3: return D(r & 0x800FFFFFFFFFFFFFull);                             // a double denormal
    case 4: return D((r & 0x8000000003FFFFFFull) | 0x000FFFFFFC000000ull);   // ... Force25 rounds up
    default: {                                                               // a float midpoint
        const double f = RandomFloat(rng, 1 + rng.Below(3));
        return D(Bits(f) | 0x0000000010000000ull);
    }
    }
}

void SetNi(bool on)
{
    g_ni = on;
    MkwApplyHostNiMode(on ? 0x4u : 0u);
}

void RunRandom(uint64_t seed, uint64_t patterns, bool ni)
{
    constexpr size_t kChunk = 3 * 4096;
    std::vector<float> floats(kChunk);
    std::vector<double> doubles(kChunk);
    Rng rng{seed};
    for (uint64_t done = 0; done < patterns; done += 2 * kChunk / 3) {
        // The patterns are made with NI off, so the flush cannot thin out the denormals.
        SetNi(false);
        for (size_t i = 0; i < kChunk; i += 3) {
            const unsigned kind = rng.Below(6);
            if (kind == 4) {
                NearTie(rng, floats[i], floats[i + 1], floats[i + 2]);
            } else if (kind == 5) {
                NearFltMin(rng, floats[i], floats[i + 1], floats[i + 2]);
            } else {
                for (size_t j = 0; j < 3; ++j)
                    floats[i + j] = RandomFloat(rng, kind == 3 ? rng.Below(4) : kind);
            }
            if (rng.Below(4) == 0)                                           // shuffle the roles
                std::swap(floats[i + rng.Below(3)], floats[i + rng.Below(3)]);
            // Doubles: mostly floats (the fast paths), one in three operands something else.
            for (size_t j = 0; j < 3; ++j)
                doubles[i + j] = rng.Below(3) == 0 ? RandomDouble(rng, rng.Below(6))
                                                    : static_cast<double>(floats[i + j]);
        }
        SetNi(ni);
        CheckFloats(floats.data(), kChunk);
        CheckDoubles(doubles.data(), kChunk);
    }
}

bool CheckControlRegister()
{
    bool ok = true;
#if defined(__aarch64__)
    // FPCR.AH (FEAT_AFP) would make FZ flush after rounding; MkwApplyHostNiMode keeps it clear.
    // On a core without FEAT_AFP the bit cannot be set at all.
    const uint32_t saved = MkwGetHostFpControl();
    MkwSetHostFpControl(saved | 2u);
    const bool ahWritable = (MkwGetHostFpControl() & 2u) != 0;
    for (const bool ni : {true, false}) {
        MkwSetHostFpControl(MkwGetHostFpControl() | 2u);
        SetNi(ni);
        const uint32_t fpcr = MkwGetHostFpControl();
        const bool good = (fpcr & 2u) == 0 && ((fpcr >> 24) & 1u) == (ni ? 1u : 0u);
        std::printf("FPCR with NI %s: %08x (FZ %u, AH %u, AH writable on this core: %s)%s\n",
                    ni ? "on " : "off", fpcr, (fpcr >> 24) & 1u, (fpcr >> 1) & 1u, ahWritable ? "yes" : "no",
                    good ? "" : "  <- WRONG");
        ok = ok && good;
    }
    MkwRestoreHostMxcsr(saved);
#else
    for (const bool ni : {true, false}) {
        SetNi(ni);
        std::printf("MXCSR with NI %s: %08x\n", ni ? "on " : "off", MkwGetHostFpControl());
    }
#endif
    return ok;
}

uint64_t Unexpected()
{
    uint64_t total = 0;
    for (const auto& op : g_tally.unexpected)
        total += op[0] + op[1];
    return total + g_tally.nanTaken;
}

void RunAll(uint64_t patterns, uint64_t seed, bool grid)
{
    SetNi(false);
    const std::vector<float> gridFloats = GridFloats();
    const std::vector<double> gridDoubles = GridDoubles();
    for (const bool ni : {false, true}) {
        if (grid) {
            SetNi(ni);
            RunGrid(gridFloats, CheckFloats);
            RunGrid(gridDoubles, CheckDoubles);
        }
        RunRandom(seed + (ni ? 1 : 0), patterns, ni);
    }
    SetNi(false);
}

#if defined(__linux__)
const char* CoreName(unsigned part)
{
    switch (part) {
    case 0xd03: return "Cortex-A53";
    case 0xd04: return "Cortex-A35";
    case 0xd05: return "Cortex-A55";
    case 0xd07: return "Cortex-A57";
    case 0xd08: return "Cortex-A72";
    case 0xd09: return "Cortex-A73";
    case 0xd0a: return "Cortex-A75";
    case 0xd0b: return "Cortex-A76";
    case 0xd0d: return "Cortex-A77";
    case 0xd41: return "Cortex-A78";
    case 0xd44: return "Cortex-X1";
    case 0xd46: return "Cortex-A510";
    case 0xd47: return "Cortex-A710";
    case 0xd48: return "Cortex-X2";
    case 0xd4d: return "Cortex-A715";
    case 0xd4e: return "Cortex-X3";
    case 0xd80: return "Cortex-A520";
    case 0xd81: return "Cortex-A720";
    case 0xd82: return "Cortex-X4";
    default: return "?";
    }
}

void RunPerCpu(uint64_t seed)
{
    const long cpus = sysconf(_SC_NPROCESSORS_CONF);
    for (long cpu = 0; cpu < cpus; ++cpu) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(cpu, &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0) {
            std::printf("cpu %ld: offline or not allowed, skipped\n", cpu);
            continue;
        }
        unsigned long long midr = 0;
        char path[96];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/regs/identification/midr_el1", cpu);
        if (FILE* file = std::fopen(path, "r")) {
            if (std::fscanf(file, "%llx", &midr) != 1) midr = 0;
            std::fclose(file);
        }
        const uint64_t before = Unexpected();
        const bool control = CheckControlRegister();
        RunAll(2000000, seed + 100 * static_cast<uint64_t>(cpu), true);
        std::printf("cpu %ld: midr %08llx (%s): %s\n", cpu, midr, CoreName((midr >> 4) & 0xFFFu),
                    Unexpected() == before && control ? "ok" : "MISMATCHES");
    }
}
#endif

} // namespace

int main(int argc, char** argv)
{
    const uint64_t millions = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 100;
    const uint32_t saved = MkwGetHostFpControl();
#if defined(__aarch64__)
    std::printf("arm64: PpcForceSingleValueInline is the plain float conversion\n");
#else
    std::printf("x86-64: PpcForceSingleValueInline keeps its NI check\n");
#endif
    std::printf("float FMA fast path: %s\n", MKW_FP_SINGLE_FAST_FMA ? "on" : "off (software FMA build)");
    bool ok = CheckControlRegister();
    RunAll(millions * 1000000, 1, true);
    std::printf("%" PRIu64 " millions of random patterns per NI state and the grid: %" PRIu64 " checks\n",
                millions, g_tally.checks);
#if defined(__linux__)
    RunPerCpu(1000);
#endif
    MkwRestoreHostMxcsr(saved);
    for (int op = 0; op < kOpCount; ++op)
        if (g_tally.unexpected[op][0] + g_tally.unexpected[op][1] != 0)
            std::printf("  %-12s differs: %" PRIu64 " from doubles, %" PRIu64 " from widened floats\n",
                        kOpNames[op], g_tally.unexpected[op][0], g_tally.unexpected[op][1]);
    if (g_tally.nanTaken != 0)
        std::printf("  NaNs the exact-float tests let through: %" PRIu64 "\n", g_tally.nanTaken);
    std::printf("accepted (lfs -> stfs of a denormal under NI keeps it): %" PRIu64 "\n", g_tally.accepted);
    std::printf("accepted (NaN input, the double path's NaN result as compiled): %" PRIu64 "\n",
                g_tally.nanChoice);
    const bool passed = ok && Unexpected() == 0;
    std::printf("%s: %" PRIu64 " checks, %" PRIu64 " unexpected differences\n",
                passed ? "PASSED" : "FAILED", g_tally.checks, Unexpected());
    return passed ? 0 : 1;
}
