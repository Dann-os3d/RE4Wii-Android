// Mods: Ganado hit reactions of the 2023 remake from a mod pack's melee/react.dat ("RE9 Finishers").
//
// Follows CubeEvil4's mod fork (runtime/react.cpp, patch 0925, GPL-3.0):
// when a Ganado (em10..em20, excluding em18) enters Dm_Small (r_no_0 == 2, r_no_1 == 0, r_no_2 == 0)
// and calls MotionSetCore(em, &em->Motion, m0, m1, 6, flag, 0), replaces m0/m1 with a remake flinch
// matching the hit zone (classes 0..11) and generates a big-endian sequence preserving the game's
// sequence flags (Free 1 water splash, 2 bent-over prompt window, 4 early end, 0x80 fall) and SE at
// matching relative frame positions. Leaves kneel (0x51), falling sequences (Free 0x80), shield
// carriers (pShield != 0), and chainsaw holders (Wep_type == 4) untouched.
//
// Wii offsets verified from em10.rel Dm_Small (func_96024B14):
//   cEm::pos (+0x94), ang.y (+0xA4), r_no_0..2 (+0xFC..+0xFE), id (+0x100), type (+0x101),
//   Motion (+0x1D8), dmg.m_PosFrom (+0x32C), dmg.m_pDamageYarare (+0x33C -> parts_no s16 +0x26),
//   subArc (+0x37C), FREE_EM10::pShield (+0x614), Wep_type (+0x7B3).
// Because all 16 Ganado RELs (em10..em20) call main.dol MotionSetCore (0x8011C310), filtering there
// covers every Ganado variant in the game (village, castle, island) under Remake::On().
#include "memory.h"
#include "remake_gate.h"
#include "runtime_log.h"
#include "system_bridge.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace RemakeReact {
namespace {

constexpr int kClasses = 12;
constexpr int kPerClass = 4;
constexpr int kSeqMax = 160;
constexpr int kSeqs = 24;
constexpr uint32_t kSeqStride = 0x410u;  // 4 + 255 * 4 bytes (well within kRemakeReactSeqSize)

constexpr uint32_t kEmPosOffset = 0x94u;
constexpr uint32_t kEmAngYOffset = 0xA4u;
constexpr uint32_t kEmRno0Offset = 0xFCu;
constexpr uint32_t kEmIdOffset = 0x100u;
constexpr uint32_t kEmTypeOffset = 0x101u;
constexpr uint32_t kEmMotionOffset = 0x1D8u;
constexpr uint32_t kEmDmgPosFromOffset = 0x32Cu;
constexpr uint32_t kEmDmgYarareOffset = 0x33Cu;
constexpr uint32_t kEmSubArcOffset = 0x37Cu;
constexpr uint32_t kEmShieldOffset = 0x614u;
constexpr uint32_t kEmWepTypeOffset = 0x7B3u;
constexpr uint32_t kYararePartsNoOffset = 0x26u;

bool g_loaded = false;
uint32_t g_mot[kClasses][kPerClass] = {};
uint16_t g_last[kClasses][kPerClass] = {};
int g_num[kClasses] = {};
int g_count = 0;

uint32_t g_seqOwner[kSeqs] = {};
int g_nextSeq = 0;
uint32_t g_seed = 0x6C8E9CF5u;
uint32_t g_said = 0;

bool GuestPtr(uint32_t p) {
    return (p >= Memory::kMem1CachedBase && p < Memory::kMem1CachedBase + Memory::kMem1Size) ||
           (p >= Memory::kMem2CachedBase && p < Memory::kMem2CachedEnd);
}

uint8_t* Guest(uint32_t addr, size_t len) {
    return Memory::Contains(addr, len) ? Memory::GetPointer(addr, len) : nullptr;
}

uint32_t Be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint16_t Be16(const uint8_t* p) {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

float ReadF32(uint32_t addr) {
    uint32_t u = 0;
    if (!Memory::TryRead32(addr, u)) return 0.0f;
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

float WrapAngle(float a) {
    constexpr float kPi = 3.14159265358979323846f;
    while (a > kPi) a -= 2.0f * kPi;
    while (a < -kPi) a += 2.0f * kPi;
    return a;
}

uint32_t ArcPtr(uint32_t arc, uint32_t idx) {
    uint32_t count = 0;
    if (!GuestPtr(arc) || !Memory::TryRead32(arc, count) || count == 0 || count > 0x2000u || idx >= count) {
        return 0;
    }
    uint32_t ofs = 0;
    if (!Memory::TryRead32(arc + idx * 4u, ofs) || ofs == 0) {
        return 0;
    }
    return arc + ofs;
}

void Load() {
    if (g_loaded) return;
    g_loaded = true;
    if (!Remake::On() || !Remake::HasReactDat()) return;

    const std::filesystem::path path = Remake::ReactDatPath();
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return;
    const auto sz = f.tellg();
    if (sz < 0x40 || static_cast<uint64_t>(sz) > kRemakeReactSize) return;
    const size_t size = static_cast<size_t>(sz);
    std::vector<uint8_t> data(size);
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size))) return;

