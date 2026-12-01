#include "gx_internal.h"
#include "gx_stream_common.h"
#include "gx_cp_decode.h"
#include "isa/big_endian.h"
#include "memory_access.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <unordered_map>

// The display-list scan cache validates a cached scan against the live guest
// bytes with a 64-bit XXH3 digest (see GxDisplayListScanCache::CanReuse).
#include <xxhash.h>

extern "C" bool AuroraGxThreadEnabled();
extern "C" uint64_t AuroraGxVtxDescStamp();
extern "C" uint64_t AuroraGxThreadMark();
extern "C" uint64_t AuroraGxThreadMarkLazy();
extern "C" void AuroraGxThreadWaitMark(uint64_t ticket);
extern "C" bool AuroraGxThreadMarkReached(uint64_t ticket);

namespace aurora::gx::fifo {
bool in_display_list();
bool submit_raw_draw(GXPrimitive prim, GXVtxFmt fmt, const uint8_t* vertices, uint16_t vtxCount,
                     uint32_t vertexBytes);
}

namespace {

// Opcode constants and the stream helpers this file shares with gx_fifo.cpp /
// gx_vertex.cpp; see gx_stream_common.h.
using namespace GxCmd;
using namespace GxStream;
using GxCpDecode::ApplyCpRegWrite;
using GxCpDecode::SameVtxAttrFmt;

// Small display lists dominate the in-race call count. Cache them as well, but
// cap both individual entries and aggregate copied command bytes so malformed
// guest input cannot turn this optimization into unbounded host allocation.
constexpr uint32_t kDlScanCacheMaxEntryBytes = 64u * 1024u;
constexpr size_t kDlScanCacheMaxEntries = 8192;
constexpr size_t kDlScanCacheMaxStoredBytes = 8u * 1024u * 1024u;

// Display-list write tracking (audit F6a): re-digesting every list every call is the
// costliest step of GX__CallDisplayList, and wasted on BRRES shape lists that are written
// once at load and never touched again.
constexpr uint64_t kDlWriteGenerationUntracked = GxGuestWrite::kUntracked;

// Byte footprint of one vertex of the currently configured layout. Indexed attributes are
// sized before the matrix-attribute check here (unlike BuildScanVertexLayout), but a
// GX_INDEX16 matrix attribute is impossible on real hardware so both are unreachable.
static uint32_t CalcDLVertexSize(GXVtxFmt vtxfmt) {
    uint32_t size = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = g_hleGxState.vtxDesc[attr];
        if (type == GX_NONE) continue;
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        if (type == GX_INDEX8) size += (attr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
        else if (type == GX_INDEX16) size += ((attr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u) * 2u;
        else if (type == GX_DIRECT) {
            size += DirectAttrByteSize(static_cast<GXAttr>(attr), fmt, /*matrixAttrIsOneByte=*/true,
                                       /*fallbackComps=*/0u);
        }
    }
    return size;
}

static void ApplyAuroraVtxDesc();
static void ApplyAuroraVtxAttrFmtForDisplayList(GXVtxFmt fmt, bool mixed);
static void SyncAppliedVtxStateFromHleReal();
static void SubmitLytDrawPacket(const uint8_t* packet, uint32_t packetBytes);

static inline uint8_t ScaleLytAlpha(uint8_t alpha, uint32_t modulate) {
    const int32_t product = static_cast<int32_t>(alpha) * static_cast<int32_t>(modulate & 0xFFu);
    const int32_t magic = static_cast<int32_t>(0x80808081u);
    int32_t quotient = static_cast<int32_t>((static_cast<int64_t>(magic) * product) >> 32);
    quotient = static_cast<int32_t>(quotient + product) >> 7;
    quotient += (static_cast<uint32_t>(quotient) >> 31);
    return static_cast<uint8_t>(quotient);
}

static inline uint32_t ReadLytColor(uint32_t colorAddr, int index) {
    return Memory::Read32(colorAddr + static_cast<uint32_t>(index * 4));
}

static inline uint32_t ReadModulatedLytColor(uint32_t colorAddr, int index, uint32_t alpha) {
    const uint32_t addr = colorAddr + static_cast<uint32_t>(index * 4);
    const uint8_t r = Memory::Read8(addr);
    const uint8_t g = Memory::Read8(addr + 1);
    const uint8_t b = Memory::Read8(addr + 2);
    uint8_t a = Memory::Read8(addr + 3);
    if ((alpha & 0xFFu) != 0xFFu) {
        a = ScaleLytAlpha(a, alpha);
    }
    return (static_cast<uint32_t>(r) << 24) |
           (static_cast<uint32_t>(g) << 16) |
           (static_cast<uint32_t>(b) << 8) |
           static_cast<uint32_t>(a);
}

static inline void AppendLytTexCoords(uint8_t* packet, uint32_t& pos, uint32_t texCoordAddr,
                                      int texCoordCount, uint32_t cornerOffset) {
    if (texCoordCount <= 0) {
        return;
    }
    for (int i = 0; i < texCoordCount; ++i) {
        const uint32_t coordAddr = texCoordAddr + static_cast<uint32_t>(i * 32) + cornerOffset;
        BigEndian::AppendFloat32(packet, pos, Memory::ReadFloat32(coordAddr));
        BigEndian::AppendFloat32(packet, pos, Memory::ReadFloat32(coordAddr + 4));
    }
}

static inline void AppendLytQuadVertex(uint8_t* packet, uint32_t& pos, float x, float y,
                                       uint32_t texCoordAddr, int texCoordCount,
                                       uint32_t cornerOffset, const uint32_t* colors, int colorIndex) {
    BigEndian::AppendFloat32(packet, pos, x);
    BigEndian::AppendFloat32(packet, pos, y);
    if (colors) {
        BigEndian::Append32(packet, pos, colors[colorIndex]);
    }
    AppendLytTexCoords(packet, pos, texCoordAddr, texCoordCount, cornerOffset);
}

// The four corners of an nw4r::lyt quad, in the order GX_QUADS expects, with
// each corner's texcoord byte offset and colour index. The winding order is
// load-bearing and both emit paths below share this one copy of it.
static inline void AppendLytQuadVertices(uint8_t* packet, uint32_t& pos, float x0, float y0,
                                         float x1, float y1, uint32_t texCoordAddr,
                                         int texCoordCount, const uint32_t* colors) {
    AppendLytQuadVertex(packet, pos, x0, y0, texCoordAddr, texCoordCount, 0, colors, 0);
    AppendLytQuadVertex(packet, pos, x1, y0, texCoordAddr, texCoordCount, 8, colors, 1);
    AppendLytQuadVertex(packet, pos, x1, y1, texCoordAddr, texCoordCount, 24, colors, 3);
    AppendLytQuadVertex(packet, pos, x0, y1, texCoordAddr, texCoordCount, 16, colors, 2);
}

static bool CanSubmitLytDrawDirect(int texCoordCount, const uint32_t* colors) {
    if (texCoordCount < 0 || texCoordCount > 8) {
        return false;
    }
    const auto& posFmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][GX_VA_POS];
    if (g_hleGxState.vtxDesc[GX_VA_POS] != GX_DIRECT ||
        posFmt.cnt != GX_POS_XY ||
        posFmt.type != GX_F32) {
        return false;
    }

    const bool hasColors = colors != nullptr;
    const auto& clrFmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][GX_VA_CLR0];
    if (hasColors) {
        if (g_hleGxState.vtxDesc[GX_VA_CLR0] != GX_DIRECT ||
            clrFmt.cnt != GX_CLR_RGBA ||
            clrFmt.type != GX_RGBA8) {
            return false;
        }
    } else if (g_hleGxState.vtxDesc[GX_VA_CLR0] != GX_NONE) {
        return false;
    }

    if (g_hleGxState.vtxDesc[GX_VA_NRM] != GX_NONE ||
        g_hleGxState.vtxDesc[GX_VA_CLR1] != GX_NONE) {
        return false;
    }

    for (int attr = GX_VA_PNMTXIDX; attr <= GX_VA_TEX7MTXIDX; ++attr) {
        if (g_hleGxState.vtxDesc[attr] != GX_NONE) {
            return false;
        }
    }

    for (int i = 0; i < 8; ++i) {
        const GXAttr attr = static_cast<GXAttr>(GX_VA_TEX0 + i);
        const auto& fmt = g_hleGxState.vtxAttrFmt[GX_VTXFMT0][attr];
        if (i < texCoordCount) {
            if (g_hleGxState.vtxDesc[attr] != GX_DIRECT ||
                fmt.cnt != GX_TEX_ST ||
                fmt.type != GX_F32) {
                return false;
            }
        } else if (g_hleGxState.vtxDesc[attr] != GX_NONE) {
            return false;
        }
    }

    return true;
}

static bool SubmitLytDrawDirect(float x0, float y0, float x1, float y1, int texCoordCount,
                                uint32_t texCoordAddr, const uint32_t* colors) {
    if (!CanSubmitLytDrawDirect(texCoordCount, colors)) {
        return false;
    }


    EnsureAuroraFrameActive();

    ApplyAuroraVtxDesc();

    ApplyAuroraVtxAttrFmtForDisplayList(GX_VTXFMT0, false);

    EnsureDefaultGxAlphaCompare();


    std::array<uint8_t, 4u * (8u + 4u + 8u * 8u)> vertices{};
    uint32_t pos = 0;
    AppendLytQuadVertices(vertices.data(), pos, x0, y0, x1, y1, texCoordAddr, texCoordCount, colors);

    if (!aurora::gx::fifo::submit_raw_draw(GX_QUADS, GX_VTXFMT0, vertices.data(), 4, pos)) {
        return false;
    }
    GXMarkFrameWork();

    SyncAppliedVtxStateFromHleReal();
    return true;
}

static inline void EmitLytDrawQuad(uint32_t posAddr, uint32_t sizeAddr, int texCoordCount,
                                   uint32_t texCoordAddr, const uint32_t* colors) {
    const float x0 = Memory::ReadFloat32(posAddr);
    const float y0 = Memory::ReadFloat32(posAddr + 4);
    // The casts pin the arithmetic to PPC single precision regardless of the
    // host's FLT_EVAL_METHOD.
    const float x1 = static_cast<float>(x0 + Memory::ReadFloat32(sizeAddr));
    const float y1 = static_cast<float>(y0 - Memory::ReadFloat32(sizeAddr + 4));

    if (SubmitLytDrawDirect(x0, y0, x1, y1, texCoordCount, texCoordAddr, colors)) {
        return;
    }

    // GX has exactly 8 texture coordinates, so nw4r::lyt cannot ask for more.
    // The fixed packet buffer below is sized for that maximum; bail rather than
    // overrun it if the guest ever hands us something else.
    if (texCoordCount > 8) {
        return;
    }

    std::array<uint8_t, 3u + 4u * (8u + 4u + 8u * 8u)> packet{};
    uint32_t pos = 0;
    packet[pos++] = GX_DRAW_QUADS_CMD | GX_VTXFMT0;
    BigEndian::Append16(packet.data(), pos, 4);
    AppendLytQuadVertices(packet.data(), pos, x0, y0, x1, y1, texCoordAddr, texCoordCount, colors);
    SubmitLytDrawPacket(packet.data(), pos);
}

