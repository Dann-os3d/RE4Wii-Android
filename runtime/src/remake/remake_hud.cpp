// Mods: HUD reserve ammo counter beside the loaded magazine count (2023 remake style).
//
// Follows CubeEvil4's mod fork (patch 0943, cockpit.cpp BulletInfo::move / bulletReserve, GPL-3.0):
//  - Displays the equipped gun's reserve ammunition held in the attache case beside the loaded
//    rounds in the life meter HUD, using three copies of the units digit (unit 0xB of
//    CORE_LIFE_METER_ID 0x1F) in free ID classes 54..56 parented under the digits' own parent.
//  - Scaled to 0.42x (0.36x for 3 digits), positioned right of the loaded rounds and slightly
//    above their top so the loaded digits stay on their unlit segments and clear the outer ring.
//  - Hidden for knife, thrown items, empty/infinity counters, or when the HUD digits are hidden.
//  - Gated by Remake::On() (Settings > Mods > RE4 Remake Features, RE4_REMAKE=0).
//
// Wii RB4E08 addresses (main.dol):
//  - BulletInfo::move 0x8008F8E0, BulletInfo::dispBulletDigit 0x800901A8
//  - IdSys 0x80332188: unitPtr 0x8010B7C8, unitParent 0x8010B7AC, set 0x8010B844, kill 0x8010BF04
//  - ItemMgr 0x8031F600 (+0x0C m_pWep, +0x10 m_wep_id): num 0x8003425C
//  - WeaponId2WeaponNo 0x80036A40, WeaponId2BulletId 0x80036AC8, itemType 0x80036BE8,
//    cItem::getBulletType 0x80036D28
//  - pG 0x8043D580 (+0x48 CoreArc, entry 0x1F at +0x7C = CORE_LIFE_METER_ID)
//  - ID_UNIT Wii offsets: be_flag +0x00, classNo +0x02, pParent +0x68, texNo +0x7A,
//    tex_flag +0x8B, pos0 +0x94, ver[4] +0xAC, size_W +0xDC, size_H +0xE0.
#include "abi_bridge.h"
#include "memory.h"
#include "ppc_runtime.h"
#include "remake_gate.h"
#include "runtime_log.h"

#include <cstdint>
#include <cstring>

extern "C" void func_8008F8E0(CpuContext* ctx); // BulletInfo::move(BulletInfo*)

