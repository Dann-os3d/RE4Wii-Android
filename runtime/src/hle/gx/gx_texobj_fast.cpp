// Ported from SB3Utage commit 3eafc00 (RE4_ env names).
// gx_texobj_fast.cpp - GXLoadTexObj fast path and the DC-flush page filter (1.0.7).
//
// GX__LoadTexObj re-decoded, sanitised and compared the whole texture object on every call, under
// a mutex and through two hash lookups (~1.5% of an OPPO A54's game thread in a battle), and every
// DCFlushRange/DCStoreRange/DCInvalidateRange searched the texobj, TLUT and EFB-copy indexes (~0.7%)
// though most flushes touch none of them. Both are skipped here when nothing they look at can have
// changed. Everything in this file runs on the game thread, like the GX HLE and every caller of
// GxNotifyGuestRamDmaWrite (DVD reads are synchronous HLE there too); an entry's key and the page
// bits are atomics all the same, published after what they describe.
#include "gx_internal.h"
#include "runtime_log.h"

#include <array>
#include <atomic>
#include <cstdlib>

namespace {

// Direct-mapped by guest address; a GXTexObj is 0x20 bytes.
constexpr size_t kTexObjFastEntries = 1024;
std::array<TexObjFastEntry, kTexObjFastEntries> g_texObjFastEntries{};

TexObjFastEntry& TexObjFastEntryFor(uint32_t objAddr) noexcept {
    return g_texObjFastEntries[(objAddr >> 5) & (kTexObjFastEntries - 1)];
}

// One bit per 4 KiB page of canonical guest RAM (MEM1 and MEM2, the same span as the GxGuestWrite
// granules) that holds texture-object data, a TLUT payload or an EFB-copy destination. Bits are
// only ever set: a page that stops holding any of them keeps costing the full search, as before.
constexpr uint32_t kDmaWatchPageShift = 12;
constexpr uint64_t kDmaWatchSpan = static_cast<uint64_t>(Memory::kMem2PhysicalEnd);
constexpr size_t kDmaWatchWords = static_cast<size_t>(((kDmaWatchSpan >> kDmaWatchPageShift) + 63) / 64);
std::array<std::atomic<uint64_t>, kDmaWatchWords> g_dmaWatchedPages{};

// Calls `visit(word, mask)` for the bits of pages [firstPage, lastPage].
template <typename F>
bool ForEachDmaWatchWord(uint64_t firstPage, uint64_t lastPage, F&& visit) noexcept {
    for (uint64_t page = firstPage; page <= lastPage;) {
        const size_t word = static_cast<size_t>(page >> 6);
        const uint32_t firstBit = static_cast<uint32_t>(page & 63);
        const uint64_t wordLast = std::min<uint64_t>(lastPage, (static_cast<uint64_t>(word) << 6) + 63);
        const uint32_t lastBit = static_cast<uint32_t>(wordLast & 63);
        const uint64_t high = lastBit == 63 ? ~0ull : ((1ull << (lastBit + 1)) - 1);
        const uint64_t mask = high & ~((1ull << firstBit) - 1);
        if (visit(word, mask)) {
            return true;
        }
        page = wordLast + 1;
    }
    return false;
}

} // namespace

bool TexObjFastEnabled() noexcept {
    // Read on the first texture load, after main() has applied env.txt.
    static const bool on = [] {
        const char* env = std::getenv("RE4_GX_TEXOBJ_FAST");
        const bool enabled = env == nullptr || env[0] != '0';
        RT_LOGF(RT_TAG_GX, "GXLoadTexObj fast path %s\n", enabled ? "on" : "off");
        return enabled;
    }();
    return on;
}

bool DcFilterEnabled() noexcept {
    // Read on the first DC range operation, after main() has applied env.txt.
    static const bool on = [] {
        const char* env = std::getenv("RE4_GX_DC_FILTER");
        const bool enabled = env == nullptr || env[0] != '0';
        RT_LOGF(RT_TAG_GX, "DC flush page filter %s\n", enabled ? "on" : "off");
        return enabled;
    }();
    return on;
}

const TexObjFastEntry* FindTexObjFast(uint32_t objAddr) noexcept {
    const TexObjFastEntry& entry = TexObjFastEntryFor(objAddr);
    if (objAddr == 0 || entry.objAddr.load(std::memory_order_acquire) != objAddr) {
        return nullptr;
    }
    // The guest struct as the slow path's shadow compare reads it (TryGetOrExtractTexObjMeta).
    try {
        if (Memory::Read64(objAddr + 0x00) != entry.guestBytes[0] || Memory::Read64(objAddr + 0x08) != entry.guestBytes[1] ||
            Memory::Read64(objAddr + 0x10) != entry.guestBytes[2] || Memory::Read64(objAddr + 0x18) != entry.guestBytes[3]) {
            return nullptr;
        }
    } catch (...) {
        return nullptr;
    }
    return &entry;
}

void RememberTexObjFast(uint32_t objAddr, const uint64_t (&guestBytes)[4], GXTexObj* hostObj,
                        const BoundTexInfo& bound) noexcept {
    if (objAddr == 0 || hostObj == nullptr || !TexObjFastEnabled()) {
        return;
    }
    TexObjFastEntry& entry = TexObjFastEntryFor(objAddr);
    entry.objAddr.store(0, std::memory_order_relaxed);
    for (int i = 0; i < 4; ++i) {
        entry.guestBytes[i] = guestBytes[i];
    }
    entry.hostObj = hostObj;
    entry.bound = bound;
    entry.objAddr.store(objAddr, std::memory_order_release);
}

void ForgetTexObjFast(uint32_t objAddr) noexcept {
    TexObjFastEntry& entry = TexObjFastEntryFor(objAddr);
    if (entry.objAddr.load(std::memory_order_relaxed) == objAddr) {
        entry.objAddr.store(0, std::memory_order_release);
    }
}

void WatchGxDmaRange(uint32_t addr, uint32_t size) noexcept {
    if (size == 0) {
        return;
    }
    const uint64_t start = CanonicalizeGxMainRamAddress(addr);
    const uint64_t end = std::min<uint64_t>(start + size, kDmaWatchSpan);
    // Outside the span GxDmaRangeWatched answers "maybe" anyway.
    if (start >= end) {
        return;
    }
    ForEachDmaWatchWord(start >> kDmaWatchPageShift, (end - 1) >> kDmaWatchPageShift, [](size_t word, uint64_t mask) {
        if ((g_dmaWatchedPages[word].load(std::memory_order_relaxed) & mask) != mask) {
            g_dmaWatchedPages[word].fetch_or(mask, std::memory_order_release);
        }
        return false;
    });
}

bool GxDmaRangeWatched(uint32_t addr, uint32_t size) noexcept {
    // The same canonical range MarkTexObjsDirtyForRange and its neighbours compare against.
    const uint64_t start = CanonicalizeGxMainRamAddress(addr);
    const uint64_t end = start + size;
    if (size == 0 || end > kDmaWatchSpan) {
        return true;
    }
    return ForEachDmaWatchWord(start >> kDmaWatchPageShift, (end - 1) >> kDmaWatchPageShift, [](size_t word, uint64_t mask) {
        return (g_dmaWatchedPages[word].load(std::memory_order_acquire) & mask) != 0;
    });
}