static uint32_t SubmitDLVertex(const uint8_t* ptr, GXVtxFmt vtxfmt, const GXAttrType* sourceVtxDesc) {
    uint32_t offset = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = sourceVtxDesc[attr]; if (type == GX_NONE) continue;
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        if (type == GX_INDEX8) {
            const uint32_t indexCount = (gxAttr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
            if (gxAttr == GX_VA_NRM && indexCount == 3u) {
                const uint32_t indices[3] = {ptr[offset], ptr[offset + 1], ptr[offset + 2]};
                SubmitIndexedNormalNBT3(indices, fmt);
            } else {
                SubmitIndexedAttribute(gxAttr, ptr[offset]);
            }
            offset += indexCount;
        }
        else if (type == GX_INDEX16) {
            const uint32_t indexCount = (gxAttr == GX_VA_NRM) ? NormalIndexCount(fmt) : 1u;
            if (gxAttr == GX_VA_NRM && indexCount == 3u) {
                const uint32_t indices[3] = {
                    ReadBE16(ptr + offset),
                    ReadBE16(ptr + offset + 2),
                    ReadBE16(ptr + offset + 4),
                };
                SubmitIndexedNormalNBT3(indices, fmt);
            } else {
                SubmitIndexedAttribute(gxAttr, ReadBE16(ptr + offset));
            }
            offset += indexCount * 2u;
        }
        else if (type == GX_DIRECT) {
            float comps[9]{};
            switch (attr) {
            case GX_VA_PNMTXIDX: {
                const u8 idx = ptr[offset];
                offset += 1;
                GXMatrixIndex1u8(gxAttr, idx);
                break;
            }
            case GX_VA_TEX0MTXIDX: case GX_VA_TEX1MTXIDX: case GX_VA_TEX2MTXIDX:
            case GX_VA_TEX3MTXIDX: case GX_VA_TEX4MTXIDX: case GX_VA_TEX5MTXIDX:
            case GX_VA_TEX6MTXIDX: case GX_VA_TEX7MTXIDX:
                GXMatrixIndex1u8(gxAttr, ptr[offset]);
                offset += 1;
                break;
            case GX_VA_POS: {
                int count = static_cast<int>(AttrCompCount(GX_VA_POS, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            case GX_VA_NRM: {
                int count = static_cast<int>(AttrCompCount(GX_VA_NRM, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            case GX_VA_CLR0: case GX_VA_CLR1: {
                GXColor color{};
                DecodeColorBytes(ptr + offset, fmt.type, fmt.cnt, color);
                offset += ColorByteSize(fmt.type, fmt.cnt);
                if (fmt.cnt == GX_CLR_RGB) GXColor3u8(color.r, color.g, color.b); else GXColor4u8(color.r, color.g, color.b, color.a);
                break;
            }
            case GX_VA_TEX0: case GX_VA_TEX1: case GX_VA_TEX2: case GX_VA_TEX3: case GX_VA_TEX4: case GX_VA_TEX5: case GX_VA_TEX6: case GX_VA_TEX7: {
                // All eight GX_VA_TEXn share one component layout.
                int count = static_cast<int>(AttrCompCount(GX_VA_TEX0, fmt, 0u)), compSize = GetCompSizeBytes(fmt.type);
                for (int i = 0; i < count; ++i) {
                    comps[i] = ReadStreamComp(ptr + offset, fmt.type, fmt.frac);
                    offset += compSize;
                }
                SubmitAttribute(gxAttr, comps, fmt);
                break;
            }
            default: break;
            }
        }
    }
    return offset;
}

static void ApplyAuroraVtxStateForDlBegin(GXVtxFmt fmt) {
    // Only this publish site latches the format into the HLE state; the FIFO and
    // immediate-mode sites have already done it by the time they publish.
    g_hleGxState.currentVtxFmt = fmt;

    PublishAuroraVtxState(fmt, AuroraVtxPublishOptions{/*includeNbt=*/false,
                                                       /*fmtLoopFirst=*/0,
                                                       /*fmtLoopLast=*/25});
}


struct HleGxVertexStateSnapshot {
    GXAttrType vtxDesc[26];
    VtxAttrFmt vtxAttrFmt[8][26];
    HleGxState::VtxArray vtxArray[26];
    GXVtxFmt currentVtxFmt;
    uint64_t vtxLayoutHash;
    bool vtxLayoutHashDirty;
    // Bit per vtxAttrFmt row carried in this snapshot.
    uint32_t vtxAttrFmtRows;
    bool hasVtxDesc;
    bool hasVtxArray;
    bool hasCurrentVtxFmt;
};

constexpr uint32_t kAllVtxAttrFmtRows = 0xFFu;

static HleGxVertexStateSnapshot CaptureGxVertexState() {
    HleGxVertexStateSnapshot snapshot;
    std::memcpy(snapshot.vtxDesc, g_hleGxState.vtxDesc, sizeof(snapshot.vtxDesc));
    std::memcpy(snapshot.vtxAttrFmt, g_hleGxState.vtxAttrFmt, sizeof(snapshot.vtxAttrFmt));
    std::memcpy(snapshot.vtxArray, g_hleGxState.vtxArray, sizeof(snapshot.vtxArray));
    snapshot.currentVtxFmt = g_hleGxState.currentVtxFmt;
    snapshot.vtxLayoutHash = g_hleGxState.vtxLayoutHash;
    snapshot.vtxLayoutHashDirty = g_hleGxState.vtxLayoutHashDirty;
    snapshot.vtxAttrFmtRows = kAllVtxAttrFmtRows;
    snapshot.hasVtxDesc = true;
    snapshot.hasVtxArray = true;
    snapshot.hasCurrentVtxFmt = true;
    return snapshot;
}

static void RestoreGxVertexState(const HleGxVertexStateSnapshot& snapshot) {
    if (snapshot.hasVtxDesc) {
        std::memcpy(g_hleGxState.vtxDesc, snapshot.vtxDesc, sizeof(snapshot.vtxDesc));
    }
    if (snapshot.vtxAttrFmtRows == kAllVtxAttrFmtRows) {
        std::memcpy(g_hleGxState.vtxAttrFmt, snapshot.vtxAttrFmt, sizeof(snapshot.vtxAttrFmt));
    } else {
        for (uint32_t fmt = 0; fmt < 8; ++fmt) {
            if ((snapshot.vtxAttrFmtRows & (1u << fmt)) == 0) {
                continue;
            }
            std::memcpy(g_hleGxState.vtxAttrFmt[fmt], snapshot.vtxAttrFmt[fmt],
                        sizeof(snapshot.vtxAttrFmt[fmt]));
        }
    }
    if (snapshot.hasVtxArray) {
        std::memcpy(g_hleGxState.vtxArray, snapshot.vtxArray, sizeof(snapshot.vtxArray));
    }
    if (snapshot.hasCurrentVtxFmt) {
        g_hleGxState.currentVtxFmt = snapshot.currentVtxFmt;
    }
    g_hleGxState.vtxLayoutHash = snapshot.vtxLayoutHash;
    g_hleGxState.vtxLayoutHashDirty = snapshot.vtxLayoutHashDirty;
    // The wholesale desc/attr-fmt overwrite above bypasses the per-field change
    // checks that normally bump this, so mirrors must be told to resync.
    ++g_hleGxState.vtxStateGeneration;
}

struct ScanAttrStep {
    GXAttr attr = GX_VA_NULL;
    uint32_t offset = 0;
    uint32_t size = 0;
    bool indexed = false;
    bool index16 = false;
};

struct ScanLayoutCacheEntry {
    // Only the indexed steps are consumed (ScanDLVerticesMaxIndices); the scan
    // has no use for the direct ones beyond their contribution to vertexSize.
    std::array<ScanAttrStep, 26> indexedSteps{};
    uint32_t indexedStepCount = 0;
    uint32_t vertexSize = 0;
    uint32_t version = 0;
    uint32_t generation = 0;
    bool valid = false;
};


struct DlCpWrite {
    uint8_t reg = 0;
    uint32_t value = 0;
};

// Ported from SB3Utage commit 8778557: scan read-order flags.
constexpr uint8_t kDlScanSawStateRead = 1;
constexpr uint8_t kDlScanCpWriteAfterRead = 2;

static HleGxVertexStateSnapshot CaptureGxVertexStateForCpWrites(const std::vector<DlCpWrite>& writes) {
    HleGxVertexStateSnapshot snapshot;
    snapshot.vtxAttrFmtRows = 0;
    snapshot.hasVtxDesc = false;
    snapshot.hasVtxArray = false;
    snapshot.hasCurrentVtxFmt = false;
    for (const auto& write : writes) {
        const uint8_t reg = write.reg;
        if (reg == 0x50 || reg == 0x60) {
            snapshot.hasVtxDesc = true;
        } else if (reg >= 0x70 && reg <= 0x77) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x70);
        } else if (reg >= 0x80 && reg <= 0x87) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x80);
        } else if (reg >= 0x90 && reg <= 0x97) {
            snapshot.vtxAttrFmtRows |= 1u << (reg - 0x90);
        } else if (reg >= 0xA0 && reg <= 0xBF) {
            snapshot.hasVtxArray = true;
        }
    }
    if (snapshot.hasVtxDesc) {
        std::memcpy(snapshot.vtxDesc, g_hleGxState.vtxDesc, sizeof(snapshot.vtxDesc));
    }
    for (uint32_t fmt = 0; fmt < 8; ++fmt) {
        if ((snapshot.vtxAttrFmtRows & (1u << fmt)) == 0) {
            continue;
        }
        std::memcpy(snapshot.vtxAttrFmt[fmt], g_hleGxState.vtxAttrFmt[fmt],
                    sizeof(snapshot.vtxAttrFmt[fmt]));
    }
    if (snapshot.hasVtxArray) {
        std::memcpy(snapshot.vtxArray, g_hleGxState.vtxArray, sizeof(snapshot.vtxArray));
    }
    snapshot.vtxLayoutHash = g_hleGxState.vtxLayoutHash;
    snapshot.vtxLayoutHashDirty = g_hleGxState.vtxLayoutHashDirty;
    return snapshot;
}

struct DlScanCacheEntry {
    uint32_t listAddr = 0;
    uint32_t nbytes = 0;
    uint64_t layoutHash = 0;
    std::array<uint32_t, GX_VA_MAX_ATTR> maxIdx{};
    std::array<bool, GX_VA_MAX_ATTR> sawIdx{};
    std::array<uint32_t, GX_VA_MAX_ATTR> maxXfIdx{};
    std::array<uint32_t, GX_VA_MAX_ATTR> maxXfBytes{};
    std::array<bool, GX_VA_MAX_ATTR> sawXfIdx{};
    uint32_t sawIdxMask = 0;
    uint8_t sawXfMask = 0;
    GXVtxFmt dlVtxFmt = GX_MAX_VTXFMT;
    bool dlVtxFmtMixed = false;
    bool dlHasNestedDl = false;
    bool dlHasArrayStateWrites = false;
    bool dlHasCpWrites = false;
    bool scanOk = false;
    // Flatten results for lists that need one. `flattenVerbatim` means the
    // flattened stream is byte-identical to the source list, so aurora can be
    // handed the guest bytes directly and no copy has to be stored.
    bool needsFlatten = false;
    bool flattenOk = false;
    bool flattenVerbatim = false;
};

struct DlScanCacheRecord {
    DlScanCacheEntry result{};
    // Answer of DisplayListMayContainDraw for these bytes
    bool mayContainDraw = false;
    uint64_t contentDigest = 0;
    uint64_t writeGeneration = kDlWriteGenerationUntracked;
    std::vector<DlCpWrite> cpWrites{};
    std::vector<uint8_t> flattened{};
};

// Ported from SB3Utage commits 4bc6920 and 8778557: register-only display-list cache + scan-cache
// slot constants shared with gx_dl_scan_v2.inc.
constexpr unsigned kDlScanCacheSlotBits = 14;
constexpr size_t kDlScanCacheSlots = size_t{1} << kDlScanCacheSlotBits;
static_assert(kDlScanCacheSlots >= 2 * kDlScanCacheMaxEntries, "keep the table at most half full");

struct DlRegisterOnlyEntry {
    uint32_t listAddr = 0;
    uint32_t nbytes = 0;
    uint64_t writeGeneration = kDlWriteGenerationUntracked;
};
static_assert(sizeof(DlRegisterOnlyEntry) == 16, "four entries a cache line");

constexpr unsigned kDlRegisterOnlySlotBits = 14;
constexpr size_t kDlRegisterOnlySlots = size_t{1} << kDlRegisterOnlySlotBits;
constexpr size_t kDlRegisterOnlyMaxEntries = kDlRegisterOnlySlots / 2;

struct DlScanCacheState {
    struct Slot {
        uint32_t tag = 0;
        uint32_t index = 0;
    };
    std::unordered_map<uint64_t, DlScanCacheRecord> entries{};
    size_t storedCommandBytes = 0;
    // Direct-mapped front of `entries`: the map's find chased bucket nodes on every call, a third of
    // GX__CallDisplayList's own time on the game thread (Redmi simpleperf, 2026-11-21). Nodes keep
    // their address across inserts and rehashes; only clear() drops them, and it empties this too.
    struct Front {
        uint64_t key = 0;
        DlScanCacheRecord* record = nullptr;
    };
    std::array<Front, 256> front{};
    std::vector<DlRegisterOnlyEntry> registerOnly = std::vector<DlRegisterOnlyEntry>(kDlRegisterOnlySlots);
    std::vector<uint64_t> registerOnlyDigests = std::vector<uint64_t>(kDlRegisterOnlySlots);
    size_t registerOnlyCount = 0;
    uint64_t registerOnlyClears = 0;
};

static size_t DlScanCacheSlot(uint64_t key) {
    return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> (64 - kDlScanCacheSlotBits));
}

static uint64_t HashScanLayoutState() {
    if (!g_hleGxState.vtxLayoutHashDirty) {
        return g_hleGxState.vtxLayoutHash;
    }
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](uint32_t value) {
        hash ^= static_cast<uint64_t>(value);
        hash *= 1099511628211ull;
    };
    for (int attr = 0; attr < 26; ++attr) {
        mix(static_cast<uint32_t>(g_hleGxState.vtxDesc[attr]));
    }
    for (int fmt = 0; fmt < 8; ++fmt) {
        for (int attr = 0; attr < 26; ++attr) {
            const auto& f = g_hleGxState.vtxAttrFmt[fmt][attr];
            mix(static_cast<uint32_t>(f.cnt));
            mix(static_cast<uint32_t>(f.type));
            mix(static_cast<uint32_t>(f.frac));
        }
    }
    g_hleGxState.vtxLayoutHash = hash;
    g_hleGxState.vtxLayoutHashDirty = false;
    return g_hleGxState.vtxLayoutHash;
}