    const uint32_t count = Be32(data.data());
    bool ok = count >= 2u && count <= 128u && 0x10u + count * 8u <= size;
    uint32_t at[129] = {};
    for (uint32_t i = 0; ok && i < count; ++i) {
        at[i] = Be32(data.data() + 0x10u + i * 4u);
        ok = at[i] >= 0x10u + count * 8u && at[i] < size && (at[i] & 3u) == 0u && (i == 0 || at[i] >= at[i - 1]);
    }
    const uint8_t* tab = ok ? data.data() + at[0] : nullptr;
    const uint32_t n = (ok && at[1] - at[0] >= 8u && std::memcmp(tab, "RCT1", 4) == 0) ? Be32(tab + 4) : 0u;
    ok = ok && n >= 1u && n <= 64u && 8u + n * 8u <= at[1] - at[0];

    uint32_t mot[kClasses][kPerClass] = {};
    uint16_t last[kClasses][kPerClass] = {};
    int num[kClasses] = {};
    for (uint32_t i = 0; ok && i < n; ++i) {
        const uint8_t* r = tab + 8u + i * 8u;
        const uint8_t cls = r[0];
        const uint16_t entry = Be16(r + 2);
        const uint16_t end = Be16(r + 4);
        ok = cls < kClasses && entry > 0 && entry < count && end >= 2 && end < kSeqMax &&
             at[entry] + 4u <= size && Be16(data.data() + at[entry]) == end && data[at[entry] + 2u] != 0;
        if (ok && num[cls] < kPerClass) {
            mot[cls][num[cls]] = kRemakeReactAddr + at[entry];
            last[cls][num[cls]] = end;
            ++num[cls];
        }
    }
    if (!ok) {
        RT_LOGF(RT_TAG_RUNTIME, "react: %s is not a valid reactions archive (%zu bytes)\n",
                path.string().c_str(), size);
        return;
    }

    uint8_t* dst = Guest(kRemakeReactAddr, size);
    if (!dst) return;
    std::memcpy(dst, data.data(), size);
    std::memcpy(g_mot, mot, sizeof(g_mot));
    std::memcpy(g_last, last, sizeof(g_last));
    std::memcpy(g_num, num, sizeof(g_num));
    g_count = 0;
    for (int c = 0; c < kClasses; ++c) g_count += g_num[c];
    RT_LOGF(RT_TAG_RUNTIME, "react: %s: %d reactions of the remake in %d classes (%zu bytes at 0x%08X)\n",
            path.string().c_str(), g_count, kClasses, size, kRemakeReactAddr);
}

