// Ported from SB3Utage commits dd306c4 and b684a15 (adapted for RE4's DOL + REL split):
// shared indirect-call memo for translated code (MKW_TRANSLATED_FAST_DISPATCH), its cold miss
// path, and exact generated-table lookup via multi-region rank bitmaps (main.dol + RELs).
#include "abi_bridge.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "runtime_log.h"

std::atomic<uint64_t> g_translatedIndirectMemo[kTranslatedIndirectMemoEntries];
const RawDispatchRecord* g_translatedIndirectEntries = nullptr;

// A named namespace around the anonymous one: this file shares a unity batch with others.
namespace TranslatedDispatch {
namespace {

// One block per 64 instruction slots (256 bytes of guest code) over each contiguous code region:
// bit i is set when the block's address + 4 * i is a table entry, and baseRank is the table index
// of the block's first entry, so an entry's index is baseRank plus the set bits below its own.
// 16 bytes, so a block never straddles a cache line.
struct RankBlock {
    uint64_t bits;
    uint32_t baseRank;
    uint32_t reserved;
};

struct RankRegion {
    const RankBlock* blocks = nullptr;
    uint32_t base = 0;
    uint32_t span = 0;  // bytes of guest address space the blocks cover
};

constexpr uint32_t kBytesPerBlock = 64u * 4u;
// Split into a new region whenever consecutive entries are more than 1 MiB apart (RE4 has
// main.dol at 0x80xxxxxx and RELs at 0x96xxxxxx with a ~349 MiB gap between them).
constexpr uint32_t kRegionSplitGap = 1u << 20;
constexpr size_t kMaxRankRegions = 4;
constexpr uint64_t kMaxTotalBlocks = (uint64_t{16} << 20) / sizeof(RankBlock);

// Set by Initialize before Finalize publishes the registry, and only read by lookups that saw that
// publication.
const StaticIndirectDispatchTable* g_rankTable = nullptr;
const RawDispatchRecord* g_rankEntries = nullptr;
RankRegion g_rankRegions[kMaxRankRegions]{};
size_t g_rankRegionCount = 0;

// RE4_DISPATCH_CHECK=1: the shared memo is never filled, so every indirect call from translated
// code comes through InvokeMiss, which compares the thread's context with the one the call passes.
bool g_checkContext = false;
// RE4_FAST_INDIRECT=0: runtime kill switch that keeps the shared memo empty and forwards every
// translated indirect call to the runtime's checked InvokeIndirectCpu/Jump.
bool g_fastIndirectRuntimeOff = false;

bool EnvIsOne(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && std::strcmp(value, "1") == 0;
}

bool EnvIsZero(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && std::strcmp(value, "0") == 0;
}

const RawDispatchRecord* FindExact(uint32_t address) noexcept {
    for (size_t r = 0; r < g_rankRegionCount; ++r) {
        const RankRegion& region = g_rankRegions[r];
        const uint32_t offset = address - region.base;
        if (offset >= region.span) {
            continue;
        }
        const RankBlock& block = region.blocks[offset / kBytesPerBlock];
        const uint32_t bit = (offset >> 2) & 63u;
        if (((block.bits >> bit) & 1u) == 0) {
            return nullptr;
        }
        const uint64_t below = block.bits & ((uint64_t{1} << bit) - 1u);
        const RawDispatchRecord* record =
            &g_rankEntries[block.baseRank + static_cast<uint32_t>(__builtin_popcountll(below))];
        // A target that is not 4-byte aligned lands on the bit of the entry just below it; the
        // search finds nothing for it, and neither does this.
        return record->address == address ? record : nullptr;
    }
    return nullptr;
}

const RawDispatchRecord* FindEntry(const StaticIndirectDispatchTable* table, uint32_t address) noexcept {
    if (table != nullptr && table == g_rankTable) {
        return FindExact(address);
    }
    return FindStaticIndirectDispatchEntry(table, address);
}

// Finalize has validated the table: entries sorted, unique and 4-byte aligned.
bool BuildRankIndex(const StaticIndirectDispatchTable* table, uint64_t& totalBlocks, size_t& regionCount) {
    const RawDispatchRecord* entries = table->entries;
    const size_t count = table->entryCount;
    if (count == 0 || count > UINT32_MAX) {
        return false;
    }

    struct Span {
        size_t firstIdx;
        size_t lastIdx;
        uint32_t base;
        uint64_t blocks;
    };
    Span spans[kMaxRankRegions]{};
    regionCount = 0;
    totalBlocks = 0;

    size_t start = 0;
    while (start < count) {
        if (regionCount >= kMaxRankRegions) {
            return false;
        }
        size_t end = start;
        while (end + 1 < count && (entries[end + 1].address - entries[end].address) <= kRegionSplitGap) {
            ++end;
        }
        const uint32_t base = entries[start].address & ~(kBytesPerBlock - 1u);
        const uint64_t blocks = (uint64_t{entries[end].address} - base) / kBytesPerBlock + 1u;
        if (totalBlocks + blocks > kMaxTotalBlocks || blocks * kBytesPerBlock > UINT32_MAX) {
            return false;
        }
        spans[regionCount++] = {start, end, base, blocks};
        totalBlocks += blocks;
        start = end + 1;
    }

    // Kept for the whole run, like the registry.
    auto* allBlocks = new (std::nothrow) RankBlock[totalBlocks]();
    if (allBlocks == nullptr) {
        return false;
    }

    uint64_t blockOffset = 0;
    for (size_t r = 0; r < regionCount; ++r) {
        const Span& sp = spans[r];
        RankBlock* regionBlocks = allBlocks + blockOffset;
        for (size_t i = sp.firstIdx; i <= sp.lastIdx; ++i) {
            const uint32_t offset = entries[i].address - sp.base;
            RankBlock& block = regionBlocks[offset / kBytesPerBlock];
            if (block.bits == 0) {
                block.baseRank = static_cast<uint32_t>(i);
            }
            block.bits |= uint64_t{1} << ((offset >> 2) & 63u);
        }
        g_rankRegions[r].blocks = regionBlocks;
        g_rankRegions[r].base = sp.base;
        g_rankRegions[r].span = static_cast<uint32_t>(sp.blocks * kBytesPerBlock);
        blockOffset += sp.blocks;
    }
    g_rankRegionCount = regionCount;
    g_rankEntries = entries;
    g_rankTable = table;
    return true;
}

// RE4_DISPATCH_SELFTEST=1: verify the bitmap against binary search for every instruction slot
// and halfword in every region, plus boundary addresses outside them.
uint64_t SelfTest(const StaticIndirectDispatchTable* table, uint64_t& checked) {
    uint64_t mismatches = 0;
    checked = 0;
    const auto compare = [&](uint32_t address) {
        ++checked;
        const RawDispatchRecord* exact = FindExact(address);
        const RawDispatchRecord* searched = FindStaticIndirectDispatchEntry(table, address);
        if (exact == searched) {
            return;
        }
        if (mismatches < 8) {
            RT_LOGF(RT_TAG_RUNTIME, "dispatch self-test: 0x%08X gives entry %lld from the bitmap, %lld from the search\n",
                    address, exact ? static_cast<long long>(exact - table->entries) : -1LL,
                    searched ? static_cast<long long>(searched - table->entries) : -1LL);
        }
        ++mismatches;
    };
    for (size_t r = 0; r < g_rankRegionCount; ++r) {
        const uint64_t end = uint64_t{g_rankRegions[r].base} + g_rankRegions[r].span;
        for (uint64_t address = g_rankRegions[r].base; address < end; address += 2) {
            compare(static_cast<uint32_t>(address));
        }
        compare(g_rankRegions[r].base - 4u);
        compare(static_cast<uint32_t>(end));
    }
    compare(0u);
    compare(0xFFFFFFFCu);
    return mismatches;
}

void Initialize(const StaticIndirectDispatchTable* table) {
    g_checkContext = EnvIsOne("RE4_DISPATCH_CHECK");
    g_fastIndirectRuntimeOff = EnvIsZero("RE4_FAST_INDIRECT");
    char exactState[192];
    if (table == nullptr) {
        std::snprintf(exactState, sizeof(exactState), "unavailable (no generated table)");
    } else if (EnvIsZero("RE4_DISPATCH_EXACT")) {
        std::snprintf(exactState, sizeof(exactState), "off (RE4_DISPATCH_EXACT=0: binary search)");
    } else {
        uint64_t blocks = 0;
        size_t regions = 0;
        if (!BuildRankIndex(table, blocks, regions)) {
            std::snprintf(exactState, sizeof(exactState), "unavailable (%llu blocks, %zu regions)",
                          static_cast<unsigned long long>(blocks), regions);
        } else {
            std::snprintf(exactState, sizeof(exactState), "on (%zu regions, %llu blocks, %llu KiB)",
                          regions, static_cast<unsigned long long>(blocks),
                          static_cast<unsigned long long>(blocks * sizeof(RankBlock) / 1024u));
            if (EnvIsOne("RE4_DISPATCH_SELFTEST")) {
                uint64_t checked = 0;
                const uint64_t mismatches = SelfTest(table, checked);
                RT_LOGF(RT_TAG_RUNTIME, "dispatch self-test: %llu addresses, %llu mismatches%s\n",
                        static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatches),
                        mismatches != 0 ? ": the exact lookup is off for this run" : "");
                if (mismatches != 0) {
                    g_rankTable = nullptr;
                    g_rankRegionCount = 0;
                    std::snprintf(exactState, sizeof(exactState), "off (the self-test found mismatches)");
                }
            }
        }
    }
    g_translatedIndirectEntries = table != nullptr ? table->entries : nullptr;
    RT_LOGF(RT_TAG_RUNTIME, "dispatch: translated code's indirect calls %s; exact table lookup %s; context check %s\n",
            (MKW_FAST_INDIRECT && !g_fastIndirectRuntimeOff)
                ? "TLS-free with a shared memo (MKW_FAST_INDIRECT=1)"
                : (g_fastIndirectRuntimeOff ? "checked (RE4_FAST_INDIRECT=0)" : "checked (MKW_FAST_INDIRECT=0)"),
            exactState, g_checkContext ? "on (RE4_DISPATCH_CHECK=1: every call checked, memo off)" : "off");
}

[[gnu::noinline]] void ReportContextMismatch(uint32_t target, CpuContext* ctx, bool jump) {
    static std::atomic<bool> s_reported{false};
    if (s_reported.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    RT_LOGF(RT_TAG_RUNTIME,
            "dispatch check: translated code made an indirect %s to 0x%08X with context %p while the thread's "
            "is %p (lr 0x%08X); the checked path took it. Logged once.\n",
            jump ? "jump" : "call", target, static_cast<void*>(ctx), static_cast<void*>(TryGetCpuContext()),
            ctx->lr);
}

void InvokeMiss(uint32_t target, CpuContext* ctx, bool jump) {
    if (g_fastIndirectRuntimeOff) {
        if (jump) {
            InvokeIndirectJump(target, ctx);
        } else {
            InvokeIndirectCpu(target, ctx);
        }
        return;
    }
    if (g_checkContext && TryGetCpuContext() != ctx) {
        ReportContextMismatch(target, ctx, jump);
        if (jump) {
            InvokeIndirectJump(target, ctx);
        } else {
            InvokeIndirectCpu(target, ctx);
        }
        return;
    }
    const uint32_t index = TranslatedFunctionRegistry::ResolveGeneratedIndirectIndex(target);
    if (index == TranslatedFunctionRegistry::kNoGeneratedIndirectIndex) {
        if (jump) {
            InvokeIndirectJump(target, ctx);
        } else {
            InvokeIndirectCpu(target, ctx);
        }
        return;
    }
    if (!g_checkContext) {
        g_translatedIndirectMemo[TranslatedIndirectMemoSlot(target)].store((uint64_t{target} << 32) | index,
                                                                           std::memory_order_relaxed);
    }
    if (!jump) {
        ApplyRuntimeCallOptions(target, ctx);
    }
    const RawDispatchRecord& record = g_translatedIndirectEntries[index];
    ctx->pc = target;
    PpcNonvolatileGprGuard gprGuard(ctx, record.preserveNonvolatileGprs);
    PpcNonvolatileFprGuard fprGuard(ctx, record.nonvolatileFprWriteMask);
    record.entry(ctx);
}

} // namespace
} // namespace TranslatedDispatch