static uint64_t DlScanCacheKey(uint32_t listAddr, uint32_t nbytes, uint64_t layoutHash) {
    return GxDisplayListScanCache::MakeIdentityKey(listAddr, nbytes, layoutHash);
}

// Plain statics, not thread_local: GX HLE runs only on the guest thread (g_hleGxState is one global),
// and every thread_local access in libmain.so went through the dynamic TLS resolver (tlsdesc), a
// call per display list (Redmi simpleperf, 2026-11-21).
static DlScanCacheState& DlScanCache() {
    static DlScanCacheState s_cache;
    return s_cache;
}

static uint64_t DlContentDigest(const uint8_t* list, uint32_t nbytes) {
    return static_cast<uint64_t>(XXH3_64bits(list, static_cast<size_t>(nbytes)));
}

static size_t DlRegisterOnlyHome(uint32_t canonicalAddr, uint32_t nbytes) {
    const uint64_t key = (static_cast<uint64_t>(canonicalAddr) << 32) | nbytes;
    return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> (64 - kDlRegisterOnlySlotBits));
}

static size_t DlRegisterOnlyLocate(const DlScanCacheState& cache, uint32_t canonicalAddr, uint32_t nbytes) {
    for (size_t i = DlRegisterOnlyHome(canonicalAddr, nbytes);; i = (i + 1) & (kDlRegisterOnlySlots - 1)) {
        const DlRegisterOnlyEntry& entry = cache.registerOnly[i];
        if (entry.nbytes == 0 || (entry.listAddr == canonicalAddr && entry.nbytes == nbytes)) {
            return i;
        }
    }
}

static void EraseDlRegisterOnly(DlScanCacheState& cache, size_t i) {
    constexpr size_t kMask = kDlRegisterOnlySlots - 1;
    size_t hole = i;
    for (size_t j = (i + 1) & kMask; cache.registerOnly[j].nbytes != 0; j = (j + 1) & kMask) {
        const DlRegisterOnlyEntry& entry = cache.registerOnly[j];
        const size_t home = DlRegisterOnlyHome(entry.listAddr, entry.nbytes);
        if (((j - home) & kMask) >= ((j - hole) & kMask)) {
            cache.registerOnly[hole] = entry;
            cache.registerOnlyDigests[hole] = cache.registerOnlyDigests[j];
            hole = j;
        }
    }
    cache.registerOnly[hole] = DlRegisterOnlyEntry{};
    --cache.registerOnlyCount;
}

struct DlScanCacheProbe {
    const DlScanCacheRecord* record = nullptr;
    uint64_t contentDigest = 0;
    bool digestValid = false;
    uint64_t writeGeneration = kDlWriteGenerationUntracked;
};

static bool ProbeDlRegisterOnlyCache(const uint8_t* list, uint32_t listAddr, uint32_t nbytes,
                                     DlScanCacheProbe& probe) {
    auto& cache = DlScanCache();
    const size_t i = DlRegisterOnlyLocate(cache, CanonicalizeGxMainRamAddress(listAddr), nbytes);
    DlRegisterOnlyEntry& entry = cache.registerOnly[i];
    if (entry.nbytes == 0) {
        return false;
    }
    if (GxGuestWrite::CanSkipDigest(entry.writeGeneration, probe.writeGeneration)) {
        return true;
    }
    if (!probe.digestValid) {
        probe.contentDigest = DlContentDigest(list, nbytes);
        probe.digestValid = true;
    }
    if (cache.registerOnlyDigests[i] != probe.contentDigest) {
        EraseDlRegisterOnly(cache, i);
        return false;
    }
    entry.writeGeneration = probe.writeGeneration;
    return true;
}

static void StoreDlRegisterOnly(uint32_t listAddr, uint32_t nbytes, uint64_t contentDigest,
                                uint64_t writeGeneration) {
    auto& cache = DlScanCache();
    const uint32_t canonicalAddr = CanonicalizeGxMainRamAddress(listAddr);
    size_t i = DlRegisterOnlyLocate(cache, canonicalAddr, nbytes);
    if (cache.registerOnly[i].nbytes == 0) {
        if (cache.registerOnlyCount >= kDlRegisterOnlyMaxEntries) {
            if (++cache.registerOnlyClears <= 3 || cache.registerOnlyClears % 50 == 0) {
                RT_LOGF(RT_TAG_GX, "dl register-only cache full (%zu lists): cleared, %llu times so far\n",
                        cache.registerOnlyCount, static_cast<unsigned long long>(cache.registerOnlyClears));
            }
            std::fill(cache.registerOnly.begin(), cache.registerOnly.end(), DlRegisterOnlyEntry{});
            cache.registerOnlyCount = 0;
            i = DlRegisterOnlyHome(canonicalAddr, nbytes);
        }
        ++cache.registerOnlyCount;
    }
    cache.registerOnly[i] = DlRegisterOnlyEntry{canonicalAddr, nbytes, writeGeneration};
    cache.registerOnlyDigests[i] = contentDigest;
}

static DlScanCacheProbe ProbeDlScanCache(const uint8_t* list, uint32_t listAddr, uint32_t nbytes,
                                         uint64_t layoutHash) {
    DlScanCacheProbe probe{};
    probe.writeGeneration = GxGuestWrite::GenerationForRange(listAddr, nbytes);

    auto& s_cache = DlScanCache();
    const uint64_t key = DlScanCacheKey(listAddr, nbytes, layoutHash);
    auto& slot = s_cache.front[(key ^ (key >> 29)) & (s_cache.front.size() - 1)];
    DlScanCacheRecord* found = slot.record != nullptr && slot.key == key ? slot.record : nullptr;
    if (found == nullptr) {
        const auto it = s_cache.entries.find(key);
        if (it != s_cache.entries.end()) {
            found = &it->second;
            slot = {key, found};
        }
    }
    if (found != nullptr) {
        auto& record = *found;
        const auto& entry = record.result;
        const bool identityMatches = entry.listAddr == CanonicalizeGxMainRamAddress(listAddr) &&
                                     entry.nbytes == nbytes && entry.layoutHash == layoutHash;
        if (identityMatches && probe.writeGeneration != kDlWriteGenerationUntracked &&
            record.writeGeneration == probe.writeGeneration) {
            // Nothing has flushed a write over these bytes since the digest was
            // taken, so the stored digest still describes them. Skip XXH3.
            probe.record = &record;
            probe.contentDigest = record.contentDigest;
            probe.digestValid = true;
        } else {
            probe.contentDigest = DlContentDigest(list, nbytes);
            probe.digestValid = true;
            if (identityMatches &&
                GxDisplayListScanCache::CanReuse(entry.listAddr, entry.nbytes, entry.layoutHash,
                                                 record.contentDigest, listAddr, nbytes, layoutHash,
                                                 probe.contentDigest)) {
                // False alarm: the bump did not actually change this list
                record.writeGeneration = probe.writeGeneration;
                probe.record = &record;
            }
        }
    }
    return probe;
}

static size_t DlScanCacheRecordBytes(const DlScanCacheRecord& record) {
    return record.flattened.size() + record.cpWrites.size() * sizeof(DlCpWrite);
}

static void StoreDlScanCache(uint32_t listAddr, uint32_t nbytes, uint64_t layoutHash,
                             uint64_t contentDigest, uint64_t writeGeneration,
                             bool mayContainDraw, const DlScanCacheEntry& entry,
                             std::vector<DlCpWrite>&& cpWrites, const uint8_t* flattened,
                             uint32_t flattenedBytes) {
    auto& s_cache = DlScanCache();
    const uint64_t key = DlScanCacheKey(listAddr, nbytes, layoutHash);
    auto old = s_cache.entries.find(key);
    bool replacing = old != s_cache.entries.end();
    size_t replacedBytes = replacing ? DlScanCacheRecordBytes(old->second) : 0;
    const size_t incomingBytes = static_cast<size_t>(flattenedBytes) +
                                 cpWrites.size() * sizeof(DlCpWrite);
    if ((!replacing && s_cache.entries.size() >= kDlScanCacheMaxEntries) ||
        s_cache.storedCommandBytes - replacedBytes + incomingBytes > kDlScanCacheMaxStoredBytes) {
        s_cache.entries.clear();
        s_cache.front.fill({});
        s_cache.storedCommandBytes = 0;
        replacing = false;
        replacedBytes = 0;
    }
    DlScanCacheRecord record{};
    record.result = entry;
    record.mayContainDraw = mayContainDraw;
    record.result.listAddr = CanonicalizeGxMainRamAddress(listAddr);
    record.result.nbytes = nbytes;
    record.result.layoutHash = layoutHash;
    record.contentDigest = contentDigest;
    // Sampled before the digest was taken, so a write racing the digest can only
    // make the next call re-digest, never make it trust a stale entry.
    record.writeGeneration = writeGeneration;
    record.cpWrites = std::move(cpWrites);
    if (flattened != nullptr && flattenedBytes != 0) {
        record.flattened.assign(flattened, flattened + flattenedBytes);
    }
    auto [it, inserted] = s_cache.entries.insert_or_assign(key, std::move(record));
    (void)inserted;
    s_cache.storedCommandBytes += DlScanCacheRecordBytes(it->second);
    if (replacing) {
        s_cache.storedCommandBytes -= replacedBytes;
    }
}

static void BuildScanVertexLayout(GXVtxFmt vtxfmt, std::array<ScanAttrStep, 26>& indexedSteps,
                                  uint32_t& indexedStepCount, uint32_t& vertexSize) {
    indexedStepCount = 0;
    vertexSize = 0;
    for (int attr = 0; attr < 26; ++attr) {
        const auto type = g_hleGxState.vtxDesc[attr];
        if (type == GX_NONE) {
            continue;
        }
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        ScanAttrStep step{};
        step.attr = gxAttr;
        step.offset = vertexSize;
        if (IsMatrixIndexAttr(gxAttr)) {
            step.size = 1;
        } else if (type == GX_INDEX8) {
            step.size = (gxAttr == GX_VA_NRM) ? NormalIndexCount(g_hleGxState.vtxAttrFmt[vtxfmt][attr]) : 1u;
            step.indexed = true;
        } else if (type == GX_INDEX16) {
            step.size = ((gxAttr == GX_VA_NRM) ? NormalIndexCount(g_hleGxState.vtxAttrFmt[vtxfmt][attr]) : 1u) * 2u;
            step.indexed = true;
            step.index16 = true;
        } else if (type == GX_DIRECT) {
            // Matrix attributes are handled above, so this reports 0 for them.
            step.size = DirectAttrByteSize(gxAttr, g_hleGxState.vtxAttrFmt[vtxfmt][attr],
                                           /*matrixAttrIsOneByte=*/false, /*fallbackComps=*/0u);
        }
        if (step.size == 0) {
            continue;
        }
        if (step.indexed) {
            indexedSteps[indexedStepCount++] = step;
        }
        // Every step contributes to the vertex stride, indexed or not: the
        // offsets the indexed steps carry are relative to the whole vertex.
        vertexSize += step.size;
    }
}

static const ScanLayoutCacheEntry& GetScanVertexLayout(GXVtxFmt vtxfmt,
                                                       std::array<ScanLayoutCacheEntry, 8>& cache,
                                                       uint32_t version,
                                                       uint32_t generation) {
    auto& entry = cache[static_cast<uint32_t>(vtxfmt)];
    if (entry.valid && entry.version == version && entry.generation == generation) {
        return entry;
    }
    BuildScanVertexLayout(vtxfmt, entry.indexedSteps, entry.indexedStepCount, entry.vertexSize);
    entry.version = version;
    entry.generation = generation;
    entry.valid = true;
    return entry;
}