int ComputeHitType(uint32_t em, uint8_t wepType) {
    uint32_t hit = 0;
    if (!Memory::TryRead32(em + kEmDmgYarareOffset, hit) || !GuestPtr(hit)) {
        return -1;
    }
    uint16_t partsRaw = 0;
    if (!Memory::Contains(hit + kYararePartsNoOffset, 2)) {
        return -1;
    }
    partsRaw = Memory::Read16(hit + kYararePartsNoOffset);
    const int16_t partsNo = static_cast<int16_t>(partsRaw);

    const float px = ReadF32(em + kEmPosOffset);
    const float pz = ReadF32(em + kEmPosOffset + 8u);
    const float angY = ReadF32(em + kEmAngYOffset);
    const float fx = ReadF32(em + kEmDmgPosFromOffset);
    const float fz = ReadF32(em + kEmDmgPosFromOffset + 8u);
    const float rel = WrapAngle(std::atan2(fx - px, fz - pz) - angY);

    int type = 0;
    if (std::fabs(rel) < 1.5707964f) {
        type = (partsNo == 8) ? 1 : 0;
        if (partsNo == 9) type = 2;
        if (partsNo == 0x0E) type = 3;
        if (partsNo == 0x0F) type = 4;
        if (partsNo == 0x13) type = 5;
        if (partsNo == 0x17) type = 6;
        if (partsNo == 0x14) type = 8;
        if (partsNo == 0x18) type = 9;
    } else {
        type = 7;
        if (partsNo == 0x14) type = 8;
        if (partsNo == 0x18) type = 9;
        if (partsNo == 9) type = 0x0A;
        if (partsNo == 0x0F) type = 0x0B;
    }
    if (wepType == 0x0Cu) {
        type = 0x0C;
    }
    const uint8_t emType = Memory::Read8(em + kEmTypeOffset);
    if (emType == 6u || emType == 0x16u) {
        if (type == 8) type = 5;
        if (type == 9) type = 6;
    }
    return type;
}

int ClassOf(uint32_t subArc, int type, uint32_t m0) {
    const uint32_t kneel = ArcPtr(subArc, 0x51u);
    if (kneel != 0 && m0 == kneel) return -1;
    const bool heavy = (m0 == ArcPtr(subArc, 0x37u));
    switch (type) {
    case 0: return 0;
    case 1: return 1;
    case 2: return 3;
    case 3: return 2;
    case 4: return 4;
    case 5: return heavy ? 6 : 5;
    case 6: return heavy ? 8 : 7;
    case 7: return 9;
    case 8: return 6;
    case 9: return 8;
    case 0x0A: return 10;
    case 0x0B: return 11;
    default: return -1;
    }
}

bool FallsDown(uint32_t seqAddr) {
    if (!GuestPtr(seqAddr) || !Memory::Contains(seqAddr, 4)) return false;
    const uint16_t n = Memory::Read16(seqAddr);
    if (n < 1 || n > 1024) return false;
    const uint8_t* p = Guest(seqAddr + 4u, size_t(n) * 4u);
    if (!p) return false;
    for (uint16_t j = 0; j < n; ++j) {
        if ((p[j * 4u + 3u] & 0x80u) != 0) return true;
    }
    return false;
}

