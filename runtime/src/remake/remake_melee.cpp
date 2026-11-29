// Mods: Leon's melee moves of the 2023 remake from a mod pack's melee/melee.dat ("RE9 Finishers").
//
// Follows CubeEvil4's mod fork (runtime/melee.cpp, patch 0904, GPL-3.0): each prompt of the kick on a
// stunned Ganado draws one move among the game's own and the pack's variants, not the same twice in a
// row. Even melee.dat entries (0, 2, ..) are moves on a standing Ganado (in place of the enemy
// archive's kick motion, entry 0x29D), odd ones (1, 3, ..) on a kneeling one (Leon's archive, entry
// 0x25), up to kVariants of each. Only the animation changes: the game's hit frames and its sweep
// around Leon stay the kick's. Only Leon (pl_type 0); the other characters keep their moves.
//
// Port: the player side of the MotionSetCore hook (remake_move.cpp's, like remake_react.cpp's enemy
// side). The fork patches the two MotionSetCore calls inside plem10Kick; both are recognisable at
// MotionSetCore by their exact motion pointer (hokan 6, flag 1, no sequence):
//   standing: PL_ARC_PTR(pl->subArc, 0x29D)   (pl->subArc is the enemy's archive during the move)
//   kneeling: PL_ARC_PTR(pG->pPlayer, 0x25)   (Leon's own archive)
// melee.dat is copied as it is (the pack's motions are the Wii's own big-endian format, like
// move.dat) to kRemakeMeleeAddr; the game turns a motion's offsets into pointers the first time it
// plays it, so the data never moves. Gated by Remake::On() && Remake::HasMeleeDat().
#include "memory.h"
#include "remake_gate.h"
#include "runtime_log.h"
#include "system_bridge.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace RemakeMelee {
namespace {
constexpr int kVariants = 8;  // a pack's moves of each kind at most (entries 0..15)
constexpr uint32_t kPG = 0x8043D580u;
constexpr uint32_t kPPL = 0x8043DEA0u;
constexpr uint32_t kMotionOffset = 0x1D8u;   // cModel::Motion
constexpr uint32_t kPlTypeOffset = 0x4FC8u;  // pG->pl_type
constexpr uint32_t kPPlayerOffset = 0x50u;   // pG->pPlayer (Leon's archive)
constexpr uint32_t kSubArcOffset = 0x37Cu;   // cModel::subArc
constexpr uint32_t kStandEntry = 0x29Du;     // the enemy archive's standing kick motion
constexpr uint32_t kKneelEntry = 0x25u;      // Leon's archive's kneeling kick motion

int g_num[2] = {};
uint32_t g_mot[2][kVariants] = {};
int g_last[2] = {-2, -2};
int g_forced[2] = {-2, -2};
uint32_t g_seed = 0x2545F491u;
bool g_loaded = false;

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

// The archive's entry `idx` (0 when there is none): the offset table counts entries first.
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
    if (!Remake::On() || !Remake::HasMeleeDat()) return;

    const std::filesystem::path path = Remake::MeleeDatPath();
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return;
    const auto sz = f.tellg();
    if (sz < 0x40 || static_cast<uint64_t>(sz) > kRemakeMeleeSize) return;
    const size_t size = static_cast<size_t>(sz);
    std::vector<uint8_t> data(size);
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size))) return;

    const uint32_t count = Be32(data.data());
    // The fork's layout: entries 0..15 are the moves (even standing, odd kneeling), later ones the
    // box strike, the combo and their frame rows (not used here yet).
    constexpr uint32_t kMoves = 2u * kVariants;
    bool ok = count >= 2u && count <= 40u && 0x10u + count * 8u <= size;
    uint32_t at[40] = {};
    for (uint32_t i = 0; ok && i < count; ++i) {
        at[i] = Be32(data.data() + 0x10u + i * 4u);
        ok = at[i] >= 0x10u + count * 8u && at[i] < size && (at[i] & 3u) == 0u && (i == 0 || at[i] >= at[i - 1]);
    }
    // A move is a motion: u16 last frame, u8 joints, and room for its table.
    for (uint32_t i = 0; ok && i < count && i < kMoves; ++i) {
        const uint32_t end = i + 1 < count ? at[i + 1] : static_cast<uint32_t>(size);
        if (end <= at[i]) continue;  // an empty entry is none (the fork skips it)
        ok = end - at[i] >= 0x10u && Be16(data.data() + at[i]) >= 2u && data[at[i] + 2u] != 0;
    }
    if (!ok) {
        RT_LOGF(RT_TAG_RUNTIME, "melee: %s is not a valid melee archive (%zu bytes): the game's moves\n",
                path.string().c_str(), size);
        return;
    }

    uint8_t* dst = Guest(kRemakeMeleeAddr, size);
    if (dst == nullptr) return;
    std::memcpy(dst, data.data(), size);
    for (uint32_t i = 0; i < count && i < kMoves; ++i) {
        const uint32_t end = i + 1 < count ? at[i + 1] : static_cast<uint32_t>(size);
        if (end <= at[i]) continue;
        const int kind = static_cast<int>(i & 1u);
        if (g_num[kind] < kVariants) {
            g_mot[kind][g_num[kind]++] = kRemakeMeleeAddr + at[i];
        }
    }
    if (g_num[0] + g_num[1] == 0) return;
    RT_LOGF(RT_TAG_RUNTIME, "melee: %s: %d moves on a standing enemy, %d on a kneeling one (%zu bytes at 0x%08X)\n",
            path.string().c_str(), g_num[0], g_num[1], size, kRemakeMeleeAddr);
}