static void ScanDLVerticesMaxIndices(const uint8_t* ptr, uint16_t vtxCount,
                                     const std::array<ScanAttrStep, 26>& steps, uint32_t stepCount,
                                     uint32_t vertexSize,
                                     std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                     std::array<bool, GX_VA_MAX_ATTR>& sawIdx) {
    if (stepCount == 0) {
        return;
    }
    const uint8_t* vertex = ptr;
    for (uint16_t v = 0; v < vtxCount; ++v, vertex += vertexSize) {
        for (uint32_t i = 0; i < stepCount; ++i) {
            const auto& step = steps[i];
            const int attr = static_cast<int>(step.attr);
            const uint32_t indexSize = step.index16 ? 2u : 1u;
            const uint32_t indexCount = std::max(1u, step.size / indexSize);
            for (uint32_t indexIdx = 0; indexIdx < indexCount; ++indexIdx) {
                const uint8_t* indexPtr = vertex + step.offset + indexIdx * indexSize;
                const uint32_t index = step.index16 ? ReadBE16(indexPtr) : *indexPtr;
                if (!sawIdx[attr] || index > maxIdx[attr]) {
                    maxIdx[attr] = index;
                    sawIdx[attr] = true;
                }
            }
        }
    }
}


static void AppendBytes(std::vector<uint8_t>& out, const uint8_t* data, uint32_t count) {
    out.insert(out.end(), data, data + count);
}

template <class Visitor>
static bool WalkDisplayList(const uint8_t* data, uint32_t nbytes, Visitor& visitor, int depth) {
    if (depth > Visitor::kMaxDepth) {
        return false;
    }
    uint32_t pos = 0;
    while (pos < nbytes) {
        const uint8_t* const cmdPtr = data + pos;
        const uint8_t cmd = data[pos++];
        if (cmd == GX_NOP_CMD) {
            if (!visitor.OnNop(cmd)) return false;
            continue;
        }
        if (cmd == GX_LOAD_BP_REG_CMD) {
            if (pos + 4u > nbytes) return false;
            if (!visitor.OnBpReg(cmdPtr, ReadBE32(data + pos))) return false;
            pos += 4u;
            continue;
        }
        const uint8_t opcode = cmd & GX_OPCODE_MASK_CMD;
        if (opcode == GX_LOAD_CP_REG_CMD) {
            if (pos + 5u > nbytes) return false;
            if (!visitor.OnCpReg(cmdPtr, data[pos], ReadBE32(data + pos + 1))) return false;
            pos += 5u;
            continue;
        }
        if (opcode == GX_LOAD_XF_REG_CMD) {
            // Overflow-safe spelling of "pos + 4 <= nbytes && pos + payload <= nbytes".
            if (pos > nbytes || nbytes - pos < 4u) return false;
            const uint16_t count = ReadBE16(data + pos);
            const uint32_t payloadBytes = 4u + (static_cast<uint32_t>(count) + 1u) * 4u;
            if (payloadBytes > nbytes - pos) return false;
            if (!visitor.OnXfReg(cmdPtr, payloadBytes)) return false;
            pos += payloadBytes;
            continue;
        }
        if (opcode >= GX_LOAD_INDX_A_CMD && opcode <= GX_LOAD_INDX_D_CMD) {
            if (pos + 4u > nbytes) return false;
            if (!visitor.OnIndexedXf(cmdPtr, cmd, ReadBE32(data + pos))) return false;
            pos += 4u;
            continue;
        }
        if (opcode == GX_CMD_CALL_DL_CMD) {
            if (pos + 8u > nbytes) return false;
            const uint32_t addr = ReadBE32(data + pos);
            const uint32_t size = ReadBE32(data + pos + 4);
            pos += 8u;
            if (!visitor.OnCallDisplayList(addr, size, depth)) return false;
            continue;
        }
        if (opcode == GX_CMD_INVL_VC_CMD) {
            if (!visitor.OnInvalidateVertexCache(cmd)) return false;
            continue;
        }
        if constexpr (Visitor::kHandlesDraw) {
            if (IsDrawOpcode(opcode)) {
                const GXVtxFmt vtxfmt = static_cast<GXVtxFmt>(cmd & GX_VAT_MASK_CMD);
                // Resolved before the count bounds check: the index scan latches
                // the list's vertex format here, and for the other two this is a
                // pure function of the current layout.
                const uint32_t vertexSize = visitor.DrawVertexSize(vtxfmt);
                if (pos + 2u > nbytes) return false;
                const uint16_t vtxCount = ReadBE16(data + pos);
                pos += 2u;
                uint32_t payloadBytes = static_cast<uint32_t>(vtxCount) * vertexSize;
                if (pos + payloadBytes > nbytes) return false;
                if (!visitor.OnDraw(cmdPtr, opcode, vtxfmt, vtxCount, data + pos, payloadBytes)) {
                    return false;
                }
                pos += payloadBytes;
                continue;
            }
        }
        if (!visitor.OnUnknownCommand(cmd)) return false;
    }
    return true;
}

// Does this list carry anything that can produce geometry? Anything the walker
// cannot model counts as "yes", which is why every hook that would have to look
// at a payload just fails the walk instead.
struct DlMayContainDrawVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = false;

    bool* outHasNestedDl = nullptr;
    bool OnNop(uint8_t) { return true; }
    bool OnBpReg(const uint8_t*, uint32_t) { return true; }
    // An array base/stride write means the list is setting up indexed geometry.
    bool OnCpReg(const uint8_t*, uint8_t reg, uint32_t) { return !(reg >= 0xA0 && reg <= 0xBF); }
    bool OnXfReg(const uint8_t*, uint32_t) { return true; }
    bool OnIndexedXf(const uint8_t*, uint8_t, uint32_t) { return true; }
    bool OnInvalidateVertexCache(uint8_t) { return true; }
    // Draw opcodes reach this too (kHandlesDraw is false): a draw opcode, or a
    // command byte this walker does not model, both mean "assume it draws".
    bool OnUnknownCommand(uint8_t) { return false; }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (addr == 0 || size == 0) return true;
        if (outHasNestedDl != nullptr) *outHasNestedDl = true;
        const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        if (!nested) return false;
        DlMayContainDrawVisitor child;
        return WalkDisplayList(nested, size, child, depth + 1);
    }
};

static bool DisplayListMayContainDraw(const uint8_t* data, uint32_t nbytes, bool* outHasNestedDl = nullptr) {
    DlMayContainDrawVisitor visitor;
    visitor.outHasNestedDl = outHasNestedDl;
    return !WalkDisplayList(data, nbytes, visitor, 0);
}

// Interpreter fallback
struct DlInterpretVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = true;

    bool OnNop(uint8_t) { return true; }
    bool OnInvalidateVertexCache(uint8_t) { return true; }
    bool OnUnknownCommand(uint8_t) { return true; }
    bool OnCpReg(const uint8_t*, uint8_t reg, uint32_t value) { ApplyCpRegWrite(reg, value); return true; }
    bool OnBpReg(const uint8_t*, uint32_t bpWord) {
        GXApplyBPReg(static_cast<uint8_t>(bpWord >> 24), bpWord & 0x00FFFFFFu);
        return true;
    }
    bool OnXfReg(const uint8_t* cmdPtr, uint32_t payloadBytes) {
        GXCallDisplayList(cmdPtr, 1u + payloadBytes);
        GXMarkFrameWork();
        return true;
    }
    bool OnIndexedXf(const uint8_t* cmdPtr, uint8_t cmd, uint32_t value) {
        if (!EmitIndexedXfPacketAsDirect(cmd, value)) {
            ApplyIndexedXfArrayForPacket(cmd, value);
            GXCallDisplayList(cmdPtr, 5);
        }
        GXMarkFrameWork();
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (addr == 0 || size == 0) return true;
        const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        if (!nested) return true;
        DlInterpretVisitor child;
        WalkDisplayList(nested, size, child, depth + 1);
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) { return CalcDLVertexSize(vtxfmt); }
    bool OnDraw(const uint8_t*, uint8_t opcode, GXVtxFmt vtxfmt, uint16_t vtxCount,
                const uint8_t* vertices, uint32_t& payloadBytes) {
        EnsureAuroraFrameActive();
        const HleGxVertexStateSnapshot drawGuestState = CaptureGxVertexState();
        ApplyAuroraVtxStateForDlBegin(vtxfmt);
        GXBegin(OpcodeToGXPrimitive(opcode), vtxfmt, vtxCount);
        GXMarkFrameWork();
        // The per-vertex decode is what advances the cursor here, exactly as
        // before the walk was shared: report what it actually consumed rather
        // than the vtxCount * stride product the walker precomputed.
        uint32_t consumed = 0;
        for (uint16_t v = 0; v < vtxCount; ++v) {
            consumed += SubmitDLVertex(vertices + consumed, vtxfmt, drawGuestState.vtxDesc);
        }
        GXEnd();
        RestoreGxVertexState(drawGuestState);
        payloadBytes = consumed;
        return true;
    }
};

static void ParseDisplayList(const uint8_t* data, uint32_t nbytes) {
    DlInterpretVisitor visitor;
    WalkDisplayList(data, nbytes, visitor, 0);
}

struct DlIndexScanVisitor {
    static constexpr int kMaxDepth = 4;
    static constexpr bool kHandlesDraw = true;

    static std::array<ScanLayoutCacheEntry, 8>& LayoutCache() {
        static std::array<ScanLayoutCacheEntry, 8> cache;
        return cache;
    }
    static uint32_t NextLayoutGeneration() {
        static uint32_t counter = 0;
        return ++counter;
    }

    std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx;
    std::array<bool, GX_VA_MAX_ATTR>& sawIdx;
    std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx;
    std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes;
    std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx;
    GXVtxFmt* outFmt;
    bool* outFmtMixed;
    bool* outHasNestedDl;
    bool* outHasArrayStateWrites;
    bool* outHasCpWrites;
    std::vector<DlCpWrite>* outCpWrites;
    // Every walk - including each nested one - gets its own layout generation, so
    // a cached layout can only be reused inside the walk that built it.
    uint32_t layoutVersion = 1;
    uint32_t layoutGeneration = NextLayoutGeneration();
    const ScanLayoutCacheEntry* pendingLayout = nullptr;
    uint8_t* outReadOrder = nullptr;

    bool OnNop(uint8_t) { return true; }
    bool OnBpReg(const uint8_t*, uint32_t) { return true; }
    bool OnXfReg(const uint8_t*, uint32_t) { return true; }
    bool OnInvalidateVertexCache(uint8_t) { return true; }
    bool OnUnknownCommand(uint8_t) { return false; }
    bool OnCpReg(const uint8_t*, uint8_t reg, uint32_t value) {
        if (outReadOrder && (*outReadOrder & kDlScanSawStateRead)) *outReadOrder |= kDlScanCpWriteAfterRead;
        if (outHasCpWrites) *outHasCpWrites = true;
        if (reg >= 0xA0 && reg <= 0xBF && outHasArrayStateWrites) *outHasArrayStateWrites = true;
        if (outCpWrites != nullptr) outCpWrites->push_back(DlCpWrite{reg, value});
        ApplyCpRegWrite(reg, value);
        if (reg == 0x50 || reg == 0x60 || (reg >= 0x70 && reg <= 0x97)) ++layoutVersion;
        return true;
    }
    bool OnIndexedXf(const uint8_t*, uint8_t cmd, uint32_t value) {
        if (outReadOrder) *outReadOrder |= kDlScanSawStateRead;
        const int attr =
            GX_POS_MTX_ARRAY + (((cmd & GX_OPCODE_MASK_CMD) - GX_LOAD_INDX_A_CMD) / 0x08);
        const uint32_t index = value >> 16;
        const uint32_t bytes = (((value >> 12) & 0x0fu) + 1u) * 4u;
        if (attr >= 0 && attr < GX_VA_MAX_ATTR) {
            if (!sawXfIdx[attr] || index > maxXfIdx[attr]) maxXfIdx[attr] = index;
            if (bytes > maxXfBytes[attr]) maxXfBytes[attr] = bytes;
            sawXfIdx[attr] = true;
        }
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (addr == 0 || size == 0) return true;
        if (outHasNestedDl) *outHasNestedDl = true;
        try {
            const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
            if (nested) {
                DlIndexScanVisitor child{maxIdx,         sawIdx,         maxXfIdx,
                                         maxXfBytes,     sawXfIdx,       outFmt,
                                         outFmtMixed,    outHasNestedDl, outHasArrayStateWrites,
                                         outHasCpWrites, outCpWrites};
                child.outReadOrder = outReadOrder;
                if (!WalkDisplayList(nested, size, child, depth + 1)) return false;
            }
            ++layoutVersion;
        } catch (...) {
            return false;
        }
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) {
        if (outFmt) {
            if (*outFmt == GX_MAX_VTXFMT) *outFmt = vtxfmt;
            else if (*outFmt != vtxfmt && outFmtMixed) *outFmtMixed = true;
        }
        pendingLayout = &GetScanVertexLayout(vtxfmt, LayoutCache(), layoutVersion, layoutGeneration);
        return pendingLayout->vertexSize;
    }
    bool OnDraw(const uint8_t*, uint8_t, GXVtxFmt, uint16_t vtxCount, const uint8_t* vertices,
                uint32_t&) {
        if (outReadOrder) *outReadOrder |= kDlScanSawStateRead;
        ScanDLVerticesMaxIndices(vertices, vtxCount, pendingLayout->indexedSteps,
                                 pendingLayout->indexedStepCount, pendingLayout->vertexSize, maxIdx,
                                 sawIdx);
        return true;
    }
};