namespace RemakeHud {
namespace {
constexpr uint32_t kPG = 0x8043D580u;
constexpr uint32_t kPGCoreArc = 0x48u;
constexpr uint32_t kCoreLifeMeterOfs = 0x1Fu * 4u; // 0x7C (124)

constexpr uint32_t kIdSysObj = 0x80332188u;
constexpr uint32_t kItemMgrObj = 0x8031F600u;
constexpr uint32_t kItemMgrWepPtr = 0x0Cu;
constexpr uint32_t kItemMgrWepId = 0x10u;

constexpr uint8_t kIdcLifeMeter = 33u;
constexpr uint8_t kReserveClassBase = 54u;

constexpr uint32_t kUnitBeFlag = 0x00u;
constexpr uint32_t kUnitClassNo = 0x02u;
constexpr uint32_t kUnitParent = 0x68u;
constexpr uint32_t kUnitTexNo = 0x7Au;
constexpr uint32_t kUnitTexFlag = 0x8Bu;
constexpr uint32_t kUnitPos0 = 0x94u;
constexpr uint32_t kUnitVer = 0xACu; // Vec[4], 12 bytes each
constexpr uint32_t kUnitSizeW = 0xDCu;
constexpr uint32_t kUnitSizeH = 0xE0u;

uint32_t g_reserveUnit[3] = {};
uint32_t g_reserveParent = 0;
uint32_t g_reserveShifted[3] = {};
float g_reserveBaseX[3] = {};
bool g_loggedOnce = false;

bool GuestPtr(uint32_t p) {
    return (p >= Memory::kMem1CachedBase && p < Memory::kMem1CachedBase + Memory::kMem1Size) ||
           (p >= Memory::kMem2CachedBase && p < Memory::kMem2CachedEnd);
}

float ReadF32(uint32_t addr) {
    uint32_t u = 0;
    Memory::TryRead32(addr, u);
    float v = 0.0f;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

void WriteF32(uint32_t addr, float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, sizeof(u));
    Memory::TryWrite32(addr, u);
}

struct SavedRegs {
    uint32_t r0, r3, r4, r5, r6, r7, r8, r9, r10, r11, r12, lr, ctr, cr, xer;
    double f0, f1, f2, f3, f4;
    explicit SavedRegs(const CpuContext* ctx)
        : r0(ctx->gpr[0]),
          r3(ctx->gpr[3]),
          r4(ctx->gpr[4]),
          r5(ctx->gpr[5]),
          r6(ctx->gpr[6]),
          r7(ctx->gpr[7]),
          r8(ctx->gpr[8]),
          r9(ctx->gpr[9]),
          r10(ctx->gpr[10]),
          r11(ctx->gpr[11]),
          r12(ctx->gpr[12]),
          lr(ctx->lr),
          ctr(ctx->ctr),
          cr(ctx->cr),
          xer(ctx->xer),
          f0(ctx->fpr[0].d),
          f1(ctx->fpr[1].d),
          f2(ctx->fpr[2].d),
          f3(ctx->fpr[3].d),
          f4(ctx->fpr[4].d) {}
    void Restore(CpuContext* ctx) const {
        ctx->gpr[0] = r0;
        ctx->gpr[3] = r3;
        ctx->gpr[4] = r4;
        ctx->gpr[5] = r5;
        ctx->gpr[6] = r6;
        ctx->gpr[7] = r7;
        ctx->gpr[8] = r8;
        ctx->gpr[9] = r9;
        ctx->gpr[10] = r10;
        ctx->gpr[11] = r11;
        ctx->gpr[12] = r12;
        ctx->lr = lr;
        ctx->ctr = ctr;
        ctx->cr = cr;
        ctx->xer = xer;
        ctx->fpr[0].d = f0;
        ctx->fpr[1].d = f1;
        ctx->fpr[2].d = f2;
        ctx->fpr[3].d = f3;
        ctx->fpr[4].d = f4;
    }
};

uint32_t CallUnitPtr(CpuContext* ctx, uint8_t markNo, uint8_t classNo) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = kIdSysObj;
    ctx->gpr[4] = markNo;
    ctx->gpr[5] = classNo;
    InvokeDirectCpu<0x8010B7C8u>(ctx);
    const uint32_t res = ctx->gpr[3];
    saved.Restore(ctx);
    return GuestPtr(res) ? res : 0;
}

void CallIdKill(CpuContext* ctx, uint8_t markNo, uint8_t classNo) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = kIdSysObj;
    ctx->gpr[4] = markNo;
    ctx->gpr[5] = classNo;
    InvokeDirectCpu<0x8010BF04u>(ctx);
    saved.Restore(ctx);
}

void CallIdSet(CpuContext* ctx, uint32_t dataPtr, uint8_t markNo, uint8_t classNo) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = kIdSysObj;
    ctx->gpr[4] = dataPtr;
    ctx->gpr[5] = markNo;
    ctx->gpr[6] = classNo;
    ctx->gpr[7] = 0x13u;
    ctx->gpr[8] = 5u;
    ctx->gpr[9] = 0u;
    InvokeDirectCpu<0x8010B844u>(ctx);
    saved.Restore(ctx);
}

void CallUnitParent(CpuContext* ctx, uint32_t parent, uint32_t child) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = kIdSysObj;
    ctx->gpr[4] = parent;
    ctx->gpr[5] = child;
    InvokeDirectCpu<0x8010B7ACu>(ctx);
    saved.Restore(ctx);
}