const RawDispatchRecord* FindStaticIndirectDispatchEntryFast(const StaticIndirectDispatchTable* table,
                                                             uint32_t address) noexcept {
    return TranslatedDispatch::FindEntry(table, address);
}

void InitializeIndirectDispatchFastPaths(const StaticIndirectDispatchTable* table) {
    TranslatedDispatch::Initialize(table);
}

void InvokeIndirectFromTranslatedMiss(uint32_t target, CpuContext* ctx, bool jump) {
    TranslatedDispatch::InvokeMiss(target, ctx, jump);
}

uint32_t TranslatedFunctionRegistry::ResolveGeneratedIndirectIndex(uint32_t address) noexcept {
    if (RawDispatchMemoStatsEnabled()) [[unlikely]] {
        rawMemoMisses_.fetch_add(1, std::memory_order_relaxed);
    }
    if (!lookupPublished_.load(std::memory_order_acquire)) {
        return kNoGeneratedIndirectIndex;
    }
    for (size_t i = 0; i < runtimeRedirectCount_; ++i) {
        if (runtimeRedirects_[i]->address == address) {
            return kNoGeneratedIndirectIndex;
        }
    }
    const auto* table = g_publishedStaticIndirectDispatchTable.load(std::memory_order_acquire);
    if (table == nullptr || table->entries != g_translatedIndirectEntries) {
        return kNoGeneratedIndirectIndex;
    }
    const RawDispatchRecord* record = TranslatedDispatch::FindEntry(table, address);
    return record != nullptr ? static_cast<uint32_t>(record - table->entries) : kNoGeneratedIndirectIndex;
}

bool TranslatedFunctionRegistry::FindOwningFunction(uint32_t address,
                                                    uint32_t& outStart,
                                                    uint32_t& outEnd) noexcept {
    if (!lookupPublished_.load(std::memory_order_acquire)) {
        return false;
    }
    const auto* table = g_publishedStaticIndirectDispatchTable.load(std::memory_order_acquire);
    if (table == nullptr || table->entries == nullptr || table->entryCount == 0) {
        return false;
    }
    const RawDispatchRecord* entries = table->entries;
    const size_t count = table->entryCount;
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (entries[mid].address <= address) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return false;
    }
    const uint32_t start = entries[lo - 1].address;
    // Reject patches far past the last function of a region (> 64 KiB gap).
    if (address < start || (address - start) >= 0x10000u) {
        return false;
    }
    uint32_t end = start + 0x10000u;
    if (lo < count && entries[lo].address > start && (entries[lo].address - start) < 0x100000u) {
        end = entries[lo].address;
    }
    outStart = start;
    outEnd = end;
    return true;
}