static bool ScanDisplayListMaxIndices(const uint8_t* data, uint32_t nbytes,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                      std::array<bool, GX_VA_MAX_ATTR>& sawIdx,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx,
                                      std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes,
                                      std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx,
                                      GXVtxFmt* outFmt, bool* outFmtMixed, bool* outHasNestedDl,
                                      bool* outHasArrayStateWrites, bool* outHasCpWrites,
                                      std::vector<DlCpWrite>* outCpWrites, uint8_t* outReadOrder = nullptr) {
    DlIndexScanVisitor visitor{maxIdx,         sawIdx,         maxXfIdx,
                               maxXfBytes,     sawXfIdx,       outFmt,
                               outFmtMixed,    outHasNestedDl, outHasArrayStateWrites,
                               outHasCpWrites, outCpWrites};
    visitor.outReadOrder = outReadOrder;
    return WalkDisplayList(data, nbytes, visitor, 0);
}

// Inlines nested lists into one flat command stream aurora can consume directly.
// `outVerbatim` stays true only while every consumed command is appended
// unchanged, i.e. the flattened stream is a byte-for-byte copy of the source
// list. Callers use that to hand aurora the guest bytes directly.
struct DlFlattenVisitor {
    static constexpr int kMaxDepth = 8;
    static constexpr bool kHandlesDraw = true;

    std::vector<uint8_t>& out;
    bool skipArrayState;
    bool* outVerbatim;

    bool OnNop(uint8_t cmd) { out.push_back(cmd); return true; }
    bool OnInvalidateVertexCache(uint8_t cmd) { out.push_back(cmd); return true; }
    bool OnUnknownCommand(uint8_t) { return false; }
    bool OnBpReg(const uint8_t* cmdPtr, uint32_t) { AppendBytes(out, cmdPtr, 5); return true; }
    bool OnIndexedXf(const uint8_t* cmdPtr, uint8_t, uint32_t) { AppendBytes(out, cmdPtr, 5); return true; }
    bool OnXfReg(const uint8_t* cmdPtr, uint32_t payloadBytes) {
        AppendBytes(out, cmdPtr, 1u + payloadBytes);
        return true;
    }
    // Command byte + the 2-byte vertex count + the vertex payload.
    bool OnDraw(const uint8_t* cmdPtr, uint8_t, GXVtxFmt, uint16_t, const uint8_t*,
                uint32_t& payloadBytes) {
        AppendBytes(out, cmdPtr, 3u + payloadBytes);
        return true;
    }
    uint32_t DrawVertexSize(GXVtxFmt vtxfmt) { return CalcDLVertexSize(vtxfmt); }
    bool OnCpReg(const uint8_t* cmdPtr, uint8_t reg, uint32_t value) {
        const bool arrayBaseOrStride = (reg >= 0xA0 && reg <= 0xBF);
        if (!skipArrayState || !arrayBaseOrStride) {
            AppendBytes(out, cmdPtr, 6);
        } else if (outVerbatim != nullptr) {
            *outVerbatim = false;
        }
        ApplyCpRegWrite(reg, value);
        return true;
    }
    bool OnCallDisplayList(uint32_t addr, uint32_t size, int depth) {
        if (outVerbatim != nullptr) *outVerbatim = false;
        if (addr == 0 || size == 0) return true;
        const uint8_t* nested = static_cast<const uint8_t*>(GuestToHostPtr(addr, size));
        if (!nested) return true;
        DlFlattenVisitor child{out, skipArrayState, outVerbatim};
        return WalkDisplayList(nested, size, child, depth + 1);
    }
};

static bool FlattenDisplayListForAurora(const uint8_t* data, uint32_t nbytes,
                                        std::vector<uint8_t>& out, bool skipArrayState,
                                        bool* outVerbatim = nullptr) {
    DlFlattenVisitor visitor{out, skipArrayState, outVerbatim};
    return WalkDisplayList(data, nbytes, visitor, 0);
}

static std::vector<uint8_t>& FlattenDisplayListScratch() {
    static std::vector<uint8_t> s_scratch;
    return s_scratch;
}

static bool s_appliedVtxDescValid = false;
static std::array<GXAttrType, 26> s_appliedVtxDesc{};
static std::array<GXAttrType, 26> s_appliedSourceVtxDesc{};
static bool s_appliedVtxAttrFmtValid = false;
static VtxAttrFmt s_appliedVtxAttrFmt[8][26]{};
// Fast exits for the per-display-list republish. Once a full pass has left aurora matching the HLE
// state, nothing needs doing until the HLE layout moves (vtxStateGeneration), aurora's live VCD
// moves (AuroraGxVtxDescStamp) or the mirror is invalidated. A full pass decoded every indexed
// attribute's live descriptor (GXGetVtxDesc) on every display list call.
static bool s_vtxDescFast = false;
static uint32_t s_vtxDescFastGen = 0;
static uint64_t s_vtxDescFastStamp = 0;
static uint8_t s_vtxAttrFmtFastMask = 0;
static uint32_t s_vtxAttrFmtFastGen = 0;

struct AppliedArrayState {
    const void* data = nullptr;
    uint32_t size = 0;
    uint8_t stride = 0;
    bool valid = false;
};

static std::array<AppliedArrayState, GX_VA_MAX_ATTR> s_appliedArrays{};

// True only while the applied-state mirror is a verbatim copy of HLE vertex state at
// generation s_appliedVtxStateGeneration; any HLE-side mutation bumps that generation, so the
// memoized republish below can never observe a stale match.
static bool s_appliedVtxStateMatchesHle = false;
static uint32_t s_appliedVtxStateGeneration = 0;

static void InvalidateAppliedAuroraState() {
    s_appliedVtxDescValid = false;
    s_appliedVtxAttrFmtValid = false;
    s_vtxDescFast = false;
    s_vtxAttrFmtFastMask = 0;
    s_appliedVtxStateMatchesHle = false;
    for (auto& array : s_appliedArrays) {
        array.valid = false;
    }
}

static void SyncAppliedVtxStateFromHleReal() {
    // skip the republish only when the mirror is already an exact copy of
    // HLE state
    if (s_appliedVtxStateMatchesHle && s_appliedVtxDescValid && s_appliedVtxAttrFmtValid &&
        s_appliedVtxStateGeneration == g_hleGxState.vtxStateGeneration) {
        return;
    }
    // Both mirrors are dense arrays of the same trivially copyable element types
    // as their HLE counterparts, so publish them with three memcpys instead of
    // 234 individual element assignments.
    static_assert(sizeof(s_appliedVtxDesc) == sizeof(g_hleGxState.vtxDesc));
    static_assert(sizeof(s_appliedSourceVtxDesc) == sizeof(g_hleGxState.vtxDesc));
    static_assert(sizeof(s_appliedVtxAttrFmt) == sizeof(g_hleGxState.vtxAttrFmt));
    std::memcpy(s_appliedVtxDesc.data(), g_hleGxState.vtxDesc, sizeof(g_hleGxState.vtxDesc));
    std::memcpy(s_appliedSourceVtxDesc.data(), g_hleGxState.vtxDesc, sizeof(g_hleGxState.vtxDesc));
    s_appliedVtxDescValid = true;

    std::memcpy(s_appliedVtxAttrFmt, g_hleGxState.vtxAttrFmt, sizeof(g_hleGxState.vtxAttrFmt));
    s_appliedVtxAttrFmtValid = true;

    s_appliedVtxStateMatchesHle = true;
    s_appliedVtxStateGeneration = g_hleGxState.vtxStateGeneration;
}

static void ApplyAuroraArrayIfChanged(GXAttr attr, const void* data, uint32_t size, uint8_t stride) {
    auto& applied = s_appliedArrays[attr];
    if (applied.valid && applied.data == data && applied.size == size && applied.stride == stride) {
        return;
    }
    GXSetArray(attr, data, size, stride);
    applied.data = data;
    applied.size = size;
    applied.stride = stride;
    applied.valid = true;
}

// Aurora's live vertex descriptor for one attribute, read straight back out of
// its CP shadow registers (GXGetVtxDesc is the exact inverse of GXSetVtxDesc,
// GX_VA_NRM included). This is the ground truth the applied-state mirror is
// checked against below; it is a switch plus a shift/mask, no state change and
// no FIFO traffic.
static bool AuroraVtxDescMatchesLive(GXAttr attr, GXAttrType expected) {
    GXAttrType live = GX_NONE;
    GXGetVtxDesc(attr, &live);
    return live == expected;
}


static void ApplyAuroraVtxDesc() {
    // Ported from SB3Utage commit bcacd4f: aurora keeps sourceVtxDesc only for its own FIFO tests.
    // Kill switch: RE4_GX_SKIP_SOURCE_DESC=0 sends it again.
    static const bool s_skipSourceDesc = [] {
        const char* env = std::getenv("RE4_GX_SKIP_SOURCE_DESC");
        const bool on = env == nullptr || env[0] != '0';
        RT_LOGF(RT_TAG_GX, "GXSetSourceVtxDesc %s\n", on ? "skipped (state nothing reads)" : "sent");
        return on;
    }();
    if (s_vtxDescFast && s_appliedVtxDescValid && s_vtxDescFastGen == g_hleGxState.vtxStateGeneration &&
        s_vtxDescFastStamp == AuroraGxVtxDescStamp()) {
        ++g_gxHleCounters.vtxDescSkipped;
        return;
    }
    const bool hadValidState = s_appliedVtxDescValid;
    if (!hadValidState) {
        s_appliedVtxStateMatchesHle = false;
    }
    bool sent = false;
    for (int attr = 0; attr < 26; ++attr) {
        if (attr == GX_VA_NBT) continue;
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const GXAttrType type = g_hleGxState.vtxDesc[attr];
        bool needsPublish = !hadValidState || s_appliedVtxDesc[attr] != type;
        // GXGetVtxDesc only decodes GX_VA_PNMTXIDX..GX_VA_TEX7; the XF array
        // pseudo-attributes above GX_VA_TEX7 have no CP descriptor bits, so
        // probing them would always report GX_NONE and republish a no-op.
        if (!needsPublish && !IsMatrixIndexAttr(gxAttr) && gxAttr <= GX_VA_TEX7 &&
            (type == GX_INDEX8 || type == GX_INDEX16)) {
            needsPublish = !AuroraVtxDescMatchesLive(gxAttr, type);
        }
        if (needsPublish) {
            GXSetVtxDesc(gxAttr, type);
            s_appliedVtxDesc[attr] = type;
            sent = true;
        }
        if (!s_skipSourceDesc && (!hadValidState || s_appliedSourceVtxDesc[attr] != type)) {
            GXSetSourceVtxDesc(gxAttr, type);
            s_appliedSourceVtxDesc[attr] = type;
            sent = true;
        }
    }
    if (sent) {
        ++g_gxHleCounters.vtxDescApplied;
    } else {
        ++g_gxHleCounters.vtxDescSkipped;
    }
    s_appliedVtxDescValid = true;
    s_vtxDescFast = true;
    s_vtxDescFastGen = g_hleGxState.vtxStateGeneration;
    s_vtxDescFastStamp = AuroraGxVtxDescStamp();
}

// Size of one element of the guest array an indexed attribute reads from. An
// NBT3 normal is indexed per 3-component group, not per 9-component triple.
static uint32_t GetIndexedAttrElementSizeBytes(GXAttr attr, const VtxAttrFmt& fmt) {
    if (attr == GX_VA_NRM && fmt.cnt == GX_NRM_NBT3) {
        return 3u * static_cast<uint32_t>(GetCompSizeBytes(fmt.type));
    }
    return DirectAttrByteSize(attr, fmt, /*matrixAttrIsOneByte=*/false, /*fallbackComps=*/0u);
}