uint32_t CallWeaponId2WeaponNo(CpuContext* ctx, uint16_t wepId) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = wepId;
    InvokeDirectCpu<0x80036A40u>(ctx);
    const uint32_t res = ctx->gpr[3];
    saved.Restore(ctx);
    return res;
}

uint32_t CallWeaponId2WeaponType(CpuContext* ctx, uint16_t wepId) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = wepId;
    InvokeDirectCpu<0x80036A84u>(ctx);
    const uint32_t res = ctx->gpr[3];
    saved.Restore(ctx);
    return res;
}

uint32_t CallDispBulletDigit(CpuContext* ctx, uint8_t wepNo, uint8_t wepType) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = wepNo;
    ctx->gpr[4] = wepType;
    InvokeDirectCpu<0x800901A8u>(ctx);
    const uint32_t res = ctx->gpr[3];
    saved.Restore(ctx);
    return res;
}

uint32_t CallItemType(CpuContext* ctx, uint16_t itemId) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = itemId;
    InvokeDirectCpu<0x80036BE8u>(ctx);
    const uint32_t res = ctx->gpr[3];
    saved.Restore(ctx);
    return res;
}

uint32_t CallGetBulletType(CpuContext* ctx, uint32_t itemPtr) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = itemPtr;
    InvokeDirectCpu<0x80036D28u>(ctx);
    const uint32_t res = ctx->gpr[3];
    saved.Restore(ctx);
    return res;
}

uint16_t CallWeaponId2BulletId(CpuContext* ctx, uint16_t wepId, uint32_t bulletType) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = wepId;
    ctx->gpr[4] = bulletType;
    InvokeDirectCpu<0x80036AC8u>(ctx);
    const uint16_t res = static_cast<uint16_t>(ctx->gpr[3] & 0xFFFFu);
    saved.Restore(ctx);
    return res;
}

uint16_t CallItemMgrNum(CpuContext* ctx, uint16_t itemId) {
    const SavedRegs saved(ctx);
    ctx->gpr[3] = kItemMgrObj;
    ctx->gpr[4] = itemId;
    InvokeDirectCpu<0x8003425Cu>(ctx);
    const uint16_t res = static_cast<uint16_t>(ctx->gpr[3] & 0xFFFFu);
    saved.Restore(ctx);
    return res;
}

uint32_t LifeMeterIdData() {
    uint32_t pG = 0, coreArc = 0, ofs = 0;
    if (!Memory::TryRead32(kPG, pG) || !GuestPtr(pG)) return 0;
    if (!Memory::TryRead32(pG + kPGCoreArc, coreArc) || !GuestPtr(coreArc)) return 0;
    if (!Memory::TryRead32(coreArc + kCoreLifeMeterOfs, ofs) || ofs == 0) return 0;
    const uint32_t ptr = coreArc + ofs;
    return GuestPtr(ptr) ? ptr : 0;
}

void RestoreShifted() {
    for (int k = 0; k < 3; ++k) {
        const uint32_t u = g_reserveShifted[k];
        if (GuestPtr(u) && Memory::Read8(u + kUnitBeFlag) != 0xFFu &&
            Memory::Read8(u + kUnitClassNo) == kIdcLifeMeter) {
            WriteF32(u + kUnitPos0, g_reserveBaseX[k]);
        }
        g_reserveShifted[k] = 0;
    }
}