uint32_t BuildSequence(uint32_t em, uint32_t gameSeq, uint16_t last) {
    int slot = -1;
    for (int i = 0; i < kSeqs; ++i) {
        if (g_seqOwner[i] == em) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        slot = g_nextSeq;
        g_nextSeq = (g_nextSeq + 1) % kSeqs;
    }
    g_seqOwner[slot] = em;

    const uint32_t dstAddr = kRemakeReactSeqAddr + static_cast<uint32_t>(slot) * kSeqStride;
    const uint16_t keys = static_cast<uint16_t>(last + 1u);
    const size_t bytes = 4u + size_t(keys) * 4u;
    uint8_t* out = Guest(dstAddr, bytes);
    if (!out) return gameSeq;
    std::memset(out, 0, bytes);
    out[0] = static_cast<uint8_t>(keys >> 8);
    out[1] = static_cast<uint8_t>(keys & 0xFFu);

    uint8_t* key = out + 4u;
    for (uint16_t i = 0; i < keys; ++i) {
        const uint16_t frame = static_cast<uint16_t>(i * 64u);
        key[i * 4u] = static_cast<uint8_t>(frame >> 8);
        key[i * 4u + 1u] = static_cast<uint8_t>(frame & 0xFFu);
    }

    if (GuestPtr(gameSeq) && Memory::Contains(gameSeq, 4)) {
        const uint16_t n = Memory::Read16(gameSeq);
        if (n >= 2 && n <= 1024) {
            const uint8_t* in = Guest(gameSeq + 4u, size_t(n) * 4u);
            if (in) {
                for (uint16_t j = 0; j < n; ++j) {
                    const uint8_t se = in[j * 4u + 2u];
                    const uint8_t flg = in[j * 4u + 3u];
                    if (se == 0 && flg == 0) continue;
                    int idx = static_cast<int>(float(j) * float(last) / float(n - 1) + 0.5f);
                    if (idx < 0) idx = 0;
                    if (idx > last) idx = last;
                    if (se != 0 && key[idx * 4u + 2u] == 0) {
                        key[idx * 4u + 2u] = se;
                    }
                    key[idx * 4u + 3u] |= flg;
                }
            }
        }
    }
    return dstAddr;
}

} // namespace

void FilterMotionSet(uint32_t model, uint32_t motionPtr, uint32_t& m0, uint32_t& m1, uint32_t hokan, uint32_t& flag) {
    if (!Remake::On() || !Remake::HasReactDat()) return;
    if (hokan != 6u || motionPtr != model + kEmMotionOffset || !GuestPtr(model) || !Memory::Contains(model, 0x800u)) {
        return;
    }
    const uint8_t r0 = Memory::Read8(model + kEmRno0Offset);
    const uint8_t r1 = Memory::Read8(model + kEmRno0Offset + 1u);
    const uint8_t r2 = Memory::Read8(model + kEmRno0Offset + 2u);
    if (r0 != 2u || r1 != 0u || r2 != 0u) return;

    const uint8_t id = Memory::Read8(model + kEmIdOffset);
    if (id < 0x10u || id > 0x20u || id == 0x18u) return;

    Load();
    if (g_count == 0) return;

    uint32_t shield = 0;
    if (Memory::TryRead32(model + kEmShieldOffset, shield) && shield != 0) return;
    const uint8_t wepType = Memory::Read8(model + kEmWepTypeOffset);
    if (wepType == 4u) return;  // chainsaw holder

    uint32_t subArc = 0;
    if (!Memory::TryRead32(model + kEmSubArcOffset, subArc) || !GuestPtr(subArc)) return;

    const int type = ComputeHitType(model, wepType);
    if (type < 0) return;
    const int c = ClassOf(subArc, type, m0);
    if (c < 0 || g_num[c] == 0) return;

    if (FallsDown(m1)) {
        if ((g_said & (1u << (16 + c))) == 0) {
            g_said |= 1u << (16 + c);
            RT_LOGF(RT_TAG_RUNTIME, "react: hit type %d: the game's own (a fall)\n", type);
        }
        return;
    }

    g_seed = g_seed * 1664525u + 1013904223u;
    const int k = static_cast<int>((g_seed >> 16) % static_cast<uint32_t>(g_num[c]));
    m1 = BuildSequence(model, m1, g_last[c][k]);
    m0 = g_mot[c][k];
    if (c != 0 && c != 9) {
        flag &= ~0x40u;  // side-specific arm/leg flinch: remove mirror bit
    }
    if ((g_said & (1u << c)) == 0) {
        g_said |= 1u << c;
        RT_LOGF(RT_TAG_RUNTIME, "react: hit type %d: the remake's flinch class %d (%u frames, em id 0x%02X)\n",
                type, c, static_cast<unsigned>(g_last[c][k]), static_cast<unsigned>(id));
    }
}

} // namespace RemakeReact