static void ApplyAuroraVtxAttrFmt(GXVtxFmt fmt) {
    const uint8_t fmtBit = static_cast<uint8_t>(1u << (fmt & 7));
    if (s_appliedVtxAttrFmtValid && s_vtxAttrFmtFastGen == g_hleGxState.vtxStateGeneration &&
        (s_vtxAttrFmtFastMask & fmtBit) != 0) {
        return;
    }
    if (s_vtxAttrFmtFastGen != g_hleGxState.vtxStateGeneration) {
        s_vtxAttrFmtFastGen = g_hleGxState.vtxStateGeneration;
        s_vtxAttrFmtFastMask = 0;
    }
    const bool hadValidState = s_appliedVtxAttrFmtValid;
    // Rows other than `fmt` keep their contents and every write below copies
    // g_hleGxState, so an already-matching mirror still matches. Only the rebuild
    // from an invalidated mirror leaves the untouched rows divergent.
    if (!hadValidState) {
        s_appliedVtxStateMatchesHle = false;
    }
    for (int attr = 0; attr < 26; ++attr) {
        if (attr == GX_VA_NBT) continue;
        if (IsMatrixIndexAttr(static_cast<GXAttr>(attr))) continue;
        const auto& f = g_hleGxState.vtxAttrFmt[fmt][attr];
        if (hadValidState && SameVtxAttrFmt(s_appliedVtxAttrFmt[fmt][attr], f)) {
            continue;
        }
        GXSetVtxAttrFmt(fmt, static_cast<GXAttr>(attr), f.cnt, f.type, f.frac);
        s_appliedVtxAttrFmt[fmt][attr] = f;
    }
    s_appliedVtxAttrFmtValid = true;
    s_vtxAttrFmtFastMask |= fmtBit;
}

static void ApplyAuroraVtxAttrFmtAll() {
    for (int fmt = 0; fmt < 8; ++fmt) {
        ApplyAuroraVtxAttrFmt(static_cast<GXVtxFmt>(fmt));
    }
}

static void ApplyAuroraVtxAttrFmtForDisplayList(GXVtxFmt fmt, bool mixed) {
    if (!mixed && fmt < GX_MAX_VTXFMT) {
        ApplyAuroraVtxAttrFmt(fmt);
        return;
    }
    ApplyAuroraVtxAttrFmtAll();
}

static void SubmitLytDrawPacket(const uint8_t* packet, uint32_t packetBytes) {
    if (packet == nullptr || packetBytes == 0) {
        return;
    }
    EnsureAuroraFrameActive();
    ApplyAuroraVtxDesc();
    ApplyAuroraVtxAttrFmtForDisplayList(GX_VTXFMT0, false);
    EnsureDefaultGxAlphaCompare();

    GXCallDisplayList(packet, packetBytes);
    GXMarkFrameWork();
    SyncAppliedVtxStateFromHleReal();
}

// A span inside one fully mapped 1 MiB page resolves straight from the page bias, the pointer
// Contains + GuestToHostPtr would give after two table lookups. Ported from WiiCompiled #403.
static bool GxDlPageBiasEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("RE4_GX_DL_PAGE_BIAS");
        return !(env != nullptr && env[0] == '0');
    }();
    return enabled;
}

static const uint8_t* ResolveDisplayListArray(uint32_t base, uint32_t span) {
#if !defined(__APPLE__)
    if (GxDlPageBiasEnabled() && base != 0 && span != 0) {
        const uint32_t page = base >> MemoryInline::kPageShift;
        const uint32_t last = base + span - 1u;
        if (last >= base && (last >> MemoryInline::kPageShift) == page) {
            if (const uintptr_t bias = MemoryInline::g_fullPageBias[page]; bias != 0) {
                return reinterpret_cast<const uint8_t*>((bias - 1u) + base);
            }
        }
    }
#endif
    if (!Memory::Contains(base, span)) {
        return nullptr;
    }
    return static_cast<const uint8_t*>(GuestToHostPtr(base, span));
}

// Ported from SB3Utage commits 8778557 and 0120981: shared diag helper + apply every seen indexed array.
static void RecordIndexedArrayDiag(GXAttr gxAttr, const VtxAttrFmt& fmt, const HleGxState::VtxArray& arr,
                                   uint32_t count) {
    if (gxAttr == GX_VA_POS && fmt.type == GX_F32) {
        const int n = fmt.cnt == GX_POS_XY ? 2 : 3;
        for (uint32_t i = 0; i < count; ++i) {
            float comps[3]{};
            for (int c = 0; c < n; ++c) {
                comps[c] = ReadArrayComp(arr.base + i * arr.stride + c * 4u, GX_F32, 0);
            }
            VPosDiagRecord(arr.base, arr.stride, i, comps, n, true);
        }
    }
    if (gxAttr == GX_VA_NRM || gxAttr == GX_VA_CLR0) {
        struct AttrStat { uint64_t n = 0; double len = 0, rgba[4]{}; uint64_t shortLen = 0; uint32_t base = 0, stride = 0, type = 0; };
        static AttrStat s_stat[2][2];
        static auto s_last = std::chrono::steady_clock::now();
        const uint32_t posBase = g_hleGxState.vtxArray[GX_VA_POS].base;
        const int isChar = (posBase >= 0x81200000u && posBase < 0x81400000u) ? 1 : 0;
        AttrStat& st = s_stat[gxAttr == GX_VA_NRM ? 0 : 1][isChar];
        st.base = arr.base;
        st.stride = arr.stride;
        st.type = static_cast<uint32_t>(fmt.type) | (static_cast<uint32_t>(fmt.cnt) << 4) | (static_cast<uint32_t>(fmt.frac) << 8);
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t a = arr.base + i * arr.stride;
            if (gxAttr == GX_VA_NRM) {
                const float x = ReadArrayComp(a, fmt.type, fmt.frac);
                const float y = ReadArrayComp(a + GetCompSizeBytes(fmt.type), fmt.type, fmt.frac);
                const float z = ReadArrayComp(a + 2 * GetCompSizeBytes(fmt.type), fmt.type, fmt.frac);
                const double l = std::sqrt(double(x) * x + double(y) * y + double(z) * z);
                st.len += l;
                st.shortLen += l < 0.5 ? 1 : 0;
            } else {
                for (int c = 0; c < 4; ++c) st.rgba[c] += Memory::Read8(a + c);
            }
            ++st.n;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last >= std::chrono::seconds(2)) {
            s_last = now;
            for (int k = 0; k < 2; ++k) {
                const AttrStat& s = s_stat[0][k];
                const AttrStat& c = s_stat[1][k];
                RT_LOGF(RT_TAG_GX,
                        "vattr %s nrm n=%llu avgLen=%.3f short=%llu base=%08X str=%u fmt=%X | clr0 n=%llu avg=(%.0f %.0f %.0f %.0f) base=%08X str=%u fmt=%X\n",
                        k ? "CHAR" : "other", (unsigned long long)s.n, s.n ? s.len / s.n : 0.0,
                        (unsigned long long)s.shortLen, s.base, s.stride, s.type, (unsigned long long)c.n,
                        c.n ? c.rgba[0] / c.n : 0.0, c.n ? c.rgba[1] / c.n : 0.0, c.n ? c.rgba[2] / c.n : 0.0,
                        c.n ? c.rgba[3] / c.n : 0.0, c.base, c.stride, c.type);
            }
            for (auto& row : s_stat) for (auto& s : row) s = AttrStat{};
        }
    }
}

static bool ApplySeenIndexedArrays() {
    static const bool s_on = [] {
        const char* env = std::getenv("RE4_GX_APPLY_SEEN");
        return env == nullptr || env[0] != '0';
    }();
    return s_on;
}

static bool ApplyAuroraArraysForDisplayList(const std::array<uint32_t, GX_VA_MAX_ATTR>& maxIdx,
                                            const std::array<bool, GX_VA_MAX_ATTR>& sawIdx,
                                            GXVtxFmt vtxfmt,
                                            bool vtxfmtMixed,
                                            uint32_t sawIdxMask = 0x03FFFFFFu) {
    // Packed copies are read when the draw decodes. With the GX thread that is later than the next
    // display list, so each slot keeps a GX fence and is reused (or resized, which frees the old
    // bytes) only after the GX thread has passed it. Two slots were overwritten mid-flight: flicker.
    // Eight made the game thread wait for the GX thread 23-35 times a frame (4-8 ms on a Redmi Note
    // 12 Pro in battle): a battle packs a few hundred arrays a frame, so the ring holds a frame's worth.
    constexpr uint32_t kPackedSlots = 512;
    struct PackedSlot {
        std::vector<uint8_t> bytes;
        uint64_t fence = 0;
        uint32_t elemSize = 0;
    };
    static std::array<std::array<PackedSlot, kPackedSlots>, GX_VA_MAX_ATTR> s_packedArrays;
    static std::array<uint32_t, GX_VA_MAX_ATTR> s_packedArrayCursor{};
    static const bool s_gxThread = AuroraGxThreadEnabled();
    // Slots the previous call packed: its display list has been queued by now, so one fence
    // after it covers them all.
    static std::array<uint64_t*, GX_VA_MAX_ATTR> s_packedPending{};
    static bool s_anyPackedPending = false;
    if (s_anyPackedPending) {
        const uint64_t fence = AuroraGxThreadMarkLazy();
        for (auto& pending : s_packedPending) {
            if (pending != nullptr) *pending = fence;
            pending = nullptr;
        }
        s_anyPackedPending = false;
    }
    bool ok = true;
    if (vtxfmt >= GX_MAX_VTXFMT) {
        vtxfmt = g_hleGxState.currentVtxFmt;
    }
    for (uint32_t remaining = sawIdxMask & 0x03FFFFFFu; remaining != 0; remaining &= remaining - 1u) {
        const int attr = __builtin_ctz(remaining);
        const GXAttrType type = g_hleGxState.vtxDesc[attr];
        if (!sawIdx[attr]) continue;
        if (type != GX_INDEX8 && type != GX_INDEX16 && !ApplySeenIndexedArrays()) continue;
        const auto& arr = g_hleGxState.vtxArray[attr];
        if (arr.base == 0 || arr.stride == 0) { ok = false; continue; }
        const uint32_t count = maxIdx[attr] + 1u;
        const GXAttr gxAttr = static_cast<GXAttr>(attr);
        const auto& fmt = g_hleGxState.vtxAttrFmt[vtxfmt][attr];
        const uint32_t elemSize = GetIndexedAttrElementSizeBytes(gxAttr, fmt);
        if (elemSize == 0) {
            ok = false;
            continue;
        }
        const uint32_t span = (count > 0) ? (static_cast<uint32_t>((count - 1u) * arr.stride) + elemSize) : 0u;
        // GX thread: the game rewrites small arrays (a single 6-byte vertex was caught) right after
        // queuing the draw, without a cache flush. Copy those at queue time instead of handing the
        // GX thread a pointer into live guest RAM.
        static const uint32_t kSnapshotMaxBytes = [] {
            const char* env = std::getenv("RE4_GX_SNAPSHOT_BYTES");
            return env != nullptr ? static_cast<uint32_t>(std::max(0, std::atoi(env))) : 256u;
        }();
        const bool needsPack = arr.stride > 0xffu || (s_gxThread && span <= kSnapshotMaxBytes);
        const uint8_t* hostPtr = ResolveDisplayListArray(arr.base, span);
        if (!hostPtr) {
            ok = false;
            continue;
        }
        if (gxAttr == GX_VA_POS && fmt.type == GX_F32 && VPosDiagEnabled()) {
            const int n = fmt.cnt == GX_POS_XY ? 2 : 3;
            for (uint32_t i = 0; i < count; ++i) {
                float comps[3]{};
                for (int c = 0; c < n; ++c) {
                    comps[c] = ReadArrayComp(arr.base + i * arr.stride + c * 4u, GX_F32, 0);
                }
                VPosDiagRecord(arr.base, arr.stride, i, comps, n, true);
            }
        }
        if ((gxAttr == GX_VA_NRM || gxAttr == GX_VA_CLR0) && VPosDiagEnabled()) {
            struct AttrStat { uint64_t n = 0; double len = 0, rgba[4]{}; uint64_t shortLen = 0; uint32_t base = 0, stride = 0, type = 0; };
            static AttrStat s_stat[2][2];
            static auto s_last = std::chrono::steady_clock::now();
            const uint32_t posBase = g_hleGxState.vtxArray[GX_VA_POS].base;
            const int isChar = (posBase >= 0x81200000u && posBase < 0x81400000u) ? 1 : 0;
            AttrStat& st = s_stat[gxAttr == GX_VA_NRM ? 0 : 1][isChar];
            st.base = arr.base;
            st.stride = arr.stride;
            st.type = static_cast<uint32_t>(fmt.type) | (static_cast<uint32_t>(fmt.cnt) << 4) | (static_cast<uint32_t>(fmt.frac) << 8);
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t a = arr.base + i * arr.stride;
                if (gxAttr == GX_VA_NRM) {
                    const float x = ReadArrayComp(a, fmt.type, fmt.frac);
                    const float y = ReadArrayComp(a + GetCompSizeBytes(fmt.type), fmt.type, fmt.frac);
                    const float z = ReadArrayComp(a + 2 * GetCompSizeBytes(fmt.type), fmt.type, fmt.frac);
                    const double l = std::sqrt(double(x) * x + double(y) * y + double(z) * z);
                    st.len += l;
                    st.shortLen += l < 0.5 ? 1 : 0;
                } else {
                    for (int c = 0; c < 4; ++c) st.rgba[c] += Memory::Read8(a + c);
                }
                ++st.n;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - s_last >= std::chrono::seconds(2)) {
                s_last = now;
                for (int k = 0; k < 2; ++k) {
                    const AttrStat& s = s_stat[0][k];
                    const AttrStat& c = s_stat[1][k];
                    RT_LOGF(RT_TAG_GX,
                            "vattr %s nrm n=%llu avgLen=%.3f short=%llu base=%08X str=%u fmt=%X | clr0 n=%llu avg=(%.0f %.0f %.0f %.0f) base=%08X str=%u fmt=%X\n",
                            k ? "CHAR" : "other", (unsigned long long)s.n, s.n ? s.len / s.n : 0.0,
                            (unsigned long long)s.shortLen, s.base, s.stride, s.type, (unsigned long long)c.n,
                            c.n ? c.rgba[0] / c.n : 0.0, c.n ? c.rgba[1] / c.n : 0.0, c.n ? c.rgba[2] / c.n : 0.0,
                            c.n ? c.rgba[3] / c.n : 0.0, c.base, c.stride, c.type);
                }
                for (auto& row : s_stat) for (auto& s : row) s = AttrStat{};
            }
        }
        // Aurora's storage-fetch shaders consume guest big-endian bytes directly
        // and honor the array stride. Keep the backing pointer stable so per-frame
        // storage uploads can be cached instead of repacking every display-list call.
        if (!needsPack) {
            ApplyAuroraArrayIfChanged(gxAttr, hostPtr, span, static_cast<uint8_t>(arr.stride));
            continue;
        }
        if (s_gxThread) {
            // The same small array again (a mesh drawn in pieces, or the same model next frame):
            // keep the current snapshot. Its pointer stays put, so aurora sees no array change
            // (no GXSetArray packet, draws keep merging) and its in-frame upload is reused.
            auto& cur = s_packedArrays[attr][s_packedArrayCursor[attr] % kPackedSlots];
            if (cur.elemSize == elemSize && cur.bytes.size() == static_cast<size_t>(count) * elemSize) {
                bool same = true;
                for (uint32_t i = 0; i < count && same; ++i) {
                    same = std::memcmp(cur.bytes.data() + static_cast<size_t>(i) * elemSize,
                                       hostPtr + static_cast<size_t>(i) * arr.stride, elemSize) == 0;
                }
                if (same) {
                    ApplyAuroraArrayIfChanged(gxAttr, cur.bytes.data(), static_cast<uint32_t>(cur.bytes.size()),
                                              static_cast<uint8_t>(elemSize));
                    s_packedPending[attr] = &cur.fence;
                    s_anyPackedPending = true;
                    continue;
                }
            }
        }
        auto& slot = s_packedArrays[attr][++s_packedArrayCursor[attr] % (s_gxThread ? kPackedSlots : 2u)];
        if (slot.fence != 0) {
            if (!AuroraGxThreadMarkReached(slot.fence)) AuroraGxThreadWaitMark(slot.fence);
            slot.fence = 0;
        }
        auto& packed = slot.bytes;
        if (!PackIndexedAttrData(hostPtr, arr.stride, count, elemSize, packed)) {
            slot.elemSize = 0;
            ok = false;
            continue;
        }
        slot.elemSize = elemSize;
        ApplyAuroraArrayIfChanged(gxAttr, packed.data(), static_cast<uint32_t>(packed.size()), static_cast<uint8_t>(elemSize));
        if (s_gxThread) {
            s_packedPending[attr] = &slot.fence;
            s_anyPackedPending = true;
        }
    }
    return ok;
}