void UpdateReserve(CpuContext* ctx, const uint32_t u[3], bool show, uint16_t reserve, uint8_t wepNo) {
    uint32_t par = 0;
    if (!Memory::TryRead32(u[0] + kUnitParent, par)) par = 0;
    bool ok = GuestPtr(par) && g_reserveParent == par;
    for (int k = 0; ok && k < 3; ++k) {
        const uint32_t r = g_reserveUnit[k];
        uint32_t rPar = 0;
        ok = GuestPtr(r) && Memory::Read8(r + kUnitBeFlag) != 0xFFu &&
             Memory::Read8(r + kUnitClassNo) == static_cast<uint8_t>(kReserveClassBase + k) &&
             Memory::TryRead32(r + kUnitParent, rPar) && rPar == par;
    }
    if (!ok) {
        if (g_reserveParent != 0) {
            for (int k = 0; k < 3; ++k) CallIdKill(ctx, 0xFFu, static_cast<uint8_t>(kReserveClassBase + k));
            g_reserveParent = 0;
        }
        if (!show || !GuestPtr(par)) {
            RestoreShifted();
            return;
        }
        RestoreShifted();
        const uint32_t idData = LifeMeterIdData();
        if (!idData) return;
        for (int k = 0; k < 3; ++k) {
            const uint8_t cls = static_cast<uint8_t>(kReserveClassBase + k);
            CallIdSet(ctx, idData, 0x0Bu, cls);
            g_reserveUnit[k] = CallUnitPtr(ctx, 0x0Bu, cls);
            if (!GuestPtr(g_reserveUnit[k]) || Memory::Read8(g_reserveUnit[k] + kUnitClassNo) != cls) {
                for (int j = 0; j < 3; ++j) {
                    CallIdKill(ctx, 0xFFu, static_cast<uint8_t>(kReserveClassBase + j));
                    g_reserveUnit[j] = 0;
                }
                return;
            }
            CallUnitParent(ctx, par, g_reserveUnit[k]);
        }
        g_reserveParent = par;
        for (int k = 0; k < 3; ++k) {
            g_reserveShifted[k] = u[k];
            g_reserveBaseX[k] = ReadF32(u[k] + kUnitPos0);
        }
    }
    if (g_reserveShifted[0] != u[0]) {
        for (int k = 0; k < 3; ++k) {
            g_reserveShifted[k] = u[k];
            g_reserveBaseX[k] = ReadF32(u[k] + kUnitPos0);
        }
    }

    float pitch = g_reserveBaseX[0] - g_reserveBaseX[1];
    if (pitch <= 0.0f) pitch = ReadF32(u[0] + kUnitSizeW);
    float minX = ReadF32(u[0] + kUnitVer);
    float maxX = minX;
    float maxY = ReadF32(u[0] + kUnitVer + 4u);
    float minY = maxY;
    for (int v = 1; v < 4; ++v) {
        const float vx = ReadF32(u[0] + kUnitVer + static_cast<uint32_t>(v) * 12u);
        const float vy = ReadF32(u[0] + kUnitVer + static_cast<uint32_t>(v) * 12u + 4u);
        if (vx < minX) minX = vx;
        if (vx > maxX) maxX = vx;
        if (vy > maxY) maxY = vy;
        if (vy < minY) minY = vy;
    }
    const float cx = (minX + maxX) * 0.5f;
    if (reserve > 999u) reserve = 999u;
    const int n = reserve >= 100u ? 3 : reserve >= 10u ? 2 : 1;
    const float s = n >= 3 ? 0.36f : 0.42f;
    for (int k = 0; k < 3; ++k) {
        WriteF32(u[k] + kUnitPos0, g_reserveBaseX[k]);
    }
    const uint8_t d[3] = {
        static_cast<uint8_t>(reserve / 100u),
        static_cast<uint8_t>((reserve / 10u) % 10u),
        static_cast<uint8_t>(reserve % 10u),
    };
    const float u0x = ReadF32(u[0] + kUnitPos0);
    const float u0y = ReadF32(u[0] + kUnitPos0 + 4u);
    const float u0z = ReadF32(u[0] + kUnitPos0 + 8u);
    const float u0w = ReadF32(u[0] + kUnitSizeW);
    const float u0h = ReadF32(u[0] + kUnitSizeH);
    for (int k = 0; k < 3; ++k) {
        const uint32_t r = g_reserveUnit[k];
        const int i = k - (3 - n);
        uint8_t flg = Memory::Read8(r + kUnitBeFlag);
        if (!show || i < 0) {
            Memory::Write8(r + kUnitBeFlag, static_cast<uint8_t>(flg & ~8u));
            continue;
        }
        Memory::Write8(r + kUnitBeFlag, static_cast<uint8_t>(flg | 8u));
        Memory::Write8(r + kUnitTexFlag, static_cast<uint8_t>(Memory::Read8(r + kUnitTexFlag) | 2u));
        Memory::Write8(r + kUnitTexNo, d[k]);
        WriteF32(r + kUnitSizeW, u0w * s);
        WriteF32(r + kUnitSizeH, u0h * s);
        for (int v = 0; v < 4; ++v) {
            const uint32_t ofs = kUnitVer + static_cast<uint32_t>(v) * 12u;
            WriteF32(r + ofs, ReadF32(u[0] + ofs) * s);
            WriteF32(r + ofs + 4u, ReadF32(u[0] + ofs + 4u) * s);
            WriteF32(r + ofs + 8u, ReadF32(u[0] + ofs + 8u));
        }
        WriteF32(r + kUnitPos0, u0x + cx + pitch * (0.4f + 0.5f * s) + static_cast<float>(i) * pitch * s - s * cx);
        WriteF32(r + kUnitPos0 + 4u, u0y + (1.0f - s) * maxY + 0.12f * (maxY - minY));
        WriteF32(r + kUnitPos0 + 8u, u0z);
    }
    if (show && !g_loggedOnce) {
        g_loggedOnce = true;
        RT_LOGF(RT_TAG_RUNTIME, "hud: reserve ammo active (weapon %u, reserve %u)\n",
                static_cast<unsigned>(wepNo), static_cast<unsigned>(reserve));
    }
}
} // namespace
} // namespace RemakeHud

