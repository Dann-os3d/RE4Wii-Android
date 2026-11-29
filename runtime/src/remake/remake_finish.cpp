// Mods: Leon's finishers of the 2023 remake from a mod pack's melee/finish.dat ("RE9 Finishers").
//
// Follows CubeEvil4's mod fork (runtime/finisher.cpp, patches 0921 & 0928, GPL-3.0):
//  - Standing stunned Ganado (kind 0): gun execution shot mixed alongside melee.dat kicks when the
//    equipped weapon matches and has ammo in the magazine.
//  - Kneeling stunned Ganado (kind 1): knife/hatchet execution finisher mixed alongside melee.dat kicks.
//  - Ganado lying on the floor in DownWakeWait (r_no_0 1, r_no_1 0x1E; kinds 2 face-down, 3 face-up):
//    offers the ACT_EXECUTE (59) prompt when Leon stands/walks near the body facing it; enemies with
//    hp > 450 take a non-lethal blow (450 dmg) and remain down until the animation ends, others enter
//    Dm_NeckBreak and dissolve after 150 frames if still on the floor.
//  - Parasite/core enemies follow HUNK's rule (no finisher: fall back to kick, no ground prompt).
//  - Stealth kills (kind 4) and box/hatchet/axe strikes are intentionally excluded here.
//
// Wii hooks live in main.dol so all 16 Ganado RELs work uniformly without REL patches:
//  - ActBtn.set (0x8007DF3C) -> NotePrompt tracks kick prompts for SetPlDamage.
//  - SetPlDamage (0x80137230) -> captures kick transitions into cPlayer::move (0x80072B00).
//  - MotionSetCore (0x8011C310) -> FilterMotionSet swaps Dm_NeckBreak 0x2BA/0x2BB for enemy/seq.
//  - EmCatchPLSet (0x800A0ABC) -> sets finisher catch placement and Pl_func_tbl[4] = plFinish.
//  - EmCatchMotionMove (0x800A0F80) -> zeros Dm_NeckBreak Timer on floor finishers so bodies don't slide.
//  - MotionMove (0x8011CCD8) -> OnEnemyMotionMove triggers ground ACT_EXECUTE prompts.
#include "abi_bridge.h"
#include "memory.h"
#include "ppc_runtime.h"
#include "remake_gate.h"
#include "runtime_log.h"
#include "system_bridge.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

extern "C" void func_80137230(CpuContext* ctx); // SetPlDamage(em, fn)
extern "C" void func_80072B00(CpuContext* ctx); // cPlayer::move(pl)
extern "C" void func_800A0ABC(CpuContext* ctx); // EmCatchPLSet(em, ang, type, x, y, z, fn)
extern "C" void func_800A0F80(CpuContext* ctx); // EmCatchMotionMove(model, rx, rz) -> end