static bool ApplyAuroraIndexedXFArraysForDisplayList(const std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfIdx,
                                                     const std::array<uint32_t, GX_VA_MAX_ATTR>& maxXfBytes,
                                                     const std::array<bool, GX_VA_MAX_ATTR>& sawXfIdx,
                                                     uint8_t sawXfMask = 0x0Fu) {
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
        const uint64_t fence = AuroraGxThreadMarkLazy();
        for (auto& pending : s_xfPackedPending) {
            if (pending != nullptr) *pending = fence;
            pending = nullptr;
        }
        s_anyXfPackedPending = false;
    }
    if (sawXfMask == 0) {
        return true;
    }

    bool ok = true;
    for (int attr = GX_POS_MTX_ARRAY; attr <= GX_LIGHT_ARRAY; ++attr) {
        if (!sawXfIdx[attr]) {
            continue;
        }
        const auto& arr = g_hleGxState.vtxArray[attr];
        const uint32_t bytes = maxXfBytes[attr];
        if (arr.base == 0 || arr.stride == 0 || bytes == 0) {
            ok = false;
            continue;
        }
        const uint32_t span = maxXfIdx[attr] * arr.stride + bytes;
        const uint8_t* hostPtr = ResolveDisplayListArray(arr.base, span);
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
                if (!AuroraGxThreadMarkReached(slot.fence)) AuroraGxThreadWaitMark(slot.fence);
                slot.fence = 0;
            }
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

} // namespace

extern "C" void GxNotifyDisplayListMemoryWrite(uint32_t addr, uint32_t size) {
    GxGuestWrite::NotifyWrite(addr, size);
}

static void LogDlWalkOnce(uint32_t listAddr, const uint8_t* data, uint32_t nbytes) {
    static std::unordered_map<uint64_t, uint32_t> s_seen;
    const CpuContext* cpu = TryGetCpuContext();
    const uint32_t lr = cpu ? cpu->lr : 0;
    const uint64_t key = (static_cast<uint64_t>(lr) << 32) | (g_hleGxState.vtxArray[GX_VA_POS].base >> 16);
    if (nbytes < 12 || s_seen.size() >= 96 || !s_seen.emplace(key, nbytes).second) return;
    RT_LOGF(RT_TAG_GX, "dlwalk caller lr=%08X\n", lr);
    char desc[160];
    int n = 0;
    for (int attr = 0; attr < 26 && n < (int)sizeof(desc) - 12; ++attr) {
        if (g_hleGxState.vtxDesc[attr] != GX_NONE) {
            n += std::snprintf(desc + n, sizeof(desc) - n, " a%d:t%d", attr, (int)g_hleGxState.vtxDesc[attr]);
        }
    }
    uint32_t pos = 0, draws = 0, verts = 0, posOff = 0, maxPos = 0, firstVs = 0, firstOp = 0;
    const char* stop = "end";
    while (pos < nbytes) {
        const uint8_t cmd = data[pos++];
        const uint8_t op = cmd & 0xF8;
        if (cmd == 0 || op == 0x40 || op == 0x48) continue;
        if (op == 0x08) { pos += 5; continue; }
        if (cmd == 0x61) { pos += 4; continue; }
        if (op == 0x10) {
            if (pos + 4 > nbytes) { stop = "xf-trunc"; break; }
            pos += 4u + (ReadBE16(data + pos) + 1u) * 4u;
            continue;
        }
        if (op >= 0x20 && op <= 0x38) { pos += 4; continue; }
        if (op >= 0x80 && op <= 0xB8) {
            const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & 7);
            const uint32_t vs = CalcDLVertexSize(fmt);
            if (pos + 2 > nbytes || vs == 0) { stop = "draw-trunc"; break; }
            const uint32_t cnt = ReadBE16(data + pos);
            pos += 2;
            if (draws++ == 0) {
                firstVs = vs;
                firstOp = cmd;
                for (int attr = 0; attr < GX_VA_POS; ++attr) {
                    const auto t = g_hleGxState.vtxDesc[attr];
                    posOff += t == GX_NONE ? 0u : t == GX_INDEX16 ? 2u : 1u;
                }
            }
            for (uint32_t v = 0; v < cnt && pos + posOff + 2 <= nbytes; ++v) {
                maxPos = std::max<uint32_t>(maxPos, ReadBE16(data + pos + v * vs + posOff));
            }
            verts += cnt;
            pos += cnt * vs;
            continue;
        }
        stop = "unknown-op";
        RT_LOGF(RT_TAG_GX, "dlwalk %08X unknown op %02X at +%X\n", listAddr, cmd, pos - 1);
        break;
    }
    const auto& pf = g_hleGxState.vtxAttrFmt[firstOp & 7][GX_VA_POS];
    RT_LOGF(RT_TAG_GX,
            "dlwalk %08X n=%u%s fmt=%u vs=%u draws=%u verts=%u stop=%s at=%u posfmt=c%d/t%d posArr=%08X/%u maxPosIdx=%u head=%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X\n",
            listAddr, nbytes, desc, firstOp & 7, firstVs, draws, verts, stop, pos, (int)pf.cnt, (int)pf.type,
            g_hleGxState.vtxArray[GX_VA_POS].base, g_hleGxState.vtxArray[GX_VA_POS].stride, maxPos,
            data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7], data[8], data[9], data[10],
            data[11]);
}

// Ported from SB3Utage commits 8778557, 6835da5, 0120981: split scan-cache v2 + packed arrays arena.
#include "gx_dl_scan_v2.inc"