extern "C" void RemakeHud_BulletInfoMove_8008F8E0(CpuContext* ctx) {
    func_8008F8E0(ctx);
    if (!Remake::On()) return;

    using namespace RemakeHud;
    const uint32_t u[3] = {
        CallUnitPtr(ctx, 0x0Bu, kIdcLifeMeter),
        CallUnitPtr(ctx, 0x0Au, kIdcLifeMeter),
        CallUnitPtr(ctx, 0x17u, kIdcLifeMeter),
    };
    if (!u[0] || !u[1] || !u[2]) return;

    uint16_t wepId = 0xFFFFu;
    Memory::TryRead16(kItemMgrObj + kItemMgrWepId, wepId);
    const uint8_t wepNo = static_cast<uint8_t>(CallWeaponId2WeaponNo(ctx, wepId) & 0xFFu);
    const uint8_t wepType = static_cast<uint8_t>(CallWeaponId2WeaponType(ctx, wepId) & 0xFFu);
    const bool digitsVisible = (Memory::Read8(u[0] + kUnitBeFlag) & 8u) != 0u;
    const bool notEmptyIcon = Memory::Read8(u[0] + kUnitTexNo) != 13u;
    const bool isGun = CallDispBulletDigit(ctx, wepNo, wepType) == 1u && CallItemType(ctx, wepId) == 1u;
    const bool showBase = isGun && digitsVisible && notEmptyIcon;

    uint16_t bid = 0xFFFFu;
    if (showBase) {
        uint32_t wepItem = 0;
        if (Memory::TryRead32(kItemMgrObj + kItemMgrWepPtr, wepItem) && GuestPtr(wepItem)) {
            uint16_t itemId = 0;
            Memory::TryRead16(wepItem, itemId);
            bid = CallWeaponId2BulletId(ctx, itemId, CallGetBulletType(ctx, wepItem));
        } else {
            bid = CallWeaponId2BulletId(ctx, wepId, 0u);
        }
    }
    const bool show = showBase && bid != 0xFFFFu && bid != 0u;
    const uint16_t reserve = show ? CallItemMgrNum(ctx, bid) : 0u;
    UpdateReserve(ctx, u, show, reserve, wepNo);
}
REGISTER_NATIVE_FUNCTION_AS(0x8008F8E0, RemakeHud_BulletInfoMove_8008F8E0, "RemakeHud_BulletInfoMove_8008F8E0");
