// Ported from SB3Utage commits 8778557, 6835da5, 0120981 (RE4_ env names).
// gx_dl_scan_v2.inc: GX__CallDisplayList's path with RE4_GX_SCAN_V2 on, the default. Included by
// gx_dl.cpp just before GX__CallDisplayList_80172f64, so it uses that file's helpers and, like them,
// is local to it. A file of its own so the body of GX__CallDisplayList_80172f64 stays the old path
// as it was: RE4_GX_SCAN_V2=0 runs it, and so does RE4_DL_SOFT, the reference.
//
// Aurora gets the same calls in the same order as from that body. What changes is the game thread's
// bookkeeping on a scan-cache hit, about 800 times a battle frame, where GX__CallDisplayList (2.3% of
// an OPPO A54's game thread) spent most of its time waiting on cache misses:
// - The record is split. What every hit reads (identity, write generation, flags and the arrays the
//   list indexes, each with its largest index) is one 64-byte line. The content digest, the CP writes
//   to replay and the flattened stream are in a cold record beside it that only some lists touch.
//   The old record was 480 bytes, its hot fields spread over several lines, the CP writes on the heap.
// - A hit no longer copies five 26-entry tables out of the record: the arrays are applied from the
//   short list of the ones the list uses (3-6, typically), and those loops skip the other twenty.
// - The vertex state is snapshotted before the CP writes are replayed only for the lists whose
//   interpreter fallback needs it, and that snapshot's extent is worked out once, when storing.