extern "C" void GX__CallDisplayList_80172f64(uint32_t listAddr, uint32_t nbytes) {
    ++g_gxHleCounters.dlCalls;
    if (nbytes == 0 || listAddr == 0) return;
    CheckGxHleThread();
    try {
        const uint8_t* list = static_cast<const uint8_t*>(GuestToHostPtr(listAddr, nbytes));
        if (!list) return;
        if (DlScanV2Enabled()) {
            CallDisplayListV2(list, listAddr, nbytes);
            return;
        }

        const bool allowScanCache = nbytes <= kDlScanCacheMaxEntryBytes;
        const uint64_t scanLayoutHash = allowScanCache ? HashScanLayoutState() : 0;
        // The digest is computed lazily inside the probe: an entry whose covering
        // write-tracking granules have not moved since it was stored keeps its
        // recorded digest and skips the XXH3 pass over the whole list entirely.
        DlScanCacheProbe probe =
            allowScanCache ? ProbeDlScanCache(list, listAddr, nbytes, scanLayoutHash)
                           : DlScanCacheProbe{};
        const DlScanCacheRecord* cached = probe.record;
        g_gxHleCounters.dlCacheHits += cached != nullptr;

        // Ported from SB3Utage commit 4bc6920: cache register-only display lists.
        static const bool s_cacheRegisterOnly = [] {
            const char* env = std::getenv("RE4_DL_CACHE_REGONLY");
            const bool on = (env == nullptr || env[0] != '0') && std::getenv("RE4_DL_SOFT") == nullptr;
            RT_LOGF(RT_TAG_GX, "register-only display-list cache %s\n", on ? "on" : "off");
            return on;
        }();
        const bool useRegisterOnlyCache = s_cacheRegisterOnly && allowScanCache && cached == nullptr;
        const bool registerOnlyHit =
            useRegisterOnlyCache && ProbeDlRegisterOnlyCache(list, listAddr, nbytes, probe);

        // The scan a cached record came from already walked the list for this,
        // so only a miss pays for DisplayListMayContainDraw.
        bool hasNestedDl = false;
        const bool mayContainDraw = (cached != nullptr) ? cached->mayContainDraw
                                    : registerOnlyHit   ? false
                                                        : DisplayListMayContainDraw(list, nbytes, &hasNestedDl);
        if (!mayContainDraw) {
            if (registerOnlyHit) {
                ++g_gxHleCounters.dlRegisterOnlyHits;
            } else if (cached == nullptr) {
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
            // The republish is required even for register-only lists (verified by
            // experiment: dropping it corrupts in-race geometry decode). It is
            // instead memoized inside SyncAppliedVtxStateFromHleReal, so a run of
            // register-only lists between draws pays for at most one mirror copy.
            SyncAppliedVtxStateFromHleReal();
            return;
        }
        if (VPosDiagEnabled() && g_hleGxState.vtxDesc[GX_VA_POS] == GX_INDEX16) {
            LogDlWalkOnce(listAddr, list, nbytes);
        }
        static const bool soft = std::getenv("RE4_DL_SOFT") != nullptr;
        if (soft) {
            if (static bool s_softLogged = false; !s_softLogged) {
                s_softLogged = true;
                RT_LOGF(RT_TAG_GX, "RE4_DL_SOFT on: display lists decoded per vertex\n");
            }
            EnsureAuroraFrameActive();
            GXMarkFrameWork();
            InvalidateAppliedAuroraState();
            ParseDisplayList(list, nbytes);
            InvalidateAppliedAuroraState();
            return;
        }
        const bool fastPath = GxFastPathEnabled();
        // On a scan-cache hit, point directly at cached->result's arrays instead of zero-initing
        // and copying 364 bytes of index arrays on the stack every display list.
        std::optional<DlScanCacheEntry> missScratch;
        const std::array<uint32_t, GX_VA_MAX_ATTR>* maxIdxPtr = nullptr;
        const std::array<bool, GX_VA_MAX_ATTR>* sawIdxPtr = nullptr;
        const std::array<uint32_t, GX_VA_MAX_ATTR>* maxXfIdxPtr = nullptr;
        const std::array<uint32_t, GX_VA_MAX_ATTR>* maxXfBytesPtr = nullptr;
        const std::array<bool, GX_VA_MAX_ATTR>* sawXfIdxPtr = nullptr;
        uint32_t sawIdxMask = 0x03FFFFFFu;
        uint8_t sawXfMask = 0x0Fu;
        GXVtxFmt dlVtxFmt = GX_MAX_VTXFMT; bool dlVtxFmtMixed = false;
        bool dlHasNestedDl = false;
        bool dlHasArrayStateWrites = false;
        bool dlHasCpWrites = false;

        // Optional: a snapshot is ~2.5 KB of default-initialised members, and building one on every
        // call (most never capture) was an eighth of this function's own time.
        std::optional<HleGxVertexStateSnapshot> stateBeforeScan;

        bool scanOk = false;
        bool needsFlatten = false;
        bool flattenOk = false;
        const uint8_t* auroraStream = nullptr;
        uint32_t auroraStreamBytes = 0;
        if (cached != nullptr) {
            const auto& entry = cached->result;
            scanOk = entry.scanOk;
            if (fastPath) {
                maxIdxPtr = &entry.maxIdx;
                sawIdxPtr = &entry.sawIdx;
                maxXfIdxPtr = &entry.maxXfIdx;
                maxXfBytesPtr = &entry.maxXfBytes;
                sawXfIdxPtr = &entry.sawXfIdx;
                sawIdxMask = entry.sawIdxMask;
                sawXfMask = entry.sawXfMask;
            } else {
                missScratch.emplace(entry);
                maxIdxPtr = &missScratch->maxIdx;
                sawIdxPtr = &missScratch->sawIdx;
                maxXfIdxPtr = &missScratch->maxXfIdx;
                maxXfBytesPtr = &missScratch->maxXfBytes;
                sawXfIdxPtr = &missScratch->sawXfIdx;
            }
            dlVtxFmt = entry.dlVtxFmt;
            dlVtxFmtMixed = entry.dlVtxFmtMixed;
            dlHasNestedDl = entry.dlHasNestedDl;
            dlHasArrayStateWrites = entry.dlHasArrayStateWrites;
            dlHasCpWrites = entry.dlHasCpWrites;
            needsFlatten = entry.needsFlatten;
            flattenOk = entry.flattenOk;
            // A scan/flatten only mutates HLE vertex state through the CP writes
            // embedded in the list. Replaying the recorded writes in stream order
            // lands g_hleGxState exactly where the uncached path would have left it.
            if (dlHasCpWrites) {
                stateBeforeScan.emplace(CaptureGxVertexStateForCpWrites(cached->cpWrites));
            }
            for (const auto& write : cached->cpWrites) {
                ApplyCpRegWrite(write.reg, write.value);
            }
            if (needsFlatten && flattenOk) {
                if (entry.flattenVerbatim) {
                    auroraStream = list;
                    auroraStreamBytes = nbytes;
                } else {
                    auroraStream = cached->flattened.data();
                    auroraStreamBytes = static_cast<uint32_t>(cached->flattened.size());
                }
            }
        } else {
            missScratch.emplace();
            auto& maxIdx = missScratch->maxIdx;
            auto& sawIdx = missScratch->sawIdx;
            auto& maxXfIdx = missScratch->maxXfIdx;
            auto& maxXfBytes = missScratch->maxXfBytes;
            auto& sawXfIdx = missScratch->sawXfIdx;
            std::vector<DlCpWrite> cpWrites{};
            // The scan discovers the list's CP writes as it walks, so this path
            // cannot narrow the snapshot the way the cached one does.
            stateBeforeScan.emplace(CaptureGxVertexState());
            scanOk = ScanDisplayListMaxIndices(list, nbytes, maxIdx, sawIdx, maxXfIdx, maxXfBytes, sawXfIdx,
                                               &dlVtxFmt, &dlVtxFmtMixed, &dlHasNestedDl,
                                               &dlHasArrayStateWrites, &dlHasCpWrites, &cpWrites);
            uint32_t computedSawIdxMask = 0;
            for (int attr = 0; attr < 26; ++attr) {
                if (sawIdx[attr]) computedSawIdxMask |= (1u << attr);
            }
            uint8_t computedSawXfMask = 0;
            for (int attr = GX_POS_MTX_ARRAY; attr <= GX_LIGHT_ARRAY; ++attr) {
                if (sawXfIdx[attr]) computedSawXfMask |= static_cast<uint8_t>(1u << (attr - GX_POS_MTX_ARRAY));
            }
            if (fastPath) {
                sawIdxMask = computedSawIdxMask;
                sawXfMask = computedSawXfMask;
            }
            maxIdxPtr = &maxIdx;
            sawIdxPtr = &sawIdx;
            maxXfIdxPtr = &maxXfIdx;
            maxXfBytesPtr = &maxXfBytes;
            sawXfIdxPtr = &sawXfIdx;
            needsFlatten = dlHasNestedDl || dlHasArrayStateWrites || dlHasCpWrites;
            bool flattenVerbatim = true;
            auto& flattened = FlattenDisplayListScratch();
            if (needsFlatten) {
                RestoreGxVertexState(*stateBeforeScan);
                flattened.clear();
                flattenOk = FlattenDisplayListForAurora(list, nbytes, flattened, dlHasArrayStateWrites,
                                                        &flattenVerbatim);
                if (flattenOk) {
                    if (flattenVerbatim) {
                        auroraStream = list;
                        auroraStreamBytes = nbytes;
                    } else {
                        auroraStream = flattened.data();
                        auroraStreamBytes = static_cast<uint32_t>(flattened.size());
                    }
                }
            }
            // Nested lists stay uncached: the digest only covers the outer list, so a
            // rewritten callee would go undetected. Everything else is cacheable since the
            // scan/flatten are pure functions of the list bytes and the layout-hash cache key.
            if (allowScanCache && scanOk && !dlHasNestedDl && (!needsFlatten || flattenOk)) {
                DlScanCacheEntry entry{};
                entry.listAddr = CanonicalizeGxMainRamAddress(listAddr);
                entry.nbytes = nbytes;
                entry.layoutHash = scanLayoutHash;
                entry.maxIdx = maxIdx;
                entry.sawIdx = sawIdx;
                entry.maxXfIdx = maxXfIdx;
                entry.maxXfBytes = maxXfBytes;
                entry.sawXfIdx = sawXfIdx;
                entry.sawIdxMask = computedSawIdxMask;
                entry.sawXfMask = computedSawXfMask;
                entry.dlVtxFmt = dlVtxFmt;
                entry.dlVtxFmtMixed = dlVtxFmtMixed;
                entry.dlHasNestedDl = dlHasNestedDl;
                entry.dlHasArrayStateWrites = dlHasArrayStateWrites;
                entry.dlHasCpWrites = dlHasCpWrites;
                entry.scanOk = scanOk;
                entry.needsFlatten = needsFlatten;
                entry.flattenOk = flattenOk;
                entry.flattenVerbatim = flattenVerbatim;
                const bool storeFlattened = needsFlatten && flattenOk && !flattenVerbatim;

                const uint64_t contentDigest =
                    probe.digestValid ? probe.contentDigest : DlContentDigest(list, nbytes);
                StoreDlScanCache(listAddr, nbytes, scanLayoutHash, contentDigest,
                                 probe.writeGeneration, mayContainDraw, entry, std::move(cpWrites),
                                 storeFlattened ? flattened.data() : nullptr,
                                 storeFlattened ? static_cast<uint32_t>(flattened.size()) : 0u);
            }
        }

        if (needsFlatten) {
            bool flattenApplyOk = flattenOk && scanOk && auroraStream != nullptr && auroraStreamBytes != 0;
            if (flattenApplyOk) {
                ApplyAuroraVtxDesc();
                ApplyAuroraVtxAttrFmtForDisplayList(dlVtxFmt, dlVtxFmtMixed);
                const bool flattenArraysOk =
                    ApplyAuroraArraysForDisplayList(*maxIdxPtr, *sawIdxPtr, dlVtxFmt, dlVtxFmtMixed, sawIdxMask);
                const bool flattenXfOk =
                    ApplyAuroraIndexedXFArraysForDisplayList(*maxXfIdxPtr, *maxXfBytesPtr, *sawXfIdxPtr, sawXfMask);
                flattenApplyOk = flattenArraysOk && flattenXfOk;
            }
            if (flattenApplyOk) {
                EnsureAuroraFrameActive();
                GXMarkFrameWork();
                GXCallDisplayList(auroraStream, auroraStreamBytes);
                // No flip back to GX_DIRECT here
                SyncAppliedVtxStateFromHleReal();
                return;
            }

        } else {
            bool applyOk = scanOk;
            bool arraysOk = false;
            bool xfOk = false;
            if (scanOk) {
                ApplyAuroraVtxDesc();
                ApplyAuroraVtxAttrFmtForDisplayList(dlVtxFmt, dlVtxFmtMixed);
                arraysOk = ApplyAuroraArraysForDisplayList(*maxIdxPtr, *sawIdxPtr, dlVtxFmt, dlVtxFmtMixed, sawIdxMask);
                xfOk = ApplyAuroraIndexedXFArraysForDisplayList(*maxXfIdxPtr, *maxXfBytesPtr, *sawXfIdxPtr, sawXfMask);
                applyOk = arraysOk && xfOk;
            }
            if (applyOk) {
                EnsureAuroraFrameActive();
                GXMarkFrameWork();
                GXCallDisplayList(list, nbytes);

                SyncAppliedVtxStateFromHleReal();
                return;
            }

        }

        if (stateBeforeScan) {
            RestoreGxVertexState(*stateBeforeScan);
        }
        EnsureAuroraFrameActive();
        GXMarkFrameWork();
        InvalidateAppliedAuroraState();
        ParseDisplayList(list, nbytes);
        InvalidateAppliedAuroraState();
    } catch (...) {}
}

PPC_NATIVE_OVERRIDE_VOID(801A5FAC, GX__CallDisplayList_80172f64, (uint32_t listAddr, uint32_t nbytes), (listAddr, nbytes));

extern "C" void nw4r__lyt__detail__DrawQuad_800847c0(CpuContext* ctx) {
    uint32_t colors[4];
    const uint32_t colorAddr = ctx->gpr[7];
    const uint32_t* colorPtr = nullptr;
    if (colorAddr != 0) {
        colors[0] = ReadLytColor(colorAddr, 0);
        colors[1] = ReadLytColor(colorAddr, 1);
        colors[2] = ReadLytColor(colorAddr, 2);
        colors[3] = ReadLytColor(colorAddr, 3);
        colorPtr = colors;
    }

    EmitLytDrawQuad(ctx->gpr[3], ctx->gpr[4], static_cast<int32_t>(ctx->gpr[5]), ctx->gpr[6], colorPtr);
}


extern "C" void nw4r__lyt__detail__DrawQuad_80084d20(CpuContext* ctx) {
    uint32_t colors[4];
    const uint32_t colorAddr = ctx->gpr[7];
    const uint32_t* colorPtr = nullptr;
    if (colorAddr != 0) {
        const uint32_t alpha = ctx->gpr[8];
        colors[0] = ReadModulatedLytColor(colorAddr, 0, alpha);
        colors[1] = ReadModulatedLytColor(colorAddr, 1, alpha);
        colors[2] = ReadModulatedLytColor(colorAddr, 2, alpha);
        colors[3] = ReadModulatedLytColor(colorAddr, 3, alpha);
        colorPtr = colors;
    }

    EmitLytDrawQuad(ctx->gpr[3], ctx->gpr[4], static_cast<int32_t>(ctx->gpr[5]), ctx->gpr[6], colorPtr);
}