namespace RemakeFinish {
namespace {
constexpr uint32_t kPG = 0x8043D580u;
constexpr uint32_t kPPL = 0x8043DEA0u;
constexpr uint32_t kPlFuncTbl4 = 0x802CC394u;   // Pl_func_tbl[4]
constexpr uint32_t kActBtnObj = 0x8032895Cu;
constexpr uint32_t kKeyOnLow = 0x80332E94u;     // Key + 0x14 (low 32 bits of Key.on)

// Synthetic guest callbacks for Pl_func_tbl[4] and ActBtn.set (dispatched via InvokeIndirectCpu).
constexpr uint32_t kFnPlFinish = 0x80003F00u;
constexpr uint32_t kFnPlFinishStart = 0x80003F08u;
constexpr uint32_t kFnGroundAction = 0x80003F10u;

// pG offsets (Wii RB4E08)
constexpr uint32_t kPGRoomId = 0x4FACu;
constexpr uint32_t kPGWeaponNo = 0x4FC0u;
constexpr uint32_t kPGPlType = 0x4FC8u;
constexpr uint32_t kPGStatusFlg2 = 0x501Cu + 8u;
constexpr uint32_t kStaPlEmActionBit = 0x40000000u; // bit 65 = word 2 bit (31 - 1)

// cModel / cPlayer offsets (Wii)
constexpr uint32_t kBeFlag = 0x00u;
constexpr uint32_t kPos = 0x94u;
constexpr uint32_t kAngY = 0xA4u;
constexpr uint32_t kRno0 = 0xFCu;
constexpr uint32_t kRno1 = 0xFDu;
constexpr uint32_t kRno2 = 0xFEu;
constexpr uint32_t kRno3 = 0xFFu;
constexpr uint32_t kModelId = 0x100u;
constexpr uint32_t kMotion = 0x1D8u;
constexpr uint32_t kSeqFrame = 0x298u;
constexpr uint32_t kAtari = 0x2B4u;
constexpr uint32_t kDmg = 0x328u;
constexpr uint32_t kSubArc = 0x37Cu;
constexpr uint32_t kCatchPosAdj = 0x3A0u;
constexpr uint32_t kCatchAtAdj = 0x3ACu;
constexpr uint32_t kCatchDir = 0x3B8u;
constexpr uint32_t kPEmCatch = 0x3BCu;

constexpr uint32_t kPlWork0 = 0x404u;
constexpr uint32_t kPlWork1 = 0x408u;
constexpr uint32_t kPlWork4 = 0x414u;
constexpr uint32_t kPlWork5 = 0x418u;
constexpr uint32_t kPlWep = 0x7ACu;
constexpr uint32_t kWepObjOfs = 0x34u;
constexpr uint32_t kPlBody = 0x7B8u;

// FREE_EM10 offsets (Wii)
constexpr uint32_t kEmHp = 0x322u;          // s16
constexpr uint32_t kEmBeFlg = 0x4ACu;       // u32
constexpr uint32_t kEmTimer = 0x4B0u;       // u32
constexpr uint32_t kEmParasite = 0x6B4u;    // u32
constexpr uint32_t kEmCore = 0x6B8u;        // u32
constexpr uint32_t kEmWakeTimer = 0x78Au;   // s16

// cParts offsets (Wii)
constexpr uint32_t kPartsMat12 = 0x24u;     // mat[1][2] at +0x0C + 6*4
constexpr uint32_t kPartsWorld = 0x70u;

constexpr uint32_t kActKick = 7u;
constexpr uint32_t kActExecute = 59u;
constexpr uint32_t kNeckEntry0 = 0x2BAu;
constexpr uint32_t kNeckEntry1 = 0x2BBu;

constexpr int kMaxFinishers = 32;
constexpr int kCatchFrames = 8;
constexpr float kCatchRate = 0.35f;
constexpr int kHokan = 4;
constexpr float kPi = 3.14159265f;
constexpr float kGroundReach = 1500.0f;
constexpr float kGroundCone = 1.2f;
constexpr int16_t kGroundKillHp = 450;
constexpr int16_t kGroundDamage = 450;
constexpr int kFloorFadeFrames = 150;
const char* const kKindName[4] = {"standing", "kneeling", "face-down", "face-up"};

struct Finish {
    uint8_t kind = 0;       // 0 standing, 1 kneeling, 2 face-down, 3 face-up (kind 4 skipped)
    uint8_t flags = 0;      // 1 knife out, 2 gun fires on shot frame
    uint8_t weapons[6] = {};
    uint32_t leon = 0;      // guest ptr
    uint32_t enemy = 0;     // guest ptr
    uint32_t seq = 0;       // guest ptr
    uint16_t leonEnd = 0;
    uint16_t enemyEnd = 0;
    uint16_t shot = 0;
    uint16_t kill = 0;
    uint16_t down = 0;
    uint16_t cancel = 0;
    float x = 0.0f;
    float z = 0.0f;
    float ang = 0.0f;
    float heading = 0.0f;
    float hipX = 0.0f;
    float hipZ = 0.0f;
    float line = 0.0f;
    char name[17] = {};
};

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct KickPromptEntry {
    uint32_t em = 0;
    uint32_t cb = 0;
};

bool g_loaded = false;
Finish g_fin[kMaxFinishers] = {};
int g_count = 0;
int g_active = -1;
int g_lastDrawn[4] = {-1, -1, -1, -1};
uint32_t g_seed = 0x9E3779B9u;

bool g_live = false;
uint32_t g_kickFn = 0;
bool g_ground = false;
uint32_t g_stabEm = 0;
uint32_t g_floorBody = 0;
int g_floorFrames = 0;
uint16_t g_floorRoom = 0;

uint32_t g_pendingKickEm = 0;
uint32_t g_pendingKickFn = 0;
constexpr size_t kPromptCap = 16;
KickPromptEntry g_prompts[kPromptCap] = {};
size_t g_promptNext = 0;

bool GuestPtr(uint32_t p) {
    return (p >= Memory::kMem1CachedBase && p < Memory::kMem1CachedBase + Memory::kMem1Size) ||
           (p >= Memory::kMem2CachedBase && p < Memory::kMem2CachedEnd);
}

uint32_t Be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint16_t Be16(const uint8_t* p) {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

float BeF32(const uint8_t* p) {
    const uint32_t u = Be32(p);
    float v = 0.0f;
    std::memcpy(&v, &u, sizeof(v));
    return v;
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

Vec3 ReadVec3(uint32_t addr) {
    return {ReadF32(addr), ReadF32(addr + 4u), ReadF32(addr + 8u)};
}

void WriteVec3(uint32_t addr, const Vec3& v) {
    WriteF32(addr, v.x);
    WriteF32(addr + 4u, v.y);
    WriteF32(addr + 8u, v.z);
}

int16_t ReadS16(uint32_t addr) {
    uint16_t u = 0;
    Memory::TryRead16(addr, u);
    return static_cast<int16_t>(u);
}

void WriteS16(uint32_t addr, int16_t v) {
    Memory::TryWrite16(addr, static_cast<uint16_t>(v));
}

float WrapAngle(float a) {
    while (a > kPi) a -= 2.0f * kPi;
    while (a < -kPi) a += 2.0f * kPi;
    return a;
}

float NextRandUnit() {
    g_seed = g_seed * 1664525u + 1013904223u;
    return static_cast<float>(static_cast<int32_t>(g_seed >> 16) - 32768) / 32768.0f;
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

void SetRno(uint32_t model, uint8_t r0, uint8_t r1, uint8_t r2, uint8_t r3) {
    Memory::Write8(model + kRno0, r0);
    Memory::Write8(model + kRno1, r1);
    Memory::Write8(model + kRno2, r2);
    Memory::Write8(model + kRno3, r3);
}

void SetDmg(uint32_t model, uint8_t oldKind, uint8_t newKind) {
    Memory::Write8(model + kDmg, oldKind);
    Memory::Write8(model + kDmg + 1u, newKind);
}

uint32_t ActivePlayer() {
    uint32_t pl = 0;
    return (Memory::TryRead32(kPPL, pl) && GuestPtr(pl)) ? pl : 0;
}

uint32_t ActiveGlobal() {
    uint32_t pG = 0;
    return (Memory::TryRead32(kPG, pG) && GuestPtr(pG)) ? pG : 0;
}

bool Leon() {
    const uint32_t pG = ActiveGlobal();
    const uint32_t pl = ActivePlayer();
    if (!pG || !pl) return false;
    uint32_t body = 0;
    return Memory::Read8(pG + kPGPlType) == 0 && Memory::TryRead32(pl + kPlBody, body) && GuestPtr(body);
}

bool HasSpecialState(uint32_t em) {
    uint32_t pCore = 0, pParasite = 0, beFlg = 0;
    Memory::TryRead32(em + kEmCore, pCore);
    Memory::TryRead32(em + kEmParasite, pParasite);
    Memory::TryRead32(em + kEmBeFlg, beFlg);
    return pCore != 0 || pParasite != 0 || (beFlg & 0x80u) != 0;
}

bool IsGanadoAlive(uint32_t em) {
    if (!GuestPtr(em)) return false;
    uint32_t beFlag = 0;
    if (!Memory::TryRead32(em + kBeFlag, beFlag) || (beFlag & 0x201u) != 1u) return false;
    const uint8_t id = Memory::Read8(em + kModelId);
    return id >= 0x10u && id <= 0x20u;
}

// Preserve callers' guest registers across nested ABI helper calls from hooks.
struct SavedAbiRegs {
    uint32_t r0, r3, r4, r5, r6, r7, r8, r9, r10, r11, r12, lr, ctr, cr, xer;
    double f0, f1, f2, f3, f4;
    explicit SavedAbiRegs(const CpuContext* ctx)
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

uint32_t CallGetPartsPtr(CpuContext* ctx, uint32_t model, uint32_t idx) {
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = model;
    ctx->gpr[4] = idx;
    InvokeDirectCpu<0x80119CC4u>(ctx);
    const uint32_t res = ctx->gpr[3];
    saved.Restore(ctx);
    return GuestPtr(res) ? res : 0;
}

void CallMotionSetCore(CpuContext* ctx, uint32_t model, uint32_t motionPtr, uint32_t m0, uint32_t m1, uint32_t hokan,
                       uint32_t flag) {
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = model;
    ctx->gpr[4] = motionPtr;
    ctx->gpr[5] = m0;
    ctx->gpr[6] = m1;
    ctx->gpr[7] = hokan;
    ctx->gpr[8] = flag;
    ctx->gpr[9] = 0;
    InvokeDirectCpu<0x8011C310u>(ctx);
    saved.Restore(ctx);
}

int CallMotionMove(CpuContext* ctx, uint32_t model) {
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = model;
    ctx->gpr[4] = 0;
    InvokeDirectCpu<0x8011CCD8u>(ctx);
    const int res = static_cast<int>(ctx->gpr[3]);
    saved.Restore(ctx);
    return res;
}

int CallEmCatchMotionMove(CpuContext* ctx, uint32_t pl, float rx, float rz) {
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = pl;
    ctx->fpr[1].d = rx;
    ctx->fpr[2].d = rz;
    InvokeDirectCpu<0x800A0F80u>(ctx);
    const int res = static_cast<int>(ctx->gpr[3]);
    saved.Restore(ctx);
    return res;
}

void CallEndPlDamage(CpuContext* ctx) {
    const SavedAbiRegs saved(ctx);
    InvokeDirectCpu<0x801372A0u>(ctx);
    saved.Restore(ctx);
}

void CallSetPriority(CpuContext* ctx, uint32_t model, uint32_t pri) {
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = model + kAtari;
    ctx->gpr[4] = pri;
    InvokeDirectCpu<0x80085404u>(ctx);
    saved.Restore(ctx);
}

void CallSetKnife(CpuContext* ctx, uint32_t body, uint32_t on) {
    if (!GuestPtr(body)) return;
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = body;
    ctx->gpr[4] = on;
    InvokeDirectCpu<0x80066610u>(ctx);
    saved.Restore(ctx);
}

void CallWepSetTrans(CpuContext* ctx, uint32_t wep, uint32_t on) {
    if (!GuestPtr(wep)) return;
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = wep;
    ctx->gpr[4] = on;
    ctx->gpr[5] = 0;
    InvokeDirectCpu<0x8013A190u>(ctx);
    saved.Restore(ctx);
}

bool CallBulletNum(CpuContext* ctx, uint32_t objWep) {
    if (!GuestPtr(objWep)) return false;
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = objWep;
    InvokeDirectCpu<0x8005E4ECu>(ctx);
    const bool has = ctx->gpr[3] != 0;
    saved.Restore(ctx);
    return has;
}

void CallObjWepTrigger(CpuContext* ctx, uint32_t objWep) {
    if (!GuestPtr(objWep)) return;
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = objWep;
    InvokeDirectCpu<0x8005E4E0u>(ctx);
    saved.Restore(ctx);
}

void CallGameAddPoint(CpuContext* ctx, uint32_t kind) {
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = kind;
    InvokeDirectCpu<0x80108480u>(ctx);
    saved.Restore(ctx);
}

void CallSndCall(CpuContext* ctx, uint32_t se, uint32_t posPtr, uint32_t pl) {
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = 1u;
    ctx->gpr[4] = se;
    ctx->gpr[5] = posPtr;
    ctx->gpr[6] = 0u;
    ctx->gpr[7] = 0u;
    ctx->gpr[8] = pl;
    InvokeDirectCpu<0x800779ACu>(ctx);
    saved.Restore(ctx);
}

bool CallJoyKamae(CpuContext* ctx) {
    const SavedAbiRegs saved(ctx);
    InvokeDirectCpu<0x80138180u>(ctx);
    const bool aiming = ctx->gpr[3] != 0;
    saved.Restore(ctx);
    return aiming;
}

void CallEstSet(CpuContext* ctx, const Vec3& pos, const Vec3& dir, uint32_t effId) {
    const SavedAbiRegs saved(ctx);
    const uint32_t sp = ctx->gpr[1];
    if (!GuestPtr(sp - 48u)) return;
    const uint32_t frame = sp - 48u;
    WriteVec3(frame + 16u, pos);
    WriteVec3(frame + 28u, dir);
    Memory::Write32(frame + 8u, 0u);
    Memory::Write32(frame + 12u, 0u);
    ctx->gpr[1] = frame;
    ctx->gpr[3] = 0u;
    ctx->gpr[4] = 0xFFFFFFFFu;
    ctx->gpr[5] = frame + 16u;
    ctx->gpr[6] = frame + 28u;
    ctx->gpr[7] = 0u; // EFF_CORE
    ctx->gpr[8] = effId;
    ctx->gpr[9] = 0u;
    ctx->gpr[10] = 0u; // ESP_CORE_KIND_NONE
    InvokeDirectCpu<0x800EA3F4u>(ctx);
    ctx->gpr[1] = sp;
    saved.Restore(ctx);
}

void CallActBtnExecute(CpuContext* ctx, uint32_t em) {
    const SavedAbiRegs saved(ctx);
    const uint32_t sp = ctx->gpr[1];
    if (!GuestPtr(sp - 16u)) return;
    const uint32_t frame = sp - 16u;
    Memory::Write32(frame + 8u, 0u); // extra = 0
    ctx->gpr[1] = frame;
    ctx->gpr[3] = kActBtnObj;
    ctx->gpr[4] = kActExecute;
    ctx->gpr[5] = 0xBu;
    ctx->gpr[6] = kFnGroundAction;
    ctx->gpr[7] = em;
    ctx->gpr[8] = 1u; // ACTCTR_WEP_SET_IGNORE
    ctx->gpr[9] = 1u; // DISP_A_NORMAL
    ctx->gpr[10] = 0u; // ACT_FUNC_NORMAL
    InvokeDirectCpu<0x8007DF3Cu>(ctx);
    ctx->gpr[1] = sp;
    saved.Restore(ctx);
}

void CallSetPlDamage(CpuContext* ctx, uint32_t em, uint32_t fn) {
    const SavedAbiRegs saved(ctx);
    ctx->gpr[3] = em;
    ctx->gpr[4] = fn;
    func_80137230(ctx);
    saved.Restore(ctx);
}

void Load() {
    if (g_loaded) return;
    g_loaded = true;
    g_count = 0;
    g_active = -1;
    if (!Remake::On() || !Remake::HasFinishDat()) return;

    const std::filesystem::path path = Remake::FinishDatPath();
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return;
    const auto sz = f.tellg();
    if (sz < 0x44 || static_cast<uint64_t>(sz) > kRemakeFinishSize) return;
    const size_t size = static_cast<size_t>(sz);
    std::vector<uint8_t> data(size);
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size))) return;

    const uint32_t count = Be32(data.data());
    bool ok = count >= 2u && count <= 0x400u && 0x10u + count * 8u <= size && Be32(data.data() + 4u) == 0u;
    static uint32_t at[0x401];
    for (uint32_t i = 0; ok && i < count; ++i) {
        at[i] = Be32(data.data() + 0x10u + i * 4u);
        ok = at[i] >= 0x10u + count * 8u && at[i] < size && (at[i] & 3u) == 0u && (i == 0 || at[i] >= at[i - 1]);
    }
    at[count] = static_cast<uint32_t>(size);

    const uint8_t* fin = ok ? data.data() + at[0] : nullptr;
    const uint32_t tabLen = ok ? at[1] - at[0] : 0u;
    const bool fin2 = ok && tabLen >= 8u && std::memcmp(fin, "FIN2", 4) == 0;
    const uint32_t rec = fin2 ? 72u : 60u;
    const uint32_t n = (ok && tabLen >= 8u && (fin2 || std::memcmp(fin, "FIN1", 4) == 0)) ? Be32(fin + 4u) : 0u;
    ok = ok && n >= 1u && n <= static_cast<uint32_t>(kMaxFinishers) && 8u + n * rec <= tabLen;

    Finish parsed[kMaxFinishers] = {};
    int outCount = 0;
    for (uint32_t i = 0; ok && i < n; ++i) {
        const uint8_t* r = fin + 8u + i * rec;
        Finish t{};
        t.kind = r[0];
        t.flags = r[1];
        std::memcpy(t.weapons, r + 2u, 6u);
        const uint16_t li = Be16(r + 8u), ei = Be16(r + 10u), si = Be16(r + 12u);
        if (li == 0 || ei == 0 || si == 0 || li >= count || ei >= count || si >= count || t.kind > 4u ||
            (t.kind > 1u && !fin2)) {
            ok = false;
            break;
        }
        t.leon = kRemakeFinishAddr + at[li];
        t.enemy = kRemakeFinishAddr + at[ei];
        t.seq = kRemakeFinishAddr + at[si];
        t.leonEnd = Be16(r + 16u);
        t.enemyEnd = Be16(r + 18u);
        t.shot = Be16(r + 20u);
        t.kill = Be16(r + 22u);
        t.down = Be16(r + 24u);
        t.cancel = Be16(r + 26u);
        t.x = BeF32(r + 28u);
        t.z = BeF32(r + 32u);
        t.ang = BeF32(r + 36u);
        t.heading = BeF32(r + 40u);
        std::memcpy(t.name, r + 44u, 16u);
        t.name[16] = '\0';
        if (fin2) {
            t.hipX = BeF32(r + 60u);
            t.hipZ = BeF32(r + 64u);
            t.line = BeF32(r + 68u);
        }
        ok = Be16(data.data() + at[li]) >= t.leonEnd && data[at[li] + 2u] != 0 &&
             Be16(data.data() + at[ei]) >= t.enemyEnd && data[at[ei] + 2u] != 0 &&
             Be16(data.data() + at[si]) == t.enemyEnd + 1u && t.kill <= t.enemyEnd &&
             t.cancel <= t.leonEnd && std::isfinite(t.x) && std::isfinite(t.z) &&
             std::fabs(t.x) < 5000.0f && std::fabs(t.z) < 5000.0f;
        if (ok && t.kind <= 3u) {
            parsed[outCount++] = t;
        }
    }

    if (!ok || !Memory::Contains(kRemakeFinishAddr, size)) {
        RT_LOGF(RT_TAG_RUNTIME, "finisher: %s is not a valid finishers archive (%zu bytes)\n",
                path.string().c_str(), size);
        return;
    }

    std::memcpy(Memory::GetPointer(kRemakeFinishAddr, size), data.data(), size);
    std::memcpy(g_fin, parsed, sizeof(Finish) * static_cast<size_t>(outCount));
    g_count = outCount;
    RT_LOGF(RT_TAG_RUNTIME, "finisher: %s loaded: %d finishers (%zu bytes at 0x%08X)\n",
            path.string().c_str(), g_count, size, kRemakeFinishAddr);
}

bool WeaponFits(const Finish& t, uint8_t weaponNo) {
    if (t.weapons[0] == 0) return true;
    for (int i = 0; i < 6 && t.weapons[i] != 0; ++i) {
        if (t.weapons[i] == weaponNo) return true;
    }
    return false;
}

uint32_t ActiveObjWep(uint32_t pl) {
    uint32_t wep = 0, objWep = 0;
    if (!Memory::TryRead32(pl + kPlWep, wep) || !GuestPtr(wep)) return 0;
    if (!Memory::TryRead32(wep + kWepObjOfs, objWep) || !GuestPtr(objWep)) return 0;
    return objWep;
}

int Candidates(CpuContext* ctx, int kind, int* out) {
    if (kind < 0 || kind > 3 || !Remake::On() || !Remake::HasFinishDat() || !Leon()) return 0;
    Load();
    const uint32_t pG = ActiveGlobal();
    const uint32_t pl = ActivePlayer();
    const uint8_t weaponNo = Memory::Read8(pG + kPGWeaponNo);
    int n = 0;
    for (int i = 0; i < g_count; ++i) {
        const Finish& t = g_fin[i];
        if (t.kind != static_cast<uint8_t>(kind) || !WeaponFits(t, weaponNo)) continue;
        if ((t.flags & 2u) != 0) {
            const uint32_t objWep = ActiveObjWep(pl);
            if (!objWep || !CallBulletNum(ctx, objWep)) continue;
        }
        out[n++] = i;
    }
    return n;
}

bool Ready(CpuContext* ctx, int kind) {
    int c[kMaxFinishers];
    return Candidates(ctx, kind, c) > 0;
}

bool Arm(CpuContext* ctx, int kind) {
    int c[kMaxFinishers];
    const int n = Candidates(ctx, kind, c);
    if (n <= 0) {
        g_active = -1;
        return false;
    }
    int pick = c[0];
    for (int tries = 0; n > 1 && tries < 8; ++tries) {
        g_seed = g_seed * 1664525u + 1013904223u;
        pick = c[(g_seed >> 16) % static_cast<uint32_t>(n)];
        if (pick != g_lastDrawn[kind]) break;
    }
    g_lastDrawn[kind] = pick;
    g_active = pick;
    const uint32_t pG = ActiveGlobal();
    RT_LOGF(RT_TAG_RUNTIME, "finisher: %s drawn for a %s enemy (%d fit, weapon %u)\n", g_fin[pick].name,
            kKindName[kind], n, static_cast<unsigned>(Memory::Read8(pG + kPGWeaponNo)));
    return true;
}

void RestoreWeapons(CpuContext* ctx, uint32_t pl) {
    if (g_live) {
        g_live = false;
        if (g_active >= 0 && (g_fin[g_active].flags & 1u) != 0) {
            uint32_t body = 0;
            if (Memory::TryRead32(pl + kPlBody, body)) CallSetKnife(ctx, body, 0u);
        }
        uint32_t wep = 0;
        if (Memory::TryRead32(pl + kPlWep, wep)) CallWepSetTrans(ctx, wep, 1u);
    }
    g_active = -1;
}

void EndFinisher(CpuContext* ctx, uint32_t pl) {
    g_stabEm = 0;
    RestoreWeapons(ctx, pl);
    CallEndPlDamage(ctx);
    SetDmg(pl, 0u, 0x0Fu);
}

void BloodAt(CpuContext* ctx, uint32_t em, const Vec3& from) {
    if (!GuestPtr(em)) return;
    const uint32_t parts = CallGetPartsPtr(ctx, em, 4u);
    if (!parts) return;
    const Vec3 pos = ReadVec3(parts + kPartsWorld);
    Vec3 dir{pos.x - from.x, pos.y - from.y, pos.z - from.z};
    const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (len > 1.0f) {
        dir.x /= len;
        dir.y /= len;
        dir.z /= len;
    }
    CallEstSet(ctx, pos, dir, 1u);
    for (int i = 0; i < 2; ++i) {
        Vec3 jitter{pos.x + NextRandUnit() * 150.0f, pos.y + NextRandUnit() * 150.0f,
                    pos.z + NextRandUnit() * 150.0f};
        CallEstSet(ctx, jitter, dir, 2u);
    }
}

int LyingKind(CpuContext* ctx, uint32_t em) {
    const uint32_t hip = CallGetPartsPtr(ctx, em, 0u);
    return (hip && ReadF32(hip + kPartsMat12) > 0.0f) ? 3 : 2;
}

void GroundPlace(CpuContext* ctx, uint32_t em, const Finish& t, Vec3& root, float& ang, Vec3& at, float& al) {
    const uint32_t hipP = CallGetPartsPtr(ctx, em, 0u);
    const uint32_t neckP = CallGetPartsPtr(ctx, em, 4u);
    const uint32_t pl = ActivePlayer();
    const Vec3 hip = hipP ? ReadVec3(hipP + kPartsWorld) : ReadVec3(em + kPos);
    const Vec3 neck = neckP ? ReadVec3(neckP + kPartsWorld) : hip;
    ang = WrapAngle(std::atan2(neck.x - hip.x, neck.z - hip.z) - t.line);
    const float s = std::sin(ang), c = std::cos(ang);
    const Vec3 emPos = ReadVec3(em + kPos);
    const Vec3 plPos = ReadVec3(pl + kPos);
    root.x = hip.x - (c * t.hipX + s * t.hipZ);
    root.y = emPos.y;
    root.z = hip.z - (-s * t.hipX + c * t.hipZ);
    al = WrapAngle(ang - t.heading);
    const float sl = std::sin(al), cl = std::cos(al);
    at.x = root.x - (cl * t.x + sl * t.z);
    at.y = plPos.y;
    at.z = root.z - (-sl * t.x + cl * t.z);
}

void WatchTick(CpuContext* ctx, uint32_t pl) {
    const uint32_t pG = ActiveGlobal();
    if (g_floorBody != 0) {
        const uint16_t roomId = pG ? Memory::Read16(pG + kPGRoomId) : 0u;
        if (!pG || roomId != g_floorRoom || !IsGanadoAlive(g_floorBody)) {
            g_floorBody = 0;
        } else {
            const uint8_t r0 = Memory::Read8(g_floorBody + kRno0);
            const uint8_t r1 = Memory::Read8(g_floorBody + kRno1);
            if (r0 == 3u && r1 == 0u) {
                if (++g_floorFrames >= kFloorFadeFrames) {
                    SetRno(g_floorBody, 3u, 3u, 0u, 0u);
                    RT_LOGF(RT_TAG_RUNTIME, "finisher: the Ganado killed on the floor (id %#x) dissolves\n",
                            static_cast<unsigned>(Memory::Read8(g_floorBody + kModelId)));
                    g_floorBody = 0;
                }
            } else if (r0 == 3u) {
                g_floorBody = 0;
            }
        }
    }
    if (g_live && pl != 0) {
        const uint32_t fn = Memory::Read32(kPlFuncTbl4);
        if (Memory::Read8(pl + kRno0) != 4u || (fn != kFnPlFinish && fn != kFnPlFinishStart)) {
            RT_LOGF(RT_TAG_RUNTIME, "finisher: cut short (routine %u): knife away, gun shown\n",
                    static_cast<unsigned>(Memory::Read8(pl + kRno0)));
            RestoreWeapons(ctx, pl);
        }
    }
}
} // namespace

void FilterMotionSet(uint32_t model, uint32_t motionPtr, uint32_t& m0, uint32_t& m1, uint32_t hokan, uint32_t& flag) {
    if (!Remake::On() || !Remake::HasFinishDat() || g_active < 0 || !GuestPtr(model) || !Leon()) return;
    if (hokan != 0 || flag != 1u || motionPtr != model + kMotion || model == ActivePlayer()) return;
    // Story Ganado archives lack HUNK's 0x2BA/0x2BB motions (empty/alias offsets), so match Dm_NeckBreak
    // directly by its routine state (r_no_0 == 2, r_no_1 == 0x15) rather than non-zero ArcPtr(0x2BA/0x2BB).
    if (!IsGanadoAlive(model) || Memory::Read8(model + kRno0) != 2u || Memory::Read8(model + kRno1) != 0x15u) return;
    const Finish& t = g_fin[g_active];
    if (t.enemy == 0 || t.seq == 0) return;
    m0 = t.enemy;
    m1 = t.seq;
    RT_LOGF(RT_TAG_RUNTIME, "finisher: %s enemy motion %08X / seq %08X\n", t.name, m0, m1);
}

void NotePrompt(uint32_t actId, uint32_t cb, uint32_t em) {
    if (!Remake::On() || !Remake::HasFinishDat() || cb == kFnGroundAction || !GuestPtr(em)) return;
    if (actId != kActKick && actId != kActExecute) return;
    for (auto& e : g_prompts) {
        if (e.em == em) {
            e.cb = cb;
            return;
        }
    }
    g_prompts[g_promptNext] = {em, cb};
    g_promptNext = (g_promptNext + 1u) % kPromptCap;
}

void OnEnemyMotionMove(CpuContext* ctx, uint32_t em) {
    if (!Remake::On() || !Remake::HasFinishDat() || !IsGanadoAlive(em) || !Leon()) return;
    if (Memory::Read8(em + kRno0) != 1u || Memory::Read8(em + kRno1) != 0x1Eu) return; // DownWakeWait
    const uint32_t pl = ActivePlayer();
    if (!pl || Memory::Read8(pl + kRno0) != 0u || Memory::Read8(pl + kRno1) > 4u) return;
    if (ReadS16(em + kEmHp) <= 0 || HasSpecialState(em)) return;

    if (!ctx || CallJoyKamae(ctx)) return;
    const int kind = LyingKind(ctx, em);
    if (!Ready(ctx, kind)) return;

    const uint32_t hipP = CallGetPartsPtr(ctx, em, 0u);
    if (!hipP) return;
    const Vec3 hip = ReadVec3(hipP + kPartsWorld);
    const Vec3 emPos = ReadVec3(em + kPos);
    const Vec3 plPos = ReadVec3(pl + kPos);
    const float dx = hip.x - plPos.x;
    const float dz = hip.z - plPos.z;
    if (dx * dx + dz * dz > kGroundReach * kGroundReach || std::fabs(emPos.y - plPos.y) > 600.0f) return;
    if (std::fabs(WrapAngle(std::atan2(dx, dz) - ReadF32(pl + kAngY))) > kGroundCone) return;

    CallActBtnExecute(ctx, em);
}
} // namespace RemakeFinish

extern "C" void RemakeFinish_PlFinish_80003F00(CpuContext* ctx) {
    using namespace RemakeFinish;
    const uint32_t pl = static_cast<uint32_t>(ctx->gpr[3]);
    if (!GuestPtr(pl)) return;
    uint32_t em = 0;
    Memory::TryRead32(pl + kPEmCatch, em);
    SetDmg(pl, 0u, 0x1Eu);
    if (const uint32_t pG = ActiveGlobal()) {
        uint32_t flg2 = 0;
        if (Memory::TryRead32(pG + kPGStatusFlg2, flg2)) {
            Memory::Write32(pG + kPGStatusFlg2, flg2 | kStaPlEmActionBit);
        }
    }
    if (g_active < 0) {
        EndFinisher(ctx, pl);
        return;
    }
    const Finish& t = g_fin[g_active];
    uint8_t r2 = Memory::Read8(pl + kRno2);
    if (r2 == 0) {
        CallMotionSetCore(ctx, pl, pl + kMotion, t.leon, 0u, static_cast<uint32_t>(kHokan), 1u);
        CallGameAddPoint(ctx, 9u); // LVADD_CRITICALHIT
        if ((t.flags & 1u) != 0) {
            uint32_t wep = 0, body = 0;
            if (Memory::TryRead32(pl + kPlWep, wep)) CallWepSetTrans(ctx, wep, 0u);
            if (Memory::TryRead32(pl + kPlBody, body)) CallSetKnife(ctx, body, 1u);
        }
        g_live = true;
        Memory::Write32(pl + kPlWork0, static_cast<uint32_t>(kCatchFrames));
        Memory::Write32(pl + kPlWork1, 0u);
        Memory::Write8(pl + kRno2, 1u);
        RT_LOGF(RT_TAG_RUNTIME, "finisher: %s plays (%u frames)\n", t.name, static_cast<unsigned>(t.leonEnd));
    }
    int end = 0;
    uint32_t work0 = 0;
    Memory::TryRead32(pl + kPlWork0, work0);
    if (work0 != 0) {
        Memory::Write32(pl + kPlWork0, work0 - 1u);
        end = CallEmCatchMotionMove(ctx, pl, kCatchRate, kCatchRate);
    } else {
        end = CallMotionMove(ctx, pl);
    }
    const int frame = static_cast<int>(ReadF32(pl + kSeqFrame));
    uint32_t work1 = 0;
    Memory::TryRead32(pl + kPlWork1, work1);
    if ((t.flags & 2u) != 0 && (work1 & 1u) == 0 && frame >= static_cast<int>(t.shot)) {
        work1 |= 1u;
        Memory::Write32(pl + kPlWork1, work1);
        const uint32_t objWep = ActiveObjWep(pl);
        if (objWep && CallBulletNum(ctx, objWep)) {
            CallObjWepTrigger(ctx, objWep);
            Memory::Write8(objWep + kRno0, 2u);
            Memory::Write8(objWep + kRno1, 0u);
            Memory::Write32(pl + kPlWork4, 1u);
            Memory::Write32(pl + kPlWork5, 1u);
        }
        if (const uint32_t hand = CallGetPartsPtr(ctx, pl, 10u)) {
            BloodAt(ctx, em, ReadVec3(hand + kPartsWorld));
        }
    }
    if ((work1 & 2u) == 0 && frame >= static_cast<int>(t.kill)) {
        work1 |= 2u;
        Memory::Write32(pl + kPlWork1, work1);
        if (g_stabEm != 0 && g_stabEm == em && GuestPtr(em)) {
            const int16_t before = ReadS16(em + kEmHp);
            const int16_t after = before > kGroundDamage ? static_cast<int16_t>(before - kGroundDamage) : 1;
            WriteS16(em + kEmHp, after);
            RT_LOGF(RT_TAG_RUNTIME, "finisher: on the floor: the blow takes %d of %d life (the Ganado lives on)\n",
                    static_cast<int>(before - after), static_cast<int>(before));
        }
        if ((t.flags & 2u) == 0) {
            const uint32_t hand = CallGetPartsPtr(ctx, pl, 10u);
            if (hand) BloodAt(ctx, em, ReadVec3(hand + kPartsWorld));
            CallSndCall(ctx, 0xFu, pl + kPos, pl);
        }
    }
    uint32_t keyOn = 0;
    Memory::TryRead32(kKeyOnLow, keyOn);
    if (end != 0 || frame >= static_cast<int>(t.leonEnd) ||
        (frame >= static_cast<int>(t.cancel) && (CallJoyKamae(ctx) || (keyOn & 0x10Fu) != 0))) {
        EndFinisher(ctx, pl);
        return;
    }
    WriteVec3(pl + kCatchAtAdj, ReadVec3(pl + kPos));
}
REGISTER_NATIVE_FUNCTION_AS(0x80003F00, RemakeFinish_PlFinish_80003F00, "RemakeFinish_PlFinish_80003F00");

extern "C" void RemakeFinish_PlFinishStart_80003F08(CpuContext* ctx) {
    using namespace RemakeFinish;
    const uint32_t pl = static_cast<uint32_t>(ctx->gpr[3]);
    if (!GuestPtr(pl)) return;
    uint32_t em = 0;
    Memory::TryRead32(pl + kPEmCatch, em);
    if (g_active < 0 || !GuestPtr(em)) {
        RestoreWeapons(ctx, pl);
        if (!g_kickFn || g_ground) {
            EndFinisher(ctx, pl);
            return;
        }
        Memory::Write32(kPlFuncTbl4, g_kickFn);
        InvokeIndirectCpu(g_kickFn, ctx);
        return;
    }
    if (Memory::Read8(pl + kRno2) == 0) {
        if (HasSpecialState(em)) {
            g_active = -1;
            if (!g_kickFn || g_ground) {
                EndFinisher(ctx, pl);
                return;
            }
            RT_LOGF(RT_TAG_RUNTIME, "finisher: a Ganado with a parasite or a core: the game's kick (HUNK's rule)\n");
            Memory::Write32(kPlFuncTbl4, g_kickFn);
            InvokeIndirectCpu(g_kickFn, ctx);
            return;
        }
        SetRno(em, 2u, 0x15u, 0u, 0u);
        SetDmg(em, 0u, 0x1Eu);
        Memory::Write8(pl + kRno2, 1u);
        Memory::Write32(pl + kPlWork0, 10u);
    }
    CallMotionMove(ctx, pl);
    uint32_t work0 = 0;
    if (Memory::TryRead32(pl + kPlWork0, work0) && work0 > 0) {
        --work0;
        Memory::Write32(pl + kPlWork0, work0);
        if (work0 == 0) {
            g_active = -1;
            if (!g_kickFn || g_ground) {
                RT_LOGF(RT_TAG_RUNTIME, "finisher: the enemy on the floor did not take the finisher\n");
                EndFinisher(ctx, pl);
                return;
            }
            RT_LOGF(RT_TAG_RUNTIME, "finisher: the enemy did not take the finisher: the game's kick\n");
            Memory::Write32(kPlFuncTbl4, g_kickFn);
            Memory::Write8(pl + kRno2, 0u);
            // Preserve standing vs kneeling flag already in r_no_3.
        }
    }
}
REGISTER_NATIVE_FUNCTION_AS(0x80003F08, RemakeFinish_PlFinishStart_80003F08, "RemakeFinish_PlFinishStart_80003F08");

extern "C" void RemakeFinish_GroundAction_80003F10(CpuContext* ctx) {
    using namespace RemakeFinish;
    const uint32_t em = static_cast<uint32_t>(ctx->gpr[3]);
    if (!Remake::On() || !Remake::HasFinishDat() || !GuestPtr(em) || !Leon()) return;
    const int kind = LyingKind(ctx, em);
    if (!Arm(ctx, kind)) return;
    g_ground = true;
    g_kickFn = 0u;
    const Finish& t = g_fin[g_active];
    const uint32_t pl = ActivePlayer();
    const int16_t hp = ReadS16(em + kEmHp);
    if (hp > kGroundKillHp) {
        Vec3 root, at;
        float ang = 0.0f, al = 0.0f;
        GroundPlace(ctx, em, t, root, ang, at, al);
        g_stabEm = em;
        CallSetPlDamage(ctx, em, kFnPlFinish);
        SetDmg(pl, 0u, 0x1Eu);
        const Vec3 plPos = ReadVec3(pl + kPos);
        WriteVec3(pl + kCatchPosAdj, {at.x - plPos.x, 0.0f, at.z - plPos.z});
        WriteF32(pl + kCatchDir, WrapAngle(al - ReadF32(pl + kAngY)));
        WriteVec3(pl + kCatchAtAdj, plPos);
        WriteVec3(em + kCatchAtAdj, ReadVec3(em + kPos));
        const int16_t hold = static_cast<int16_t>(t.leonEnd + 15u);
        if (ReadS16(em + kEmWakeTimer) < hold) WriteS16(em + kEmWakeTimer, hold);
        RT_LOGF(RT_TAG_RUNTIME, "finisher: on the floor (%s): %s, a blow only (life %d over %d)\n", kKindName[kind],
                t.name, static_cast<int>(hp), static_cast<int>(kGroundKillHp));
        return;
    }
    RT_LOGF(RT_TAG_RUNTIME, "finisher: on the floor (%s): %s\n", kKindName[kind], t.name);
    CallSetPlDamage(ctx, em, kFnPlFinishStart);
    SetDmg(pl, 0u, 0x1Eu);
}
REGISTER_NATIVE_FUNCTION_AS(0x80003F10, RemakeFinish_GroundAction_80003F10, "RemakeFinish_GroundAction_80003F10");

extern "C" void RemakeFinish_SetPlDamage_80137230(CpuContext* ctx) {
    using namespace RemakeFinish;
    if (!Remake::On() || !Remake::HasFinishDat()) {
        func_80137230(ctx);
        return;
    }
    const uint32_t em = static_cast<uint32_t>(ctx->gpr[3]);
    const uint32_t fn = static_cast<uint32_t>(ctx->gpr[4]);
    if (fn != kFnPlFinish && fn != kFnPlFinishStart && Leon() && IsGanadoAlive(em) &&
        Memory::Read8(em + kRno0) == 2u) {
        for (auto& p : g_prompts) {
            if (p.em == em) {
                p.em = 0;
                g_pendingKickEm = em;
                g_pendingKickFn = fn;
                break;
            }
        }
    }
    func_80137230(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x80137230, RemakeFinish_SetPlDamage_80137230, "RemakeFinish_SetPlDamage_80137230");

extern "C" void RemakeFinish_PlayerMove_80072B00(CpuContext* ctx) {
    using namespace RemakeFinish;
    if (Remake::On() && Remake::HasFinishDat()) {
        const uint32_t pl = static_cast<uint32_t>(ctx->gpr[3]);
        WatchTick(ctx, pl);
        if (g_pendingKickEm != 0 && GuestPtr(pl) && pl == ActivePlayer() &&
            Memory::Read8(pl + kRno0) == 4u && Memory::Read8(pl + kRno2) == 0u) {
            uint32_t em = 0;
            Memory::TryRead32(pl + kPEmCatch, em);
            const uint32_t pendingEm = g_pendingKickEm;
            const uint32_t pendingFn = g_pendingKickFn;
            g_pendingKickEm = 0;
            g_pendingKickFn = 0;
            if (em == pendingEm && GuestPtr(em)) {
                const int kind = Memory::Read8(pl + kRno3) != 0 ? 1 : 0;
                const bool allowFinish = !HasSpecialState(em) && Ready(ctx, kind);
                const int pick = RemakeMelee::DrawKickOrFinish(kind, allowFinish);
                if (pick == RemakeMelee::kFinishPick && Arm(ctx, kind)) {
                    g_kickFn = pendingFn;
                    g_ground = false;
                    Memory::Write32(kPlFuncTbl4, kFnPlFinishStart);
                } else {
                    g_active = -1;
                    RemakeMelee::ForceNextPick(kind, pick);
                }
            }
        } else if (g_pendingKickEm != 0 && (!GuestPtr(pl) || Memory::Read8(pl + kRno0) != 4u)) {
            g_pendingKickEm = 0;
            g_pendingKickFn = 0;
        }
    }
    func_80072B00(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x80072B00, RemakeFinish_PlayerMove_80072B00, "RemakeFinish_PlayerMove_80072B00");

extern "C" void RemakeFinish_EmCatchPLSet_800A0ABC(CpuContext* ctx) {
    using namespace RemakeFinish;
    const uint32_t em = static_cast<uint32_t>(ctx->gpr[3]);
    if (!Remake::On() || !Remake::HasFinishDat() || g_active < 0 || !Leon() || !GuestPtr(em) ||
        Memory::Read8(em + kRno0) != 2u || Memory::Read8(em + kRno1) != 0x15u) {
        func_800A0ABC(ctx);
        return;
    }
    const Finish& t = g_fin[g_active];
    const uint32_t pl = ActivePlayer();
    const uint32_t pG = ActiveGlobal();
    if (t.kind == 2u || t.kind == 3u) {
        Vec3 root, at;
        float ang = 0.0f, al = 0.0f;
        GroundPlace(ctx, em, t, root, ang, at, al);
        WriteF32(em + kAngY, ang);
        WriteF32(em + kPos, root.x);
        WriteF32(em + kPos + 8u, root.z);
        const Vec3 plPos = ReadVec3(pl + kPos);
        WriteVec3(pl + kCatchPosAdj, {at.x - plPos.x, 0.0f, at.z - plPos.z});
        WriteF32(pl + kCatchDir, WrapAngle(al - ReadF32(pl + kAngY)));
        WriteVec3(em + kCatchPosAdj, {0.0f, 0.0f, 0.0f});
        WriteF32(em + kCatchDir, 0.0f);
        CallSetPriority(ctx, pl, 1u);
        CallSetPriority(ctx, em, 1u);
        WriteVec3(em + kCatchAtAdj, ReadVec3(em + kPos));
        WriteVec3(pl + kCatchAtAdj, plPos);
        Memory::Write32(em + kPEmCatch, pl);
        Memory::Write32(pl + kPEmCatch, em);
        uint32_t subArc = 0;
        if (Memory::TryRead32(em + kSubArc, subArc)) Memory::Write32(pl + kSubArc, subArc);
        CallSetPlDamage(ctx, em, kFnPlFinish);
        g_floorBody = em;
        g_floorFrames = 0;
        g_floorRoom = pG ? Memory::Read16(pG + kPGRoomId) : 0u;
        RT_LOGF(RT_TAG_RUNTIME, "finisher: on the floor: placed %.0f mm away, turn %.0f deg\n",
                std::sqrt(ReadF32(pl + kCatchPosAdj) * ReadF32(pl + kCatchPosAdj) +
                          ReadF32(pl + kCatchPosAdj + 8u) * ReadF32(pl + kCatchPosAdj + 8u)),
                ReadF32(pl + kCatchDir) * 57.29578f);
        return;
    }

    ctx->fpr[1].d = t.ang;
    ctx->gpr[4] = t.kind != 0 ? 1u : 2u;
    ctx->fpr[2].d = t.x;
    ctx->fpr[3].d = 0.0;
    ctx->fpr[4].d = t.z;
    ctx->gpr[5] = kFnPlFinish;
    func_800A0ABC(ctx);
    const float dir = WrapAngle(ReadF32(em + kCatchDir) + t.heading - kPi + t.ang);
    WriteF32(em + kCatchDir, dir);
}
REGISTER_NATIVE_FUNCTION_AS(0x800A0ABC, RemakeFinish_EmCatchPLSet_800A0ABC, "RemakeFinish_EmCatchPLSet_800A0ABC");

extern "C" void RemakeFinish_EmCatchMotionMove_800A0F80(CpuContext* ctx) {
    using namespace RemakeFinish;
    const uint32_t model = static_cast<uint32_t>(ctx->gpr[3]);
    if (Remake::On() && Remake::HasFinishDat() && g_active >= 0 &&
        (g_fin[g_active].kind == 2u || g_fin[g_active].kind == 3u) && Leon()) {
        const uint32_t pl = ActivePlayer();
        uint32_t catchEm = 0;
        if (pl && Memory::TryRead32(pl + kPEmCatch, catchEm) && model == catchEm && GuestPtr(model)) {
            Memory::Write32(model + kEmTimer, 0u);
            ctx->gpr[3] = static_cast<uint32_t>(CallMotionMove(ctx, model));
            return;
        }
    }
    func_800A0F80(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x800A0F80, RemakeFinish_EmCatchMotionMove_800A0F80, "RemakeFinish_EmCatchMotionMove_800A0F80");