namespace {

// An array a list reads by index: a vertex attribute with its largest index, or an XF array
// (matrices, lights) with its largest index and the most bytes one load reads from it.
struct DlScanUse {
    uint8_t attr = 0;
    uint8_t xfBytes = 0;  // an indexed XF load reads at most 64 bytes; 0 for a vertex attribute
    uint16_t maxIdx = 0;  // indices are 8 or 16 bits wide
};

// The hot record has room for six; a list uses 3-6 vertex arrays, plus XF arrays when skinned.
constexpr uint32_t kDlScanHotUses = 6;
constexpr uint32_t kDlScanMaxUses = GX_VA_MAX_ATTR + (GX_LIGHT_ARRAY - GX_POS_MTX_ARRAY + 1);

enum : uint16_t {
    kDlScanMixedFmt = 1u << 0,        // the list draws in more than one vertex format
    kDlScanCpWrites = 1u << 1,        // it has CP writes to replay (in the cold record)
    kDlScanFlatten = 1u << 2,         // aurora is handed a flattened stream...
    kDlScanVerbatim = 1u << 3,        // ...which is the list's own bytes
    kDlScanUsesInCold = 1u << 4,      // more arrays than the hot record holds: all of them are cold
    kDlScanSnapshotDesc = 1u << 5,    // CaptureGxVertexStateForCpWrites' extent for these writes:
    kDlScanSnapshotArrays = 1u << 6,  // vtxDesc, vtxArray and the vtxAttrFmt rows in snapshotRows
    kDlScanNeedsPreState = 1u << 7,   // a CP write follows a draw or an indexed XF load
};

struct alignas(64) DlScanHot {
    uint64_t key = 0;  // the slot table holds its high half
    uint64_t layoutHash = 0;
    uint64_t writeGeneration = kDlWriteGenerationUntracked;
    uint32_t listAddr = 0;  // canonical (CanonicalizeGxMainRamAddress)
    uint32_t nbytes = 0;
    uint16_t flags = 0;
    uint8_t vtxFmt = GX_MAX_VTXFMT;
    uint8_t snapshotRows = 0;
    uint8_t vtxUses = 0;  // uses: the vertex attributes first, then the XF arrays, each in attribute order
    uint8_t xfUses = 0;
    DlScanUse uses[kDlScanHotUses];
};
static_assert(sizeof(DlScanHot) == 64, "a hit reads one cache line of its record");

// A list's VCD and VAT writes and a few array base/stride writes fit inline, on the cold record's
// first two lines.
constexpr uint32_t kDlScanInlineCpWrites = 15;

struct alignas(64) DlScanCold {
    uint32_t cpWriteCount = 0;
    DlCpWrite cpWrites[kDlScanInlineCpWrites]{};  // the first ones, in stream order
    uint64_t contentDigest = 0;
    std::vector<DlCpWrite> moreCpWrites;  // the rest
    std::vector<uint8_t> flattened;
    std::vector<DlScanUse> uses;  // every use, when kDlScanUsesInCold
};

// The scan cache's table (DlScanCacheState) with split records: a slot's record is hot[slot.index - 1]
// and cold[slot.index - 1]. Same capacity, same limits, cleared all at once the same way.
struct DlScanCacheV2State {
    std::vector<DlScanCacheState::Slot> slots = std::vector<DlScanCacheState::Slot>(kDlScanCacheSlots);
    std::vector<DlScanHot> hot = [] {
        std::vector<DlScanHot> v;
        v.reserve(kDlScanCacheMaxEntries);
        return v;
    }();
    std::vector<DlScanCold> cold = [] {
        std::vector<DlScanCold> v;
        v.reserve(kDlScanCacheMaxEntries);
        return v;
    }();
    size_t storedCommandBytes = 0;
    uint64_t clears = 0;
};

// A plain static, as DlScanCache() is: game thread only.
static DlScanCacheV2State& DlScanCacheV2() {
    static DlScanCacheV2State s_cache;
    return s_cache;
}

// Read on the first display list, after main() has applied env.txt.
static bool DlScanV2Enabled() {
    static const bool s_on = [] {
        const char* env = std::getenv("RE4_GX_SCAN_V2");
        const bool on = (env == nullptr || env[0] != '0') && std::getenv("RE4_DL_SOFT") == nullptr;
        RT_LOGF(RT_TAG_GX, "display-list scan cache v2 %s\n", on ? "on" : "off");
        return on;
    }();
    return s_on;
}

// RE4_GX_HLE_THREAD_CHECK=1: logs a display-list call from a thread other than the first caller's.
// The display-list caches (DlScanCache, DlScanCacheV2, the scan's layout cache, the flatten scratch)
// are plain statics because GX HLE runs on the game thread only; a call from elsewhere would share
// them, as it would every other piece of GX HLE state.
static void CheckGxHleThread() {
    static const bool s_check = [] {
        const char* env = std::getenv("RE4_GX_HLE_THREAD_CHECK");
        const bool on = env != nullptr && env[0] == '1';
        if (on) RT_LOGF(RT_TAG_GX, "GX HLE thread check on\n");
        return on;
    }();
    if (!s_check) {
        return;
    }
    static const std::thread::id s_owner = std::this_thread::get_id();
    const std::thread::id self = std::this_thread::get_id();
    if (self != s_owner) {
        static std::atomic<uint32_t> s_reports{0};
        if (s_reports.fetch_add(1, std::memory_order_relaxed) < 8) {
            RT_LOGF(RT_TAG_GX, "GX__CallDisplayList on thread %zx, not the game thread %zx\n",
                    std::hash<std::thread::id>{}(self), std::hash<std::thread::id>{}(s_owner));
        }
    }
}

static uint32_t DlScanCacheV2Find(const DlScanCacheV2State& cache, uint64_t key) {
    const auto tag = static_cast<uint32_t>(key >> 32);
    for (size_t i = DlScanCacheSlot(key);; i = (i + 1) & (kDlScanCacheSlots - 1)) {
        const auto& slot = cache.slots[i];
        if (slot.index == 0) {
            return 0;
        }
        if (slot.tag == tag && cache.hot[slot.index - 1].key == key) {
            return slot.index;
        }
    }
}

// ProbeDlScanCache for split records: the record (index + 1) these bytes may use, or 0. Validated the
// same way: from the hot line alone while no write notification has landed on the list, against the
// cold record's digest once one has. A hit leaves `probe`'s digest unset (nothing reads it after a
// hit); a miss leaves the digest it took there, if it took one, for the register-only cache and the
// store.
static uint32_t ProbeDlScanCacheV2(const uint8_t* list, uint32_t listAddr, uint32_t nbytes, uint64_t layoutHash,
                                   DlScanCacheProbe& probe) {
    probe.writeGeneration = GxGuestWrite::GenerationForRange(listAddr, nbytes);
    auto& cache = DlScanCacheV2();
    const uint32_t index = DlScanCacheV2Find(cache, DlScanCacheKey(listAddr, nbytes, layoutHash));
    if (index == 0) {
        return 0;
    }
    DlScanHot& hot = cache.hot[index - 1];
    const bool identityMatches = hot.listAddr == CanonicalizeGxMainRamAddress(listAddr) && hot.nbytes == nbytes &&
                                 hot.layoutHash == layoutHash;
    if (identityMatches && GxGuestWrite::CanSkipDigest(hot.writeGeneration, probe.writeGeneration)) {
        return index;
    }
    probe.contentDigest = DlContentDigest(list, nbytes);
    probe.digestValid = true;
    if (identityMatches && cache.cold[index - 1].contentDigest == probe.contentDigest) {
        // False alarm: the bump did not actually change this list.
        hot.writeGeneration = probe.writeGeneration;
        return index;
    }
    return 0;
}

static size_t DlScanColdBytes(const DlScanCold& cold) {
    return cold.flattened.size() + cold.cpWriteCount * sizeof(DlCpWrite);
}

// The extent CaptureGxVertexStateForCpWrites gives these writes, kept in the hot record.
static void SetDlScanSnapshotExtent(const std::vector<DlCpWrite>& writes, DlScanHot& hot) {
    for (const auto& write : writes) {
        const uint8_t reg = write.reg;
        if (reg == 0x50 || reg == 0x60) {
            hot.flags |= kDlScanSnapshotDesc;
        } else if (reg >= 0x70 && reg <= 0x77) {
            hot.snapshotRows |= static_cast<uint8_t>(1u << (reg - 0x70));
        } else if (reg >= 0x80 && reg <= 0x87) {
            hot.snapshotRows |= static_cast<uint8_t>(1u << (reg - 0x80));
        } else if (reg >= 0x90 && reg <= 0x97) {
            hot.snapshotRows |= static_cast<uint8_t>(1u << (reg - 0x90));
        } else if (reg >= 0xA0 && reg <= 0xBF) {
            hot.flags |= kDlScanSnapshotArrays;
        }
    }
}

// CaptureGxVertexStateForCpWrites from that stored extent, into `snapshot` (the 2.8 KB struct is not
// copied again on the way out).
static void CaptureGxVertexStateForRecord(const DlScanHot& hot, HleGxVertexStateSnapshot& snapshot) {
    snapshot.vtxAttrFmtRows = hot.snapshotRows;
    snapshot.hasVtxDesc = (hot.flags & kDlScanSnapshotDesc) != 0;
    snapshot.hasVtxArray = (hot.flags & kDlScanSnapshotArrays) != 0;
    snapshot.hasCurrentVtxFmt = false;
    if (snapshot.hasVtxDesc) {
        std::memcpy(snapshot.vtxDesc, g_hleGxState.vtxDesc, sizeof(snapshot.vtxDesc));
    }
    for (uint32_t fmt = 0; fmt < 8; ++fmt) {
        if ((snapshot.vtxAttrFmtRows & (1u << fmt)) == 0) {
            continue;
        }
        std::memcpy(snapshot.vtxAttrFmt[fmt], g_hleGxState.vtxAttrFmt[fmt], sizeof(snapshot.vtxAttrFmt[fmt]));
    }
    if (snapshot.hasVtxArray) {
        std::memcpy(snapshot.vtxArray, g_hleGxState.vtxArray, sizeof(snapshot.vtxArray));
    }
    snapshot.vtxLayoutHash = g_hleGxState.vtxLayoutHash;
    snapshot.vtxLayoutHashDirty = g_hleGxState.vtxLayoutHashDirty;
}

// StoreDlScanCache for split records. `hot` comes with its flags, format, snapshot extent and use
// counts; the identity, generation and key are filled in here.
static void StoreDlScanCacheV2(uint32_t listAddr, uint32_t nbytes, uint64_t layoutHash, uint64_t contentDigest,
                               uint64_t writeGeneration, DlScanHot hot, const DlScanUse* uses,
                               const std::vector<DlCpWrite>& cpWrites, const uint8_t* flattened,
                               uint32_t flattenedBytes) {
    auto& cache = DlScanCacheV2();
    const uint64_t key = DlScanCacheKey(listAddr, nbytes, layoutHash);
    uint32_t index = DlScanCacheV2Find(cache, key);
    size_t replacedBytes = index != 0 ? DlScanColdBytes(cache.cold[index - 1]) : 0;
    const size_t incomingBytes = static_cast<size_t>(flattenedBytes) + cpWrites.size() * sizeof(DlCpWrite);
    if ((index == 0 && cache.hot.size() >= std::min(kDlScanCacheMaxEntries, cache.hot.capacity())) ||
        cache.storedCommandBytes - replacedBytes + incomingBytes > kDlScanCacheMaxStoredBytes) {
        // Every list is scanned again after this, so how often it happens is worth seeing.
        if (++cache.clears <= 3 || cache.clears % 50 == 0) {
            RT_LOGF(RT_TAG_GX, "dl scan cache full (%zu lists, %zu KB): cleared, %llu times so far\n",
                    cache.hot.size(), cache.storedCommandBytes / 1024,
                    static_cast<unsigned long long>(cache.clears));
        }
        cache.hot.clear();
        cache.cold.clear();
        std::fill(cache.slots.begin(), cache.slots.end(), DlScanCacheState::Slot{});
        cache.storedCommandBytes = 0;
        index = 0;
        replacedBytes = 0;
    }
    hot.key = key;
    hot.layoutHash = layoutHash;
    // Sampled before the digest was taken, so a write racing the digest can only make the next call
    // digest again, never make it trust a stale record.
    hot.writeGeneration = writeGeneration;
    hot.listAddr = CanonicalizeGxMainRamAddress(listAddr);
    hot.nbytes = nbytes;
    DlScanCold cold;
    cold.contentDigest = contentDigest;
    cold.cpWriteCount = static_cast<uint32_t>(cpWrites.size());
    for (size_t i = 0; i < cpWrites.size(); ++i) {
        if (i < kDlScanInlineCpWrites) {
            cold.cpWrites[i] = cpWrites[i];
        } else {
            cold.moreCpWrites.push_back(cpWrites[i]);
        }
    }
    if (flattened != nullptr && flattenedBytes != 0) {
        cold.flattened.assign(flattened, flattened + flattenedBytes);
    }
    const uint32_t useCount = static_cast<uint32_t>(hot.vtxUses) + hot.xfUses;
    if (useCount <= kDlScanHotUses) {
        std::copy_n(uses, useCount, hot.uses);
    } else {
        hot.flags |= kDlScanUsesInCold;
        cold.uses.assign(uses, uses + useCount);
    }
    if (index != 0) {
        cache.hot[index - 1] = hot;
        cache.cold[index - 1] = std::move(cold);
    } else {
        cache.hot.push_back(hot);
        cache.cold.push_back(std::move(cold));
        size_t i = DlScanCacheSlot(key);
        while (cache.slots[i].index != 0) {
            i = (i + 1) & (kDlScanCacheSlots - 1);
        }
        cache.slots[i] = DlScanCacheState::Slot{static_cast<uint32_t>(key >> 32),
                                                static_cast<uint32_t>(cache.hot.size())};
    }
    cache.storedCommandBytes += incomingBytes;
    cache.storedCommandBytes -= replacedBytes;
}

// The copies packed for the GX thread (see the flicker history above ApplyAuroraArraysForDisplayList)
// go into one arena (RE4_GX_ARENA, on unless 0): kDlArenaSegments segments of 64 KiB, filled front
// to back, a pack at the end of the segment being filled. Only moving on to the next segment can wait
// for the GX thread: a segment keeps the stream mark after the last list that used it, set the way
// the slots' fences are (at the next call, once that list is queued). The slot ring it replaces
// looked up a slot per pack last used ~512 packs earlier, cold (22% of
// ApplyAuroraArraysForDisplayList's samples on an OPPO A54, at its fence), then its bytes on the heap.
// A battle packs a few hundred arrays of up to 256 bytes a frame, so 2 MB is many frames of them.
constexpr uint32_t kDlArenaSegmentBytes = 64u * 1024u;
constexpr uint32_t kDlArenaSegments = 32;
// A call packs at most one array an attribute, each within a segment, so it does not come back
// around to a segment it is still filling (AllocateDlArena refuses to, all the same).
static_assert(kDlArenaSegments > GX_VA_MAX_ATTR + 1, "a call's packs fit the arena");

struct DlPackedArena {
    std::unique_ptr<uint8_t[]> storage;
    uint8_t* bytes = nullptr;  // storage's first 64-byte boundary
    uint32_t segment = 0;      // the one being filled
    uint32_t used = 0;         // bytes taken in it
    std::array<uint64_t, kDlArenaSegments> fence{};  // stream mark to reach before refilling
    uint32_t pending = 0;  // a bit for each segment packed into since the last stream mark
};

// Room for `bytes` in the arena, or nullptr when they do not fit a segment (the caller uses the slot
// ring). 64-byte aligned, so the GX thread reading one pack and the game thread writing the next never
// share a cache line. Never at `avoid`: aurora keeps an attribute's upload for the rest of the frame
// while its array pointer stays the same (AttrArray::cachedRange), so a pack must not land where that
// attribute's array already is, which after a lap of the arena it could.
static uint8_t* AllocateDlArena(DlPackedArena& arena, uint32_t bytes, const void* avoid, bool gxThread) {
    const uint32_t need = (bytes + 63u) & ~63u;
    if (need == 0 || need > kDlArenaSegmentBytes) {
        return nullptr;
    }
    if (arena.bytes == nullptr) {
        arena.storage.reset(new uint8_t[size_t{kDlArenaSegments} * kDlArenaSegmentBytes + 63u]);
        const auto base = reinterpret_cast<uintptr_t>(arena.storage.get());
        arena.bytes = arena.storage.get() + (((base + 63u) & ~uintptr_t{63}) - base);
    }
    for (;;) {
        if (arena.used + need > kDlArenaSegmentBytes) {
            const uint32_t next = (arena.segment + 1) % kDlArenaSegments;
            if ((arena.pending & (1u << next)) != 0) {
                return nullptr;  // packed into by this call: its list is not even queued yet
            }
            if (arena.fence[next] != 0) {
                if (!AuroraGxThreadMarkReached(arena.fence[next])) {
                    ++g_gxHleCounters.arrayPackWaits;
                    AuroraGxThreadWaitMark(arena.fence[next]);
                }
                arena.fence[next] = 0;
            }
            arena.segment = next;
            arena.used = 0;
        }
        uint8_t* p = arena.bytes + size_t{arena.segment} * kDlArenaSegmentBytes + arena.used;
        arena.used += need;
        if (gxThread) {
            arena.pending |= 1u << arena.segment;
        }
        if (p != avoid) {
            return p;
        }
    }
}

// ApplyAuroraArraysForDisplayList over the vertex arrays a list uses (in attribute order) instead of
// all 26 attributes: the same checks, the same packs and GXSetArray calls in the same order.
static bool ApplyAuroraArraysForUses(const DlScanUse* uses, uint32_t useCount, GXVtxFmt vtxfmt) {
    // Read on the first display list that draws, after main() has applied env.txt.
    static const bool s_useArena = [] {
        const char* env = std::getenv("RE4_GX_ARENA");
        const bool on = env == nullptr || env[0] != '0';
        RT_LOGF(RT_TAG_GX, "packed-array arena %s\n", on ? "on" : "off");
        return on;
    }();
    static DlPackedArena s_arena;
    // The slot ring of ApplyAuroraArraysForDisplayList, its own copy: with the arena off, and for a
    // pack larger than an arena segment.
    constexpr uint32_t kPackedSlots = 512;
    struct PackedSlot {
        std::vector<uint8_t> bytes;
        uint64_t fence = 0;
    };
    static std::array<std::array<PackedSlot, kPackedSlots>, GX_VA_MAX_ATTR> s_packedArrays;
    static std::array<uint32_t, GX_VA_MAX_ATTR> s_packedArrayCursor{};
    static const bool s_gxThread = AuroraGxThreadEnabled();
    static std::array<uint64_t*, GX_VA_MAX_ATTR> s_packedPending{};
    static bool s_anyPackedPending = false;
    // One stream mark covers both: the previous call's list has been queued by now.
    if (s_anyPackedPending || s_arena.pending != 0) {
        const uint64_t fence = AuroraGxThreadMark();
        for (auto& pending : s_packedPending) {
            if (pending != nullptr) *pending = fence;
            pending = nullptr;
        }
        s_anyPackedPending = false;
        for (uint32_t segment = 0; segment < kDlArenaSegments; ++segment) {
            if ((s_arena.pending & (1u << segment)) != 0) s_arena.fence[segment] = fence;
        }
        s_arena.pending = 0;
    }
    bool ok = true;
    if (vtxfmt >= GX_MAX_VTXFMT) {
        vtxfmt = g_hleGxState.currentVtxFmt;
    }
    for (uint32_t i = 0; i < useCount; ++i) {
        const int attr = uses[i].attr;
        const GXAttrType type = g_hleGxState.vtxDesc[attr];
        // A vertex array the scan saw indexed is applied whatever the descriptor now says
        // (ApplySeenIndexedArrays, gx_dl.cpp); an XF array (xfBytes) as before.
        if (type != GX_INDEX8 && type != GX_INDEX16 && (uses[i].xfBytes != 0 || !ApplySeenIndexedArrays())) continue;
        const auto& arr = g_hleGxState.vtxArray[attr];
        if (arr.base == 0 || arr.stride == 0) { ok = false; continue; }
        const uint32_t count = static_cast<uint32_t>(uses[i].maxIdx) + 1u;
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        const uint32_t elemSize = GetIndexedAttrElementSizeBytes(gxAttr, fmt);
        if (elemSize == 0) {
            ok = false;
            continue;
        }
        const uint32_t span = (count > 0) ? (static_cast<uint32_t>((count - 1u) * arr.stride) + elemSize) : 0u;
        static const uint32_t kSnapshotMaxBytes = [] {
            const char* env = std::getenv("RE4_GX_SNAPSHOT_BYTES");
            return env != nullptr ? static_cast<uint32_t>(std::max(0, std::atoi(env))) : 256u;
        }();
        const bool needsPack = arr.stride > 0xffu || (s_gxThread && span <= kSnapshotMaxBytes);
        if (!Memory::Contains(arr.base, span)) {
            ok = false;
            continue;
        }
        const uint8_t* hostPtr = static_cast<const uint8_t*>(GuestToHostPtr(arr.base, span));
        if (!hostPtr) {
            ok = false;
            continue;
        }
        if (VPosDiagEnabled()) {
            RecordIndexedArrayDiag(gxAttr, fmt, arr, count);
        }
        if (!needsPack) {
            ApplyAuroraArrayIfChanged(gxAttr, hostPtr, span, static_cast<uint8_t>(arr.stride));
            continue;
        }
        if (s_useArena) {
            // The same bytes PackIndexedAttrData would make, written in place.
            const uint32_t packedBytes = count * elemSize;
            if (uint8_t* packed = AllocateDlArena(s_arena, packedBytes, s_appliedArrays[attr].data, s_gxThread)) {
                ++g_gxHleCounters.arrayPacks;
                for (uint32_t k = 0; k < count; ++k) {
                    std::memcpy(packed + size_t{k} * elemSize, hostPtr + size_t{k} * arr.stride, elemSize);
                }
                ApplyAuroraArrayIfChanged(gxAttr, packed, packedBytes, static_cast<uint8_t>(elemSize));
                continue;
            }
        }
        auto& slot = s_packedArrays[attr][++s_packedArrayCursor[attr] % (s_gxThread ? kPackedSlots : 2u)];
        if (slot.fence != 0) {
            if (!AuroraGxThreadMarkReached(slot.fence)) {
                ++g_gxHleCounters.arrayPackWaits;
                AuroraGxThreadWaitMark(slot.fence);
            }
            slot.fence = 0;
        }
        auto& packed = slot.bytes;
        ++g_gxHleCounters.arrayPacks;
        if (!PackIndexedAttrData(hostPtr, arr.stride, count, elemSize, packed)) {
            ok = false;
            continue;
        }
        ApplyAuroraArrayIfChanged(gxAttr, packed.data(), static_cast<uint32_t>(packed.size()),
                                  static_cast<uint8_t>(elemSize));
        if (s_gxThread) {
            s_packedPending[attr] = &slot.fence;
            s_anyPackedPending = true;
        }
    }
    return ok;
}

// ApplyAuroraIndexedXFArraysForDisplayList over the XF arrays a list loads from (in attribute order).
static bool ApplyAuroraIndexedXFArraysForUses(const DlScanUse* uses, uint32_t useCount) {
    constexpr uint32_t kXfPackedSlots = 256;
    constexpr int kNumXfAttrs = GX_LIGHT_ARRAY - GX_POS_MTX_ARRAY + 1;
    struct XfPackedSlot {
        std::vector<uint8_t> bytes;
        uint64_t fence = 0;
        uint32_t guestBase = 0;
        uint32_t stride = 0;
    };
    static std::array<std::array<XfPackedSlot, kXfPackedSlots>, kNumXfAttrs> s_xfPackedArrays;
    static std::array<uint32_t, kNumXfAttrs> s_xfPackedCursor{};
    static const bool s_gxThread = AuroraGxThreadEnabled();
    static std::array<uint64_t*, kNumXfAttrs> s_xfPackedPending{};
    static bool s_anyXfPackedPending = false;
    if (s_anyXfPackedPending) {
        const uint64_t fence = AuroraGxThreadMark();
        for (auto& pending : s_xfPackedPending) {
            if (pending != nullptr) *pending = fence;
            pending = nullptr;
        }
        s_anyXfPackedPending = false;
    }

    bool ok = true;
    for (uint32_t i = 0; i < useCount; ++i) {
        const int attr = uses[i].attr;
        const auto& arr = g_hleGxState.vtxArray[attr];
        const uint32_t bytes = uses[i].xfBytes;
        if (arr.base == 0 || arr.stride == 0 || bytes == 0) {
            ok = false;
            continue;
        }
        const uint32_t span = static_cast<uint32_t>(uses[i].maxIdx) * arr.stride + bytes;
        if (!Memory::Contains(arr.base, span)) {
            ok = false;
            continue;
        }
        const uint8_t* hostPtr = static_cast<const uint8_t*>(GuestToHostPtr(arr.base, span));
        if (!hostPtr) {
            ok = false;
            continue;
        }
        if (s_gxThread) {
            const int xfIdx = attr - GX_POS_MTX_ARRAY;
            auto& curSlot = s_xfPackedArrays[xfIdx][s_xfPackedCursor[xfIdx] % kXfPackedSlots];
            // Submeshes of a character often share the same unchanged bone matrix palette across
            // consecutive display lists. Reuse the current snapshot if its prefix still matches.
            if (curSlot.guestBase == arr.base && curSlot.stride == arr.stride &&
                curSlot.bytes.size() >= span &&
                std::memcmp(curSlot.bytes.data(), hostPtr, span) == 0) {
                ApplyAuroraArrayIfChanged(static_cast<GXAttr>(attr), curSlot.bytes.data(),
                                          static_cast<uint32_t>(curSlot.bytes.size()),
                                          static_cast<uint8_t>(arr.stride));
                s_xfPackedPending[xfIdx] = &curSlot.fence;
                s_anyXfPackedPending = true;
                continue;
            }
            auto& slot = s_xfPackedArrays[xfIdx][++s_xfPackedCursor[xfIdx] % kXfPackedSlots];
            if (slot.fence != 0) {
                if (!AuroraGxThreadMarkReached(slot.fence)) {
                    ++g_gxHleCounters.arrayPackWaits;
                    AuroraGxThreadWaitMark(slot.fence);
                }
                slot.fence = 0;
            }
            ++g_gxHleCounters.xfArrayCopies;
            slot.bytes.assign(hostPtr, hostPtr + span);
            slot.guestBase = arr.base;
            slot.stride = arr.stride;
            ApplyAuroraArrayIfChanged(static_cast<GXAttr>(attr), slot.bytes.data(), span,
                                      static_cast<uint8_t>(arr.stride));
            s_xfPackedPending[xfIdx] = &slot.fence;
            s_anyXfPackedPending = true;
            continue;
        }
        ApplyAuroraArrayIfChanged(static_cast<GXAttr>(attr), hostPtr, span, static_cast<uint8_t>(arr.stride));
    }
    return ok;
}

// Publishes the vertex state and arrays a list needs and hands it to aurora; false when an array
// cannot be applied (the caller then interprets the list). As the tail of GX__CallDisplayList_80172f64.
static bool SubmitScannedDisplayListV2(const uint8_t* stream, uint32_t streamBytes, GXVtxFmt dlVtxFmt,
                                       bool dlVtxFmtMixed, const DlScanUse* uses, uint32_t vtxUses,
                                       uint32_t xfUses) {
    ApplyAuroraVtxDesc();
    ApplyAuroraVtxAttrFmtForDisplayList(dlVtxFmt, dlVtxFmtMixed);
    const bool arraysOk = ApplyAuroraArraysForUses(uses, vtxUses, dlVtxFmt);
    const bool xfOk = ApplyAuroraIndexedXFArraysForUses(uses + vtxUses, xfUses);
    if (!arraysOk || !xfOk) {
        return false;
    }
    EnsureAuroraFrameActive();
    GXMarkFrameWork();
    GXCallDisplayList(stream, streamBytes);
    SyncAppliedVtxStateFromHleReal();
    return true;
}

// The interpreter fallback, from the state before the list (when one was snapshotted).
static void InterpretDisplayListV2(const uint8_t* list, uint32_t nbytes, const HleGxVertexStateSnapshot* stateBefore) {
    if (stateBefore != nullptr) {
        RestoreGxVertexState(*stateBefore);
    }
    EnsureAuroraFrameActive();
    GXMarkFrameWork();
    InvalidateAppliedAuroraState();
    ParseDisplayList(list, nbytes);
    InvalidateAppliedAuroraState();
}

// A scan-cache hit. The cached path of GX__CallDisplayList_80172f64, from the split record.
static void CallCachedDisplayListV2(const uint8_t* list, uint32_t nbytes, uint32_t index) {
    auto& cache = DlScanCacheV2();
    const DlScanHot& hot = cache.hot[index - 1];
    const DlScanCold& cold = cache.cold[index - 1];  // read only where a flag says so
    const uint16_t flags = hot.flags;
    const auto dlVtxFmt = static_cast<GXVtxFmt>(hot.vtxFmt);
    const bool dlVtxFmtMixed = (flags & kDlScanMixedFmt) != 0;
    const uint32_t vtxUses = hot.vtxUses;
    const uint32_t xfUses = hot.xfUses;
    // Copied out (a few bytes, from the line just read): applying the arrays can wait for the GX
    // thread, and nothing below should depend on the cache staying as it is meanwhile.
    DlScanUse uses[kDlScanMaxUses];
    std::copy_n((flags & kDlScanUsesInCold) != 0 ? cold.uses.data() : hot.uses, vtxUses + xfUses, uses);

    // A scan/flatten only mutates HLE vertex state through the CP writes embedded in the list.
    // Replaying the recorded writes in stream order lands g_hleGxState exactly where the uncached path
    // would have left it. The snapshot is for the fallback: interpreting the list from the state the
    // writes leave decodes it the same as from the state before them unless a write follows a
    // command that reads that state (a draw, an indexed XF load), and the writes are applied again on
    // the way, leaving the same state behind.
    HleGxVertexStateSnapshot stateBefore;
    bool haveStateBefore = false;
    if ((flags & kDlScanCpWrites) != 0) {
        if ((flags & kDlScanNeedsPreState) != 0) {
            CaptureGxVertexStateForRecord(hot, stateBefore);
            haveStateBefore = true;
        }
        const uint32_t inlineCount = std::min(cold.cpWriteCount, kDlScanInlineCpWrites);
        for (uint32_t i = 0; i < inlineCount; ++i) {
            ApplyCpRegWrite(cold.cpWrites[i].reg, cold.cpWrites[i].value);
        }
        for (const auto& write : cold.moreCpWrites) {
            ApplyCpRegWrite(write.reg, write.value);
        }
    }

    const uint8_t* stream = list;
    uint32_t streamBytes = nbytes;
    if ((flags & kDlScanFlatten) != 0 && (flags & kDlScanVerbatim) == 0) {
        stream = cold.flattened.data();
        streamBytes = static_cast<uint32_t>(cold.flattened.size());
    }
    if (stream != nullptr && streamBytes != 0 &&
        SubmitScannedDisplayListV2(stream, streamBytes, dlVtxFmt, dlVtxFmtMixed, uses, vtxUses, xfUses)) {
        return;
    }
    InterpretDisplayListV2(list, nbytes, haveStateBefore ? &stateBefore : nullptr);
}

// GX__CallDisplayList_80172f64's body with split records; `list` is the host pointer to the guest list.
static void CallDisplayListV2(const uint8_t* list, uint32_t listAddr, uint32_t nbytes) {
    const bool allowScanCache = nbytes <= kDlScanCacheMaxEntryBytes;
    const uint64_t scanLayoutHash = allowScanCache ? HashScanLayoutState() : 0;
    // The digest is computed lazily inside the probe, as on the old path.
    DlScanCacheProbe probe{};
    const uint32_t hit = allowScanCache ? ProbeDlScanCacheV2(list, listAddr, nbytes, scanLayoutHash, probe) : 0;
    g_gxHleCounters.dlCacheHits += hit != 0;

    // Records are stored only for lists that may draw, so a hit needs no DisplayListMayContainDraw.
    if (hit == 0) {
        // The register-only cache (DlRegisterOnlyEntry), exactly as on the old path.
        static const bool s_cacheRegisterOnly = [] {
            const char* env = std::getenv("RE4_DL_CACHE_REGONLY");
            const bool on = (env == nullptr || env[0] != '0') && std::getenv("RE4_DL_SOFT") == nullptr;
            RT_LOGF(RT_TAG_GX, "register-only display-list cache %s\n", on ? "on" : "off");
            return on;
        }();
        const bool useRegisterOnlyCache = s_cacheRegisterOnly && allowScanCache;
        const bool registerOnlyHit =
            useRegisterOnlyCache && ProbeDlRegisterOnlyCache(list, listAddr, nbytes, probe);
        bool hasNestedDl = false;
        const bool mayContainDraw = !registerOnlyHit && DisplayListMayContainDraw(list, nbytes, &hasNestedDl);
        if (!mayContainDraw) {
            if (registerOnlyHit) {
                ++g_gxHleCounters.dlRegisterOnlyHits;
            } else {
                ++g_gxHleCounters.dlRegisterOnlyWalks;
                const bool cacheable = allowScanCache && !hasNestedDl;
                g_gxHleCounters.dlRegisterOnlyUncacheable += !cacheable;
                if (useRegisterOnlyCache && cacheable) {
                    StoreDlRegisterOnly(listAddr, nbytes,
                                        probe.digestValid ? probe.contentDigest : DlContentDigest(list, nbytes),
                                        probe.writeGeneration);
                }
            }
            EnsureAuroraFrameActive();
            GXMarkFrameWork();
            GXCallDisplayList(list, nbytes);
            // The republish is required even for register-only lists (see the old path).
            SyncAppliedVtxStateFromHleReal();
            return;
        }
    }
    if (VPosDiagEnabled() && g_hleGxState.vtxDesc[GX_VA_POS] == GX_INDEX16) {
        LogDlWalkOnce(listAddr, list, nbytes);
    }
    if (hit != 0) {
        CallCachedDisplayListV2(list, nbytes, hit);
        return;
    }

    std::array<uint32_t, GX_VA_MAX_ATTR> maxIdx{};
    std::array<bool, GX_VA_MAX_ATTR> sawIdx{};
    std::array<uint32_t, GX_VA_MAX_ATTR> maxXfIdx{};
    std::array<uint32_t, GX_VA_MAX_ATTR> maxXfBytes{};
    std::array<bool, GX_VA_MAX_ATTR> sawXfIdx{};
    GXVtxFmt dlVtxFmt = GX_MAX_VTXFMT;
    bool dlVtxFmtMixed = false;
    bool dlHasNestedDl = false;
    bool dlHasArrayStateWrites = false;
    bool dlHasCpWrites = false;
    uint8_t readOrder = 0;
    std::vector<DlCpWrite> cpWrites{};
    // The scan discovers the list's CP writes as it walks, so the snapshot cannot be narrowed here.
    const HleGxVertexStateSnapshot stateBeforeScan = CaptureGxVertexState();
    const bool scanOk = ScanDisplayListMaxIndices(list, nbytes, maxIdx, sawIdx, maxXfIdx, maxXfBytes, sawXfIdx,
                                                  &dlVtxFmt, &dlVtxFmtMixed, &dlHasNestedDl,
                                                  &dlHasArrayStateWrites, &dlHasCpWrites, &cpWrites, &readOrder);
    const bool needsFlatten = dlHasNestedDl || dlHasArrayStateWrites || dlHasCpWrites;
    bool flattenOk = false;
    bool flattenVerbatim = true;
    const uint8_t* stream = nullptr;
    uint32_t streamBytes = 0;
    auto& flattened = FlattenDisplayListScratch();
    if (needsFlatten) {
        RestoreGxVertexState(stateBeforeScan);
        flattened.clear();
        flattenOk = FlattenDisplayListForAurora(list, nbytes, flattened, dlHasArrayStateWrites, &flattenVerbatim);
        if (flattenOk) {
            stream = flattenVerbatim ? list : flattened.data();
            streamBytes = flattenVerbatim ? nbytes : static_cast<uint32_t>(flattened.size());
        }
    } else {
        stream = list;
        streamBytes = nbytes;
    }

    DlScanUse uses[kDlScanMaxUses];
    uint32_t vtxUses = 0;
    for (int attr = 0; attr < GX_VA_MAX_ATTR; ++attr) {
        if (sawIdx[attr]) {
            uses[vtxUses++] = DlScanUse{static_cast<uint8_t>(attr), 0, static_cast<uint16_t>(maxIdx[attr])};
        }
    }
    uint32_t xfUses = 0;
    for (int attr = GX_POS_MTX_ARRAY; attr <= GX_LIGHT_ARRAY; ++attr) {
        if (sawXfIdx[attr]) {
            uses[vtxUses + xfUses++] = DlScanUse{static_cast<uint8_t>(attr), static_cast<uint8_t>(maxXfBytes[attr]),
                                                 static_cast<uint16_t>(maxXfIdx[attr])};
        }
    }

    // Nested lists stay uncached: the digest only covers the outer list, so a rewritten callee would
    // go undetected. Everything else is cacheable since the scan/flatten are pure functions of the
    // list bytes and the layout-hash cache key.
    if (allowScanCache && scanOk && !dlHasNestedDl && (!needsFlatten || flattenOk)) {
        DlScanHot hot{};
        hot.flags = static_cast<uint16_t>((dlVtxFmtMixed ? kDlScanMixedFmt : 0) | (dlHasCpWrites ? kDlScanCpWrites : 0) |
                                          (needsFlatten ? kDlScanFlatten : 0) | (flattenVerbatim ? kDlScanVerbatim : 0) |
                                          ((readOrder & kDlScanCpWriteAfterRead) != 0 ? kDlScanNeedsPreState : 0));
        hot.vtxFmt = static_cast<uint8_t>(dlVtxFmt);
        hot.vtxUses = static_cast<uint8_t>(vtxUses);
        hot.xfUses = static_cast<uint8_t>(xfUses);
        SetDlScanSnapshotExtent(cpWrites, hot);
        const bool storeFlattened = needsFlatten && flattenOk && !flattenVerbatim;
        const uint64_t contentDigest = probe.digestValid ? probe.contentDigest : DlContentDigest(list, nbytes);
        StoreDlScanCacheV2(listAddr, nbytes, scanLayoutHash, contentDigest, probe.writeGeneration, hot, uses,
                           cpWrites, storeFlattened ? flattened.data() : nullptr,
                           storeFlattened ? static_cast<uint32_t>(flattened.size()) : 0u);
    }

    if (scanOk && stream != nullptr && streamBytes != 0 &&
        SubmitScannedDisplayListV2(stream, streamBytes, dlVtxFmt, dlVtxFmtMixed, uses, vtxUses, xfUses)) {
        return;
    }
    InterpretDisplayListV2(list, nbytes, &stateBeforeScan);
}

} // namespace