// One of `cand` (n > 0), not the last one drawn while there are others (the fork's draw()).
int Draw(int kind, const int* cand, int n) {
    if (n == 1) return cand[0];
    for (int tries = 0; tries < 8; ++tries) {
        g_seed = g_seed * 1664525u + 1013904223u;
        const int c = cand[(g_seed >> 16) % static_cast<uint32_t>(n)];
        if (c != g_last[kind]) return c;
    }
    return cand[0] != g_last[kind] ? cand[0] : cand[1];
}

int Pick(int kind) {
    if (g_forced[kind] != -2) {
        const int c = g_forced[kind];
        g_forced[kind] = -2;
        return c;
    }
    // The game's own first, then the pack's variants (the fork's random mix).
    int cand[kVariants + 1];
    int n = 0;
    cand[n++] = -1;
    for (int i = 0; i < g_num[kind]; ++i) cand[n++] = i;
    const int c = Draw(kind, cand, n);
    g_last[kind] = c;
    if (c < 0) {
        RT_LOGF(RT_TAG_RUNTIME, "melee: the game's own kick\n");
    } else {
        RT_LOGF(RT_TAG_RUNTIME, "melee: %s move %d/%d\n", kind == 0 ? "standing" : "kneeling", c + 1, g_num[kind]);
    }
    return c;
}
} // namespace

// A kick prompt on a stunned Ganado: -1 keeps the game's own, >= 0 plays g_mot[kind][pick], or kFinishPick.
int DrawKickOrFinish(int kind, bool allowFinish) {
    if (kind < 0 || kind > 1) return -1;
    Load();
    int cand[kVariants + 2];
    int n = 0;
    cand[n++] = -1;
    for (int i = 0; i < g_num[kind]; ++i) cand[n++] = i;
    if (allowFinish) cand[n++] = kFinishPick;
    const int c = Draw(kind, cand, n);
    g_last[kind] = c;
    if (c == kFinishPick) {
        RT_LOGF(RT_TAG_RUNTIME, "melee: %s finisher drawn\n", kind == 0 ? "standing" : "kneeling");
    } else if (c < 0) {
        RT_LOGF(RT_TAG_RUNTIME, "melee: the game's own kick\n");
    } else {
        RT_LOGF(RT_TAG_RUNTIME, "melee: %s move %d/%d\n", kind == 0 ? "standing" : "kneeling", c + 1, g_num[kind]);
    }
    return c;
}

void ForceNextPick(int kind, int pick) {
    if (kind >= 0 && kind <= 1) g_forced[kind] = pick;
}

// Called from the MotionSetCore hook (remake_move.cpp) for every call while the gate is On.
void FilterPlayerMotionSet(uint32_t model, uint32_t motionPtr, uint32_t& m0, uint32_t& m1, uint32_t hokan,
                           uint32_t flag) {
    if (!Remake::On() || !Remake::HasMeleeDat()) return;
    if (hokan != 6u || flag != 1u || m1 != 0 || motionPtr != model + kMotionOffset || !GuestPtr(model)) return;
    if (model != kPPL) {
        uint32_t pl = 0;
        if (!Memory::TryRead32(kPPL, pl) || pl != model) return;
    }

    Load();
    if (g_num[0] + g_num[1] == 0) return;

    // Only Leon; the other characters keep their moves.
    uint32_t pG = 0, type = 0;
    if (!Memory::TryRead32(kPG, pG) || !GuestPtr(pG) || !Memory::TryRead32(pG + kPlTypeOffset, type) ||
        (type >> 24) != 0) {
        return;
    }

    uint32_t leonArc = 0;
    if (!Memory::TryRead32(pG + kPPlayerOffset, leonArc)) return;
    if (m0 != 0 && m0 == ArcPtr(leonArc, kKneelEntry)) {
        const int c = Pick(1);
        if (c >= 0) m0 = g_mot[1][c];
        return;
    }
    uint32_t subArc = 0;
    if (!Memory::TryRead32(model + kSubArcOffset, subArc)) return;
    if (m0 != 0 && m0 == ArcPtr(subArc, kStandEntry)) {
        const int c = Pick(0);
        if (c >= 0) m0 = g_mot[0][c];
    }
}
} // namespace RemakeMelee
