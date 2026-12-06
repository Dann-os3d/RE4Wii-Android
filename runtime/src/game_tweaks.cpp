#include "game_tweaks.h"

#include "hle_stubs.h"
#include <aurora/aurora.h>
#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>
#include "det_clock.h"
#include "display_settings.h"
#include "host_suspend.h"
#include "memory.h"
#include "ppc_runtime.h"
#include "minimap.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "timebase_contract.h"
#include "virtual_remote.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace GameTweaks {
namespace {

// pRK (RESET_KEEP_WORK, sbss, GC 0x80315AD4): the only r13 slot main.dol reads +0x10 (reset_flag) and
// +0x17 (logo_skip_enable) from. The title sets logo_skip_enable once its menu has been shown, so a soft
// reset skips the Nintendo logo, the health warning and the Capcom logo; titleWait reads it once
// title.dat is loaded. Skip Boot keeps it at 1 from the first retrace pRK is set.
constexpr uint32_t kPRKAddr = 0x8043E19Cu;
constexpr uint32_t kLogoSkipWordOffset = 0x14u;  // language .. logo_skip_enable (its low byte)

// The Wii Remote strap screen ("Wii/strap_eng.tpl", "Wii/wpad_xxx.tpl"), a task of the Wii build's
// tv_mode.cpp: 0x8016AE34 creates it and keeps it at r13-0x6610; its step 0x8016B070 runs a state byte
// at +1 and a counter at +4. State 1 waits 900 steps (0x384) and only reads A once the counter is
// below 0x30C; at 0 it moves on to state 2, the fade out. Skip Boot sets the counter to 1 once A would
// be read: earlier, the fade out starts over the 30-step fade in and the title menu ignores input.
constexpr uint32_t kStrapTaskPtr = 0x8043E410u;
constexpr uint32_t kStrapWaitState = 1u;
constexpr uint32_t kStrapReadsA = 0x30Cu;

// pSys (SYSTEM_SAVE_WORK, sdata next to pG): u8 brightness at +0x0A, the third byte of the word at
// +0x08 (language, eff_country, brightness, pad_type); main.dol reads and writes +0x0A off it as GC
// does. Render_done hands it to Bg_brightness_set every frame: the display copy's vertical filter is
// scaled by brightness / 64. The Options menu keeps it within 64 - 30 .. 64 + 50.
constexpr uint32_t kPSysAddr = 0x8043D584u;
constexpr uint32_t kBrightnessWordOffset = 0x08u;
constexpr int kBrightnessDefault = 0x40;

std::atomic<int> g_brightness{kBrightnessDefault};

bool GuestPointer(uint32_t p) {
    // Only MEM1 and MEM2 (128 MB here; RELs live at 0x96...). A stale word read during a room load
    // can point into the unmapped gap between them (0x88F757D7, OPPO CPH1933 crash in room 300),
    // and Read32 faults there instead of failing.
    return (p >= Memory::kMem1CachedBase && p < Memory::kMem1CachedBase + Memory::kMem1Size) ||
           (p >= Memory::kMem2CachedBase && p < Memory::kMem2CachedEnd);
}

// Once, while the strap screen waits and would take A: the counter left at 1, as an early A press.
// The task pointer stays set after the task ends, so this only runs until it has done its write or the
// boot is long over.
void SkipStrapScreen() {
    static bool done = false;
    static uint32_t retraces = 0;
    if (done || ++retraces > 60u * 120u) {
        return;
    }
    uint32_t task = 0, head = 0, counter = 0;
    if (!Memory::TryRead32(kStrapTaskPtr, task) || !GuestPointer(task) || !Memory::TryRead32(task, head) ||
        ((head >> 16) & 0xFFu) != kStrapWaitState || !Memory::TryRead32(task + 4u, counter) ||
        counter <= 1u || counter >= kStrapReadsA) {
        return;
    }
    if (Memory::TryWrite32(task + 4u, 1u)) {
        done = true;
        RT_LOGF(RT_TAG_OS, "skip boot: strap screen skipped (task %08X, %u steps left)\n", task, counter);
    }
}

// The title intro (title task states 3 and 4, 0x8015CBA8 / 0x8015CD00) skips a part on A, but only in
// set frame windows. From the end of the strap screen until the title menu runs (its handler 0x8015EB30
// sets pRK logo_skip_enable every step), Skip Boot presses A for 4 retraces out of 8, so each press is a
// new one and lands in every window. Only A: the windows read A or START, and A never reaches the menu.
constexpr uint32_t kIntroPressRetraces = 60u * 60u;
std::atomic<bool> g_pressA{false};

void SkipTitleIntro() {
    static bool strapSeen = false, done = false;
    static uint32_t retraces = 0, pressing = 0;
    if (done) return;
    if (++retraces > kIntroPressRetraces) {
        done = true;
        g_pressA.store(false, std::memory_order_relaxed);
        return;
    }
    uint32_t task = 0, head = 0, rk = 0, word = 0;
    if (!strapSeen || pressing == 0) {
        if (!Memory::TryRead32(kStrapTaskPtr, task) || !GuestPointer(task) || !Memory::TryRead32(task, head)) {
            return;
        }
        const uint32_t state = (head >> 16) & 0xFFu;
        if (state != 0u) {
            strapSeen = true;
            return;
        }
        if (!strapSeen) return;  // the strap screen has not started yet
    }
    if (Memory::TryRead32(kPRKAddr, rk) && GuestPointer(rk) && Memory::TryRead32(rk + kLogoSkipWordOffset, word) &&
        (word & 0xFFu) != 0u) {
        done = true;
        g_pressA.store(false, std::memory_order_relaxed);
        RT_LOGF(RT_TAG_OS, "skip boot: title intro skipped (%u retraces of A presses)\n", pressing);
        return;
    }
    ++pressing;
    g_pressA.store((pressing & 7u) < 4u, std::memory_order_relaxed);
}

// Which parts Skip Boot skips: bit 0 the logos (pRK logo_skip_enable), bit 1 the strap screen, bit 2 the
// title intro (A presses). logo_skip_enable is the title's soft-reset path: it jumps to title state 5, past
// state 4 where the menu's objects are made (0x800779AC at frame 0x190), so on a fresh boot the menu takes
// no input; it is left out by default. RE4_SKIP_BOOT_PARTS (env.txt) overrides the parts for testing.
constexpr unsigned kSkipLogos = 1u, kSkipStrap = 2u, kSkipIntro = 4u;

unsigned SkipBootParts() {
    if (!RuntimeConfigFile::SkipBoot()) return 0u;
    if (const char* env = std::getenv("RE4_SKIP_BOOT_PARTS"); env && *env) {
        return static_cast<unsigned>(std::strtoul(env, nullptr, 0)) & (kSkipLogos | kSkipStrap | kSkipIntro);
    }
    return kSkipStrap | kSkipIntro;
}

void ApplySkipBoot() {
    static const unsigned parts = SkipBootParts();
    static bool logged = false;
    if (parts & kSkipStrap) {
        SkipStrapScreen();
    }
    if ((parts & (kSkipIntro | kSkipLogos)) == kSkipIntro) {
        SkipTitleIntro();
    }
    uint32_t rk = 0, word = 0;
    if (!(parts & kSkipLogos) || !Memory::TryRead32(kPRKAddr, rk) || !GuestPointer(rk) ||
        !Memory::TryRead32(rk + kLogoSkipWordOffset, word) || (word & 0xFFu) != 0) {
        return;
    }
    if (Memory::TryWrite32(rk + kLogoSkipWordOffset, (word & ~0xFFu) | 1u) && !logged) {
        logged = true;
        RT_LOGF(RT_TAG_OS, "skip boot: logos skipped (pRK %08X)\n", rk);
    }
}

// Research aid: RE4_MEM_DUMP_AT=<retrace> writes MEM1 (24 MiB from 0x80000000, big-endian words as the
// guest sees them) to mem1_dump.bin in the working directory at that retrace.
void DumpMem1() {
    static const uint32_t at = [] {
        const char* e = std::getenv("RE4_MEM_DUMP_AT");
        return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 0u;
    }();
    static uint32_t retraces = 0;
    if (at == 0u || ++retraces != at) return;
    if (FILE* f = std::fopen("mem1_dump.bin", "wb")) {
        for (uint32_t a = 0x80000000u; a < 0x81800000u; a += 4) {
            uint32_t v = 0;
            Memory::TryRead32(a, v);
            const uint8_t be[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
            std::fwrite(be, 1, 4, f);
        }
        std::fclose(f);
        RT_LOGF(RT_TAG_OS, "mem1 dumped at retrace %u\n", retraces);
    }
}

void ApplyBrightness() {
    uint32_t sys = 0, word = 0;
    if (!Memory::TryRead32(kPSysAddr, sys) || !GuestPointer(sys) ||
        !Memory::TryRead32(sys + kBrightnessWordOffset, word)) {
        return;
    }
    // 0 (the default) leaves the game's own Options > Brightness alone: forcing 0x40 every frame
    // undid it (Beta 13 report). Moving our slider back to 0 restores the default once.
    static bool s_forced = false;
    const auto level = static_cast<uint32_t>(g_brightness.load(std::memory_order_relaxed));
    if (level == kBrightnessDefault) {
        if (!s_forced) return;
        s_forced = false;
    } else {
        s_forced = true;
    }
    if (((word >> 8) & 0xFFu) != level) {
        Memory::TryWrite32(sys + kBrightnessWordOffset, (word & 0xFFFF00FFu) | level << 8);
    }
}

// Reduce Shadows: pG->Disp_flg (+0x58) bit DPF_SHADOW (6, MSB first) makes ShadowTrans (0x80153BA0)
// return at once, so no shadow light is set up: no cast / self shadows and their render-to-texture
// passes. Foot shadows are drawn by the model pass and stay. Cleared once when the option goes off.
constexpr uint32_t kPGAddr = 0x8043D580u;
constexpr uint32_t kDpfShadow = 0x02000000u;
std::atomic<bool> g_reduceShadows{false};

void ApplyReduceShadows() {
    static bool applied = false;
    const bool on = g_reduceShadows.load(std::memory_order_relaxed);
    if (!on && !applied) return;
    uint32_t pg = 0, flags = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || !Memory::TryRead32(pg + 0x58u, flags)) return;
    const uint32_t want = on ? (flags | kDpfShadow) : (flags & ~kDpfShadow);
    if (want != flags) Memory::TryWrite32(pg + 0x58u, want);
    applied = on;
}

bool IsPuzzleRoom(uint16_t room);

// Effects off: every Esp effect (sparks, blood, smoke, fog sheets, muzzle flashes) is skipped where the
// game queues it. EspTrans (0x800C4E50) queues EspTransTbl[m_Id] (0x8032E3C8, 255 guest function
// pointers) for each active effect; while an id is off, its entry points at an empty guest function
// (0x8007E13C, a lone blr) and the game's pointer is kept here, put back once the id is on again.
// Settings: Reduce Effects turns every id off (not in puzzle rooms, whose symbols and switches are
// effects); Disable Fog turns off the fog sheet ids (kFogEspIds).
// RE4_ESP_LOG=1 (research): every 5 s, the active effect ids and their counts.
constexpr uint32_t kEspTransTbl = 0x8032E3C8u;
constexpr uint32_t kEmptyGuestFn = 0x8007E13Cu;
constexpr uint32_t kEspSysPtr = 0x8043DE90u;  // g_pEspSys, r13 - 0x6B90
constexpr int kEspIds = 255;
uint32_t g_espSaved[kEspIds] = {};
bool g_espAnySaved = false;

// Fog and weather effects: 0x04 screen rain / dust sheet, 0x08 scrolling fog sheet, 0x15 the haze, rain,
// snow and dust particles kept in a box around the camera (r100's drifting fog: 60 of them, about 18
// screens of blending a frame), 0x47 full-screen scrolling rain / dust overlay.
bool FogEspId(unsigned id) {
    return id == 0x04 || id == 0x08 || id == 0x15 || id == 0x47;
}

// The laser sight is an additive Esp effect too, but the player aims with it. EspTransTbl is indexed
// by the effect class (cEsp::m_Id, the record's cEspSeqTbl::Id at +1), not by the record number: the
// line is core record 3 (class 0x19, cEsp19), the dot core record 0x50. While the player aims (pPL
// r_no 0/6), Disable Effects keeps both classes and the GX filter (aurora) pauses.
uint32_t CoreEffectRecord(uint16_t id);

int CoreEffectClass(uint16_t record) {
    const uint32_t rec = CoreEffectRecord(record);
    uint32_t w = 0;
    if (rec == 0 || !Memory::TryRead32(rec, w)) return -1;
    return static_cast<int>((w >> 16) & 0xFFu);
}

bool PlayerAimingImpl() {
    uint32_t pl = 0, rno = 0;
    if (!Memory::TryRead32(0x8043DEA0u, pl) || !GuestPointer(pl) || !Memory::TryRead32(pl + 0xFCu, rno)) return false;
    return (rno >> 24) == 0u && ((rno >> 16) & 0xFFu) == 6u;
}

// On the boat (pPL r_no 0/0x0F, pl_R1_Boat) the lake room's own move function runs, harpoon aiming
// included, so r_no 0/6 never shows it. Disable Effects stood down for the whole ride: the harpoon
// laser was gone in the Del Lago fight (tester video, 2026-11-18).
bool PlayerOnBoat() {
    uint32_t pl = 0, rno = 0;
    if (!Memory::TryRead32(0x8043DEA0u, pl) || !GuestPointer(pl) || !Memory::TryRead32(pl + 0xFCu, rno)) return false;
    return (rno >> 24) == 0u && ((rno >> 16) & 0xFFu) == 0x0Fu;
}

void LogActiveEsp() {
    static const bool on = std::getenv("RE4_ESP_LOG") != nullptr;
    static uint32_t s_tick = 0;
    if (!on || ++s_tick % 300 != 0) return;
    uint32_t sys = 0, arr = 0, n = 0;
    if (!Memory::TryRead32(kEspSysPtr, sys) || !GuestPointer(sys) || !Memory::TryRead32(sys + 0xC5E0u, arr) ||
        !GuestPointer(arr) || !Memory::TryRead32(sys + 0xC5E8u, n) || n > 4096) {
        RT_LOGF(RT_TAG_RUNTIME, "esp active: no pool (sys %08X, array %08X, slots %u)\n", sys, arr, n);
        return;
    }
    uint16_t count[256] = {};
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t w = 0;
        if (!Memory::TryRead32(arr + i * 0x150u + 0x10u, w)) break;
        if ((w >> 24) & 1u) ++count[(w >> 16) & 0xFFu];  // m_Be_flg bit 0 (+0x10), m_Id (+0x11)
    }
    char line[1024];
    int len = 0;
    for (int id = 0; id < 256 && len < 1000; ++id) {
        if (count[id]) len += std::snprintf(line + len, sizeof(line) - len, " %02X:%u", id, count[id]);
    }
    RT_LOGF(RT_TAG_RUNTIME, "esp active (%u slots):%s\n", n, len ? line : " none");
}

void ApplyEspOff() {
    LogActiveEsp();
    uint32_t pg = 0, word = 0;
    uint16_t room = 0;
    if (Memory::TryRead32(kPGAddr, pg) && GuestPointer(pg) && Memory::TryRead32(pg + 0x4FACu, word)) {
        room = static_cast<uint16_t>(word >> 16);
    }
    static const bool s_envAll = std::getenv("RE4_EFFECTS_OFF") != nullptr;  // Windows tests
    const bool puzzle = IsPuzzleRoom(room);
    const bool aiming = PlayerAiming();
    const bool boat = PlayerOnBoat();
    static bool s_boatLogged = false;
    if (boat != s_boatLogged) {
        s_boatLogged = boat;
        RT_LOGF(RT_TAG_RUNTIME, "effects: %s the boat, Disable Effects %s\n", boat ? "on" : "off",
                boat ? "held" : "back");
    }
    aurora_set_reduce_effects_paused(puzzle || aiming || boat);
    int laserLine = -1, laserDot = -1;
    if (aiming) {
        laserLine = CoreEffectClass(0x03);
        laserDot = CoreEffectClass(0x50);
        static int s_logged = -2;
        if ((laserLine << 8 | (laserDot & 0xFF)) != s_logged) {
            s_logged = laserLine << 8 | (laserDot & 0xFF);
            RT_LOGF(RT_TAG_RUNTIME, "effects: laser classes line %d, dot %d kept while aiming\n", laserLine, laserDot);
        }
    }
    const bool allOff = (aurora_get_reduce_effects() || s_envAll) && !puzzle && !boat && !MenuScreen() &&
                        !FramedScreen() && room != 0x120;
    static const bool s_envFog = [] {  // Windows tests: RE4_FOG_LEVEL=0/1/2 (RE4_DISABLE_FOG -> 2)
        if (const char* v = std::getenv("RE4_FOG_LEVEL"); v != nullptr && *v != '\0') {
            aurora_set_fog_level(std::clamp(std::atoi(v), 0, 2));
            return true;
        }
        if (const char* v = std::getenv("RE4_DISABLE_FOG"); v != nullptr && v[0] != '0') {
            aurora_set_fog_level(2);
            return true;
        }
        return false;
    }();
    (void)s_envFog;
    // Light (1) and Off (2) both disable the heavy fog/dust Esp sheets and particles (FogEspId).
    // Stand down in puzzle rooms too: r307's lit colour-panel arrows (r307_effDone 0x04..0x13) use
    // Esp class 0x08 (scrolling tiled sprite), so Fog Light/Off hid them while leaving the 0x18 glow
    // frame visible (tester 1.2 report, 2026-11-26). Kill switch: RE4_FOG_PUZZLE_GUARD=0 restores the
    // old cull for A/B checks.
    static const bool s_fogPuzzleGuard = [] {
        const char* v = std::getenv("RE4_FOG_PUZZLE_GUARD");
        return v == nullptr || v[0] != '0';
    }();
    const bool fogOff = aurora_get_fog_level() >= 1 && !(s_fogPuzzleGuard && puzzle);
    if (!allOff && !fogOff && !g_espAnySaved) return;
    bool anySaved = false;
    for (int id = 0; id < kEspIds; ++id) {
        const uint32_t slot = kEspTransTbl + 4u * static_cast<uint32_t>(id);
        uint32_t fn = 0;
        if (!Memory::TryRead32(slot, fn)) return;
        const bool off = (allOff && id != laserLine && id != laserDot) ||
                         (fogOff && FogEspId(static_cast<unsigned>(id)));
        if (off && fn != kEmptyGuestFn && fn != 0) {
            g_espSaved[id] = fn;
            Memory::TryWrite32(slot, kEmptyGuestFn);
        } else if (!off && g_espSaved[id] != 0) {
            if (fn == kEmptyGuestFn) Memory::TryWrite32(slot, g_espSaved[id]);
            g_espSaved[id] = 0;
        }
        anySaved |= g_espSaved[id] != 0;
    }
    g_espAnySaved = anySaved;
}

// Draw Distance: RE4 culls every model and effect against the view frustum (AddOtWorldPosRadius and
// the others), whose far plane cLightMgr::setFog (0x80112034, LightMgr 0x8033232C) sets every frame to
// Fog.End (+0x30) * (1 - far_play_ratio (+0x64)) + 1 in rooms with fog (Fog.Type +0x28 != 0). The
// ratio is scaled here so (1 - ratio) shrinks by the setting: the far models are dropped before they
// are drawn, and the GX fog and the projection stay as they were. VIEW::setFarPlane (0x8016B498) is
// inlined by the translator, so it cannot be overridden, and View._zfar itself is rewritten each
// frame before the frustum is built. A ratio that is still the one written here is left alone, so
// the scale never compounds. RE4_DRAW_DISTANCE=<scale> (Windows tests), RE4_LOG_FAR=1 logs it.
float FloatOf(uint32_t bits);
uint32_t BitsOf(float f);
constexpr uint32_t kLightMgr = 0x8033232Cu;
constexpr uint32_t kViewZFar = 0x803528B8u + 0x10u;
std::atomic<uint32_t> g_drawDistanceBits{0x3F800000u};  // 1.0f

void ApplyDrawDistance() {
    static uint32_t s_written = 0, s_game = 0;
    static const bool s_env = [] {
        if (const char* e = std::getenv("RE4_DRAW_DISTANCE")) {
            g_drawDistanceBits.store(BitsOf(std::clamp(std::strtof(e, nullptr), 0.1f, 1.0f)));
        }
        return true;
    }();
    (void)s_env;
    const float scale = FloatOf(g_drawDistanceBits.load(std::memory_order_relaxed));
    uint32_t bits = 0;
    if (!Memory::TryRead32(kLightMgr + 0x64u, bits)) return;
    if (bits != s_written || s_written == 0) s_game = bits;  // the game's own ratio (a new room)
    const float game = FloatOf(s_game);
    const float want = scale >= 1.0f ? game : 1.0f - (1.0f - game) * scale;
    static const bool s_log = std::getenv("RE4_LOG_FAR") != nullptr;
    static uint32_t s_logTick = 0;
    if (s_log && ++s_logTick % 300 == 0) {
        uint32_t zfar = 0, end = 0;
        Memory::TryRead32(kViewZFar, zfar);
        Memory::TryRead32(kLightMgr + 0x30u, end);
        RT_LOGF(RT_TAG_RUNTIME, "far plane %.0f: fog end %.0f, ratio game %.3f used %.3f\n", FloatOf(zfar),
                FloatOf(end), game, want);
    }
    if (scale >= 1.0f) {
        if (s_written != 0 && bits == s_written) Memory::TryWrite32(kLightMgr + 0x64u, s_game);
        s_written = 0;
        return;
    }
    s_written = BitsOf(want);
    if (s_written == 0) s_written = 1;  // keep 0 free as "nothing written"
    Memory::TryWrite32(kLightMgr + 0x64u, s_written);
}

// Fill Screen without bars. RE4 draws its 3D into rows 56-392 of the 448-line frame (a letterbox
// viewport; the cinema-scope quads and a scissor cover the rest). The Wii build has its own mode for
// this: with *pSys word 0 bit 1 set, the display copy (0x80116DF8) takes only those 336 rows and
// scales them to the full height, so the bars never reach the screen. On everywhere but the framed
// screens (FramedScreen: logos, title, save screen), which show at 16:9 and keep their full frame.
// Cleared once when the bars return. A free-gameplay-only test (Beta 2-4) never let it on in play.
constexpr uint32_t kPSysCropBars = 0x40000000u;
std::atomic<bool> g_removeBars{false};
std::atomic<bool> g_cropActive{false};  // the crop is on this frame

// Status_flg (+0x501C) bit, MSB first.
bool StatusBit(uint32_t pg, int bit) {
    uint32_t w = 0;
    return Memory::TryRead32(pg + 0x501Cu + 4u * (bit >> 5), w) && (w & (0x80000000u >> (bit & 31)));
}

// The sub screen (inventory, map, files: SUB_SCRN 13), card access (STA_CARD_ACCESS 14), the
// merchant (its shop is a sub screen too) and the typewriter's save screen (System_flg SYS_TYPEWRITER 19). Screen
// filters stay on in them (FilterTrans): the merchant's selection glow is one.
std::atomic<bool> g_menuScreen{false};
std::atomic<bool> g_rifleHold{false};
std::atomic<bool> g_framedScreen{true};
std::atomic<bool> g_framedBars{true};
std::atomic<bool> g_cropOff{true};
std::atomic<bool> g_cropOffLegacy{true}; // 16:9's crop rule from before Real Widescreen (framed && !mainMenu)
std::atomic<bool> g_wideFrame{false};    // Real Widescreen: this frame builds a widened 3D projection
std::atomic<bool> g_rwActive{false};     // Real Widescreen on (Fill, wider than 16:9): the hooks below may act
std::atomic<int64_t> g_titleMainAt{0};  // steady_clock ticks of the last titleMain step
std::atomic<uint16_t> g_room{0};        // the room in free play, 0 elsewhere

constexpr uint32_t kCameraProjOffsetEarly = 0xD8u;

float ReadFloatAt(uint32_t addr, float fallback) {
    uint32_t bits = 0;
    if (!Memory::TryRead32(addr, bits)) return fallback;
    float f = fallback;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

uint32_t FloatToBits(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

// Perspective aspect currently held by pG->Camera.ProjMat (adapted from CubeEvil4 picture.cpp):
// returns 4/3 unless ProjMat is a widened perspective projection.
float CameraProjAspect() {
    constexpr float k43 = 4.0f / 3.0f;
    uint32_t pg = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg)) return k43;
    const float m00 = ReadFloatAt(pg + kCameraProjOffsetEarly, 0.0f);
    const float m11 = ReadFloatAt(pg + kCameraProjOffsetEarly + 20u, 0.0f);
    const float m32 = ReadFloatAt(pg + kCameraProjOffsetEarly + 56u, 0.0f);
    if (m32 != -1.0f || !(m00 > 0.0f) || !(m11 > 0.0f)) return k43;
    const float a = m11 / m00;
    return a > 1.3334f && a <= 4.0f ? a : k43;
}

// Target perspective aspect for the current frame: DisplaySettings::RealWidescreenAspect() while
// Real Widescreen is active on this frame, else 4/3.
float WideAspectForCamera() {
    constexpr float k43 = 4.0f / 3.0f;
    if (!g_wideFrame.load(std::memory_order_relaxed)) return k43;
    return DisplaySettings::RealWidescreenAspect();
}

// Real Widescreen is on this frame. With it off, the hooks leave the game's own projections alone.
bool RealWideActive() {
    return g_rwActive.load(std::memory_order_relaxed);
}

bool LogOrthoEnabled() {
    static const bool s_log = [] {
        const char* e = std::getenv("RE4_LOG_ORTHO");
        return e != nullptr && e[0] == '1';
    }();
    return s_log;
}

void UpdateMenuScreen() {
    uint32_t pg = 0;
    uint32_t sys = 0, room = 0;
    const bool game = Memory::TryRead32(kPGAddr, pg) && GuestPointer(pg);
    // Separate Ways (Stage 5, rooms 0x5xx) keeps SYS_TYPEWRITER (System_flg 19) on for the whole mode
    // (Windows dump 2026-11-14: 0x1844 from the chapter card through play; Leon's New Game 0x100804),
    // so there it says nothing about the typewriter: the mode stayed framed and counted as a menu.
    const bool roomRead = game && Memory::TryRead32(pg + 0x4FACu, room);
    const bool separateWays = roomRead && (room >> 24) == 5u;
    const bool typewriter = game && Memory::TryRead32(pg + 0x54u, sys) && (sys & (0x80000000u >> 19)) && !separateWays;
    // Not INTO_SHOP (77): the shop sets it at the merchant's greeting and leaves it on after the shop
    // closes (ss_shop / stage.cpp), so 60 FPS Full stayed held at 30 for the rest of the room (Infinix
    // X6871, 2026-11-19). The shop itself runs as a sub screen (SubScreenExec sets SUB_SCRN 13).
    const bool menu = game && (StatusBit(pg, 13) || StatusBit(pg, 14) || typewriter);
    g_menuScreen.store(menu, std::memory_order_relaxed);
    // Framed (FramedScreen): no pG or no room yet (boot, logos), TITLE (Status_flg 80), or the
    // typewriter.
    // TITLE counts only outside free play (pG->Rno0 == 3, the byte at +0x20): Separate Ways (a Wii
    // addition, no GC code) showed framed with its bars in play (Beta 8 report, moto g57), the title's
    // flag still set there as far as can be told.
    uint32_t rno = 0;
    const bool play = game && Memory::TryRead32(pg + 0x20u, rno) && (rno >> 24) == 3u;
    const bool title = game && StatusBit(pg, 80) && !play;
    bool framed = !roomRead || (room >> 16) == 0 || title || typewriter;
    // A load from the title's Load screen starts play (Rno0 3) while the Load screen still fades out:
    // going full there cropped and stretched the fading menu to the whole screen (phone recording,
    // Beta 13). The title's framing is kept until play starts (Rno0 3, the room set up in the black after
    // the fade), at most 5 s: a fixed 0.7 s was too short on a phone at 17 fps (Redmi, Beta 13).
    const auto now = std::chrono::steady_clock::now();
    static bool s_titleFramed = false;
    static std::chrono::steady_clock::time_point s_titleHold{};
    if (title) {
        s_titleFramed = true;
    } else if (!framed && s_titleFramed) {
        s_titleFramed = false;
        s_titleHold = now + std::chrono::seconds(5);
    }
    if (!framed && !play && now < s_titleHold) framed = true;
    if (play) s_titleHold = {};
    g_framedScreen.store(framed, std::memory_order_relaxed);
    g_room.store(play && roomRead && !framed ? static_cast<uint16_t>(room >> 16) : 0, std::memory_order_relaxed);
    // Fill: the title main menu, its New Game flow (difficulty, fade-out, costume select), Options,
    // Extras, Load and Typewriter Save screens all draw inside the letterbox band (rows 56-392 of 448),
    // so Fill crops and fills them all seamlessly without shrinking after New Game or snapping mid-fade
    // on Load. Only boot logos / pre-title intro stay 16:9 uncropped, and pre-rendered Sofdec movies
    // (STA_MOVIE_ON 3, STA_MOVIE2_ON 5) stay pillarboxed at 16:9 (cropped to rows 56-392 so they keep
    // their true 16:9 aspect without double letterboxing). Kill switch: RE4_FILL_MENUS=0 restores the
    // old titleMain-only Fill framing.
    static const bool s_fillMenus = [] {
        const char* e = std::getenv("RE4_FILL_MENUS");
        return !(e != nullptr && e[0] == '0');
    }();
    static bool s_titleMenuSeen = false;
    if (!roomRead || (room >> 16) == 0) {
        s_titleMenuSeen = false;
    } else if (g_titleMainAt.load(std::memory_order_relaxed) != 0) {
        s_titleMenuSeen = true;
    }
    const auto sinceMain = now.time_since_epoch().count() - g_titleMainAt.load(std::memory_order_relaxed);
    const bool mainMenu = title && !typewriter &&
                          sinceMain < std::chrono::steady_clock::duration(std::chrono::milliseconds(250)).count();
    const bool movie = game && (StatusBit(pg, 3) || StatusBit(pg, 5));
    const bool preMenu = !roomRead || (room >> 16) == 0 || (!play && !s_titleMenuSeen);
    const bool pause = game && Memory::TryRead32(pg + 0x20u, rno) && (rno >> 24) == 6u;
    const bool subScreen = game && StatusBit(pg, 13);
    // Status_flg bit 116 is held by CardMainTask (0x8002278C) for the whole Load/Save typewriter screen.
    const bool cardAccess = game && (StatusBit(pg, 14) || StatusBit(pg, 116) || typewriter);
    const bool firstPerson = game && (StatusBit(pg, 16) || StatusBit(pg, 21) || StatusBit(pg, 25) || RifleAimed());
    const float rwAspect = g_removeBars.load(std::memory_order_relaxed) ? DisplaySettings::RealWidescreenAspect() : (4.0f / 3.0f);
    const bool rwActive = rwAspect > 1.3334f;
    // With Real Widescreen on (Fill + >16:9), 3D world scenes (free play, realtime cutscenes,
    // Separate Ways, title / New Game) widen Hor+. Fixed 16:9 artwork and masks (sub screens,
    // Load/Save typewriter, Pause, rifle scope, binoculars, movies, boot logos) keep 4:3 projection
    // and present in the cropped 16:9 box so nothing stretches or leaks off-screen panels (after
    // CubeEvil4's Native format, port/whole/runtime/picture.cpp).
    const bool wideFrame =
        rwActive && game && !preMenu && !movie && !subScreen && !cardAccess && !pause && !firstPerson;
    g_wideFrame.store(wideFrame, std::memory_order_relaxed);
    g_rwActive.store(rwActive, std::memory_order_relaxed);
    // s_wideUsed: ProjMat was widened by us, so a wide one is ours to put back to 4/3. A projection the
    // game itself made wider is left as it is (Real Widescreen off never touches it).
    static bool s_wideUsed = false;
    if (wideFrame) s_wideUsed = true;
    if (game) {
        const float curProjAspect = CameraProjAspect();
        if (!wideFrame && curProjAspect <= 1.3334f) s_wideUsed = false;
        if (!wideFrame && curProjAspect > 1.3334f && s_wideUsed) {
            const float m11 = ReadFloatAt(pg + kCameraProjOffsetEarly + 20u, 0.0f);
            if (m11 > 0.0f) {
                Memory::TryWrite32(pg + kCameraProjOffsetEarly, FloatToBits(m11 / (4.0f / 3.0f)));
            }
        } else if (wideFrame && std::fabs(curProjAspect - rwAspect) > 1e-3f) {
            // Screens that build ProjMat once at init (e.g. title camera 0x8015CA34 before titleMain
            // ran) keep 4/3 until we widen m[0][0] directly to match rwAspect.
            const float m11 = ReadFloatAt(pg + kCameraProjOffsetEarly + 20u, 0.0f);
            const float m32 = ReadFloatAt(pg + kCameraProjOffsetEarly + 56u, 0.0f);
            if (m32 == -1.0f && m11 > 0.0f) {
                Memory::TryWrite32(pg + kCameraProjOffsetEarly, FloatToBits(m11 / rwAspect));
            }
        }
    }
    const bool framedBars = s_fillMenus
                                // Load/Save fill like Real Widescreen off (a 16:9 box there looked shrunk).
                                ? (preMenu || movie || (rwActive && !wideFrame && !cardAccess))
                                : (framed && !mainMenu);
    const bool cropOff = s_fillMenus ? (preMenu && !movie) : framedBars;
    g_framedBars.store(framedBars, std::memory_order_relaxed);
    g_cropOff.store(cropOff, std::memory_order_relaxed);
    g_cropOffLegacy.store(framed && !mainMenu, std::memory_order_relaxed);
    static int s_mainMenu = -1;
    if (static_cast<int>(mainMenu) != s_mainMenu) {
        s_mainMenu = mainMenu;
        RT_LOGF(RT_TAG_RUNTIME, "screen: title main menu %s\n", mainMenu ? "up (filled)" : "gone");
    }
    static int s_barsState = -1;
    const int barsState = (framedBars ? 2 : 0) | (cropOff ? 1 : 0) | (movie ? 4 : 0) | (wideFrame ? 8 : 0);
    if (barsState != s_barsState) {
        s_barsState = barsState;
        RT_LOGF(RT_TAG_RUNTIME,
                "screen: fill bars=%d cropOff=%d wide=%d (aspect=%.4f preMenu=%d movie=%d title=%d sub=%d card=%d fp=%d)\n",
                framedBars ? 1 : 0, cropOff ? 1 : 0, wideFrame ? 1 : 0, wideFrame ? rwAspect : (4.0f / 3.0f),
                preMenu ? 1 : 0, movie ? 1 : 0, title ? 1 : 0, subScreen ? 1 : 0, cardAccess ? 1 : 0,
                firstPerson ? 1 : 0);
    }
    // 60 FPS Lite warps a 3D scene; menus and the title / Load screen get the full interpolation.
    // Also the 3 s after them: a loaded room fades in while it streams, and Lite's half-way redraws
    // of Ashley and Leon stacked into copies there (Windows recording, 60 FPS off was clean).
    static std::chrono::steady_clock::time_point s_liteFree{};
    if (menu || framed) {
      s_liteFree = now + std::chrono::seconds(3);
    }
    // Rifle scope and binoculars (1.0 report: the frame rate drops as soon as the scope is up). Their
    // vignette is filter0a (GC filter0a.cpp): an EFB copy blurred back over the frame, then nFeedLp
    // (2) feedback rounds, each one more EFB copy and a full-screen quad, then the masked blend. Every
    // copy ends a render pass, so a tile-based phone GPU loads and stores the whole EFB at the render
    // scale again per round. On Android the rounds are 0: the masked blur stays, a little less soft.
    // nFeedLp is r13 - 30036 (Filter0aDrawBuffer 0x80103E20's loop at 0x801040A4); it is written only
    // while it holds the game's 2 or our value. RE4_SCOPE_BLUR_LOOPS=0..2 chooses (Windows keeps 2).
    {
        constexpr uint32_t kFilter0aFeedLoopsAddr = 0x8043D4CCu;
        static const uint32_t s_loops = [] {
            if (const char* v = std::getenv("RE4_SCOPE_BLUR_LOOPS"); v != nullptr && *v >= '0' && *v <= '2') {
                return static_cast<uint32_t>(*v - '0');
            }
#if defined(__ANDROID__)
            return 0u;
#else
            return 2u;
#endif
        }();
        uint32_t loops = 0;
        if (s_loops != 2u && Memory::TryRead32(kFilter0aFeedLoopsAddr, loops) && loops == 2u) {
            Memory::TryWrite32(kFilter0aFeedLoopsAddr, s_loops);
            static bool s_logged = false;
            if (!s_logged) {
                s_logged = true;
                RT_LOGF(RT_TAG_RUNTIME, "scope blur: %u feedback rounds (game 2)\n", s_loops);
            }
        }
    }
    // Adaptive 60 FPS (DisplaySettings): a steady 30 while this phone cannot hold 60 here.
    const bool sixtyHeld = DisplaySettings::SixtyHeldForPerformance();
    aurora_set_frame_gen_lite_held(menu || framed || now < s_liteFree || sixtyHeld);
    // With OT owner tags + CPU-skinned vertex blending (RE4_RIFLE_60FPS=1 default), weapon 9
    // (bolt-action rifle) no longer doubles Leon's hand/rifle during bolt & reload; keep the 30 FPS
    // hold only for the infrared thermal scope (STA_THERMO_GRAPH 37). RE4_RIFLE_60FPS=0 restores
    // the old weapon-9 hold.
    static const bool s_rifle60 = [] {
        const char* v = std::getenv("RE4_RIFLE_60FPS");
        return v == nullptr || v[0] != '0';
    }();
    uint32_t wepWord = 0;
    const bool wep9Hold = !s_rifle60 && Memory::TryRead32(pg + 0x4FC0u, wepWord) && (wepWord >> 24) == 0x09u;
    const bool rifleHold = game && (wep9Hold || StatusBit(pg, 37));
    g_rifleHold.store(rifleHold, std::memory_order_relaxed);
    static int s_rifleHold = -1;
    if (static_cast<int>(rifleHold) != s_rifleHold) {
        s_rifleHold = rifleHold;
        RT_LOGF(RT_TAG_RUNTIME, "60 fps: %s\n", rifleHold ? "held at 30 (rifle / infrared scope)" : "rifle hold off");
    }
    aurora_set_frame_interpolation_held(menu || sixtyHeld || rifleHold);
    // Fill Screen reports (Separate Ways kept its bars): why a screen counts as framed, once a change.
    static int s_framed = -1;
    if (static_cast<int>(framed) != s_framed) {
        s_framed = framed;
        RT_LOGF(RT_TAG_RUNTIME, "screen: %s (room %X, title flag %d, play %d, typewriter %d, System_flg %08X)\n",
                framed ? "framed" : "full", roomRead ? room >> 16 : 0u, game && StatusBit(pg, 80) ? 1 : 0,
                play ? 1 : 0, typewriter ? 1 : 0, sys);
    }
}

void ApplyBars() {
    static bool applied = false;
    // 16:9 crops the bars too (Android aspect 1) and keeps its own rule: the Fill fixes (New Game,
    // Load/Save) are Fill's only.
    const bool fill = DisplaySettings::CurrentAspect() == DisplaySettings::kAspectFill;
    const bool cropOff = fill ? g_cropOff.load(std::memory_order_relaxed) : g_cropOffLegacy.load(std::memory_order_relaxed);
    const bool remove = g_removeBars.load(std::memory_order_relaxed) && !cropOff;
    if (!remove && !applied) {
        g_cropActive.store(false, std::memory_order_relaxed);
        return;
    }
    uint32_t sys = 0, word = 0;
    if (!Memory::TryRead32(kPSysAddr, sys) || !GuestPointer(sys) || !Memory::TryRead32(sys, word)) return;
    const uint32_t want = remove ? (word | kPSysCropBars) : (word & ~kPSysCropBars);
    if (want != word) Memory::TryWrite32(sys, want);
    applied = remove;
    g_cropActive.store(remove, std::memory_order_relaxed);
}

// RE4 loads room by room, so new models and effects (and the pipelines they need) arrive at each
// door, not once a stage. For the first seconds of a room, while it fades in from the load, new
// pipelines compile on every core instead of the play-time two. The game is not held for them: Beta 3
// waited here (up to 4 s a room), inside the VI retrace, and the frame pacing catching up after it
// dropped frames badly in play.
// Reduce Effects drops additive draws, and puzzles, switches and laser traps are often made of them:
// the church's symbol dial (1-08) lights each symbol with an Esp glow (Beta 4 report). Every room with
// a puzzle, terminal or laser in the GC room code draws all effects instead.
bool IsPuzzleRoom(uint16_t room) {
    static constexpr uint16_t kRooms[] = {
        0x105, 0x108, 0x118, 0x10F, 0x117, 0x11C,                // village: church dial, eye, light, gate
        0x201, 0x209, 0x20C, 0x20D, 0x20E, 0x211, 0x212, 0x217,  // castle: gems, panels, crests, statue
        0x21D, 0x225,                                            // castle: laser seal, crank
        0x300, 0x307, 0x30B, 0x311, 0x318, 0x327,                // island: lasers, pieces, crane, lamps
        0x40D,                                                   // terminal
    };
    for (const uint16_t r : kRooms) {
        if (r == room) return true;
    }
    return false;
}

void RoomShaderWarmup() {
    constexpr uint32_t kWindowRetraces = 120;  // ~2 s from the room change
    static uint16_t s_room = 0;
    static uint32_t s_left = 0;
    uint32_t pg = 0, word = 0;
    if (DetClock::Enabled() || !Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) ||
        !Memory::TryRead32(pg + 0x4FACu, word)) {
        return;
    }
    const auto room = static_cast<uint16_t>(word >> 16);
    if (room != s_room) {
        s_room = room;
        if (room != 0) {
            s_left = kWindowRetraces;
            aurora_set_pipeline_loading_boost(true);
        }
    }
    if (s_left != 0 && --s_left == 0) {
        aurora_set_pipeline_loading_boost(false);
    }
}

// Laser Color. The laser sight's line (EspDrawLaserLine, effect 3) and dot (drawPoint, effect 0x50)
// of the core effect file (owner 0) take their colour from record 0's Col_start RGBA (+0x9C of the
// 0x12C-byte record), the bytes the GameCube Gecko codes changed. EspGetEstAddr (0x800978E8) is
// followed here without calling it: the effect system (SDA 0x8043DE90) holds per owner (0xC apart) the
// file at +0x6800, its id table at +0x6804 (u32 count, then 8-byte rows with the u16 id at +4) and 0xD6
// at +0x6808 while the owner is not loaded; an id's block is file + file[1 + row], records from +0x30.
constexpr uint32_t kEffectSystemPtr = 0x8043DE90u;
struct LaserPreset {
    const char* name;
    uint32_t line, dot;  // 0xRRGGBB00; 0 = the game's own
};
constexpr LaserPreset kLaserPresets[] = {
    {"red", 0u, 0u},
    {"blue", 0x0000D800u, 0x321EFA00u},
    {"yellow", 0xA8A80000u, 0xFAFA3200u},
    {"green", 0x00A80000u, 0x1EFA3200u},
};
std::atomic<int> g_laserColor{0};

uint32_t CoreEffectRecord(uint16_t id) {
    uint32_t sys = 0, unloaded = 0, table = 0, count = 0, file = 0;
    if (!Memory::TryRead32(kEffectSystemPtr, sys) || !GuestPointer(sys) ||
        !Memory::TryRead32(sys + 0x6808u, unloaded) || unloaded == 0xD6u ||
        !Memory::TryRead32(sys + 0x6804u, table) || !GuestPointer(table) || !Memory::TryRead32(table, count) ||
        count > 0x400u || !Memory::TryRead32(sys + 0x6800u, file) || !GuestPointer(file)) {
        return 0;
    }
    for (uint32_t row = 0; row < count; ++row) {
        uint32_t idWord = 0, offset = 0, num = 0;
        if (!Memory::TryRead32(table + 4u + 8u * row, idWord)) return 0;
        if ((idWord >> 16) != id) continue;
        if (!Memory::TryRead32(file + 4u + 4u * row, offset)) return 0;
        const uint32_t head = file + offset;
        if (!GuestPointer(head) || !Memory::TryRead32(head, num) || (num >> 16) == 0) return 0;
        return head + 0x30u;
    }
    return 0;
}

// Keeps one record's colour at `rgb` (0: the colour the file came with). A record whose bytes are not
// the ones written last (first look, or the file loaded again) gives a new original.
struct LaserRecord {
    uint32_t addr = 0, original = 0, written = 0;
};
bool KeepLaserRecord(LaserRecord& r, uint16_t id, uint32_t rgb) {
    const uint32_t rec = CoreEffectRecord(id);
    uint32_t now = 0;
    if (rec == 0 || !Memory::TryRead32(rec + 0x9Cu, now)) {
        r = {};
        return false;
    }
    if (rec != r.addr || now != r.written) {
        r.addr = rec;
        r.original = now;
    }
    const uint32_t want = rgb == 0u ? r.original : (rgb & 0xFFFFFF00u) | (now & 0xFFu);
    if (want != now) Memory::TryWrite32(rec + 0x9Cu, want);
    r.written = want;
    return true;
}

void ApplyLaserColor() {
    static uint32_t s_tick = 0;
    if (++s_tick % 30u != 1u) return;
    static LaserRecord s_line, s_dot;
    static int s_logged = -1;
    const int preset = std::clamp(g_laserColor.load(std::memory_order_relaxed), 0, 3);
    const LaserPreset& p = kLaserPresets[preset];
    const bool line = KeepLaserRecord(s_line, 3, p.line);
    const bool dot = KeepLaserRecord(s_dot, 0x50, p.dot);
    if (line && dot && preset != s_logged) {
        s_logged = preset;
        RT_LOGF(RT_TAG_RUNTIME, "laser color: %s (line %08X, dot %08X; the game's %08X, %08X)\n", p.name,
                s_line.written, s_dot.written, s_line.original, s_dot.original);
    }
}

// Camera Distance (Settings > Display > Camera Distance: Default / 1x / 2x / 3x = 1 / 1.5 / 2 / 3).
// Default mode (adapted from CubeEvil4 port/whole/patches/0171-far-camera.patch, GPL-3.0): in
// CameraQuasiFPS::hitCheck (0x8008AB6C, called from CameraQuasiFPS::move 0x8008B9E4), pushes the
// shoulder eye (ofs->m_campos[0]) back along its line from the close point (ofs->m_campos[1]) in
// free play (both walking/standing m_site >= 2 and aiming m_site < 2, excluding rifle scope and
// binoculars), at normal game FOV, so the game's own wall/ceiling collision runs on the pushed-back
// eye while enemies behind Leon (EmHitCheck 0x8007FC04) do not pump the camera forward.
// Legacy mode (RE4_CAMERA_DISTANCE_FOV=1, A/B comparison): widens CameraMove's C_MTXPerspective Fovy
// (0x8008C620) and raises C_MTXLookAt's eye (0x8008C644) instead.
std::atomic<float> g_cameraDistance{1.0f};
constexpr uint32_t kCameraMoveProjectionReturn = 0x8008C624u;
// CameraMove's C_MTXLookAt (0x80182214) call at 0x8008C644, v_mat from Campos / Up / Target.
constexpr uint32_t kCameraMoveLookAtReturn = 0x8008C648u;
// The factor CameraFovy widened this frame's view by (1 = not widened): only > 1 in legacy FOV mode.
float g_cameraWidened = 1.0f;
constexpr uint32_t kCameraFovyOffset = 0x134u;
constexpr uint32_t kCameraProjOffset = 0xD8u;

bool CameraDistanceFovMode() {
    static const bool s_fovMode = [] {
        const char* e = std::getenv("RE4_CAMERA_DISTANCE_FOV");
        return e != nullptr && e[0] == '1';
    }();
    return s_fovMode;
}

float FloatOf(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}
uint32_t BitsOf(float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

bool ReadVec3(uint32_t addr, float v[3]) {
    uint32_t w0 = 0, w1 = 0, w2 = 0;
    if (!Memory::TryRead32(addr, w0) || !Memory::TryRead32(addr + 4u, w1) || !Memory::TryRead32(addr + 8u, w2)) {
        return false;
    }
    v[0] = FloatOf(w0);
    v[1] = FloatOf(w1);
    v[2] = FloatOf(w2);
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool WriteVec3(uint32_t addr, const float v[3]) {
    return Memory::TryWrite32(addr, BitsOf(v[0])) && Memory::TryWrite32(addr + 4u, BitsOf(v[1])) &&
           Memory::TryWrite32(addr + 8u, BitsOf(v[2]));
}

// Returns 0 in free play, or the first reason it is not (-1 if Rno0 != 3, -5 Separate Ways when
// excludeSeparateWays is true, or the active Status_flg bit / 16 for RifleAimed).
int CameraDistanceFreePlayWhy(uint32_t pg, uint32_t& rnoOut, bool excludeSeparateWays) {
    // Movie (3, 5), sub screen (13), first-person view (STA_LOOK_THROUGH 16: the rifle scope and the
    // binoculars), event (19), binoculars (21), scope camera (25), event system (76), title (80); not the
    // cinema scope (7), which the Wii build keeps on in all of free play (its letterbox).
    static constexpr int kNotPlay[] = {3, 5, 13, 16, 19, 21, 25, 76, 80};
    rnoOut = 0;
    int why = Memory::TryRead32(pg + 0x20u, rnoOut) && (rnoOut >> 24) == 3u ? 0 : -1;
    uint32_t roomWord = 0;
    if (excludeSeparateWays && why == 0 && Memory::TryRead32(pg + 0x4FACu, roomWord) && (roomWord >> 24) == 5u) {
        why = -5;
    }
    for (int bit : kNotPlay) {
        if (why == 0 && StatusBit(pg, bit)) why = bit;
    }
    // A rifle aimed counts as the scope (logged as bit 16) before and after the game's own flag.
    if (why == 0 && RifleAimed()) why = 16;
    return why;
}

float CameraFovy(uint32_t proj, float fov) {
    if (!CameraDistanceFovMode()) {
        g_cameraWidened = 1.0f;
        return fov;
    }
    static uint32_t s_written = 0, s_original = 0;
    uint32_t pg = 0, rno = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || proj != pg + kCameraProjOffset) {
        return fov;
    }
    // A Fovy this hook wrote and nobody replaced: the game's is the one it came from.
    if (s_written != 0u && BitsOf(fov) == s_written) fov = FloatOf(s_original);
    const float k = g_cameraDistance.load(std::memory_order_relaxed);
    // Separate Ways (stage 5): its scenes overload the GPU once the view widens (Redmi DEVICE_LOST in
    // room 500 with FOV widening), so legacy FOV mode keeps the game's view there (-5).
    const int why = CameraDistanceFreePlayWhy(pg, rno, true);
    const bool play = why == 0;
    static int s_why = -2;
    if (k > 1.0f && why != s_why) {
        s_why = why;
        RT_LOGF(RT_TAG_RUNTIME, "camera distance: %s (fov %.1f, Rno0 %u, Status_flg bit %d)\n",
                play ? "on" : "off", fov, rno >> 24, why);
    }
    float out = fov;
    if (k > 1.0f && play && fov > 1.0f && fov < 170.0f) {
        constexpr float kDegToRad = 0.01745329252f;
        out = std::min(2.0f * std::atan(std::tan(fov * 0.5f * kDegToRad) * k) / kDegToRad, 120.0f);
        static float s_loggedK = 0.0f;
        if (k != s_loggedK) {
            s_loggedK = k;
            RT_LOGF(RT_TAG_RUNTIME, "camera distance: %.2fx widens the view %.1f -> %.1f degrees\n", k, fov, out);
        }
    }
    g_cameraWidened = out != fov ? k : 1.0f;
    if (out != fov) {
        Memory::TryWrite32(pg + kCameraFovyOffset, BitsOf(out));
        s_written = BitsOf(out);
        s_original = BitsOf(fov);
    } else {
        if (s_written != 0u) Memory::TryWrite32(pg + kCameraFovyOffset, BitsOf(fov));
        s_written = 0;
    }
    return out;
}

// Camera Distance (eye-back) state for CameraQuasiFPS::hitCheck (0x8008AB6C), adapted from
// CubeEvil4 port/whole/patches/0171-far-camera.patch (GPL-3.0).
// Wii CameraQuasiFPS offsets: m_init_flag +0x1B6 (GC +0x1B2), m_site +0x200 (GC +0x1FC).
// QFPS_OFFSET: m_campos[0] +0x00 (eye), m_campos[1] +0x0C (close point), m_fovy +0x28.
// CAMERA_POINT: Campos +0x00 (collision-resolved eye in player-local space).
struct FarCameraState {
    float ratio = 1.0f;
    float wallFrac = -1.0f;  // 0..1 wall-clearance fraction of pushedDist (1 = no wall hit)
    float close[3]{};
    float rawDist = 0.0f;
    float pushedDist = 0.0f;
    bool validClose = false;
    bool init = false;
    bool active = false;
    bool inHitCheck = false;
    uint8_t site = 0;
    float k = 1.0f;
};
FarCameraState g_farCam;

bool FarCameraSkipEnemyHit() {
    return g_farCam.inHitCheck && g_farCam.active;
}

void FarCameraBeforeHitCheck(uint32_t qfps, uint32_t ofs) {
    constexpr float kEase = 0.2f;
    g_farCam.validClose = false;
    g_farCam.active = false;
    g_farCam.rawDist = 0.0f;
    g_farCam.pushedDist = 0.0f;
    g_farCam.init = false;
    g_farCam.site = 0;
    g_farCam.k = g_cameraDistance.load(std::memory_order_relaxed);
    if (CameraDistanceFovMode()) {
        g_farCam.ratio = 1.0f;
        g_farCam.wallFrac = -1.0f;
        return;
    }
    uint32_t pg = 0, rno = 0, initWord = 0, siteWord = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || !GuestPointer(qfps) ||
        !Memory::TryRead32(qfps + 0x1B4u, initWord) || !Memory::TryRead32(qfps + 0x200u, siteWord)) {
        return;
    }
    const bool init = ((initWord >> 8) & 0xFFu) != 0u;
    const uint8_t site = static_cast<uint8_t>((siteWord >> 24) & 0xFFu);
    // Separate Ways stays at the game's camera (rule since 1.0: its rooms are too heavy for a wider view).
    const int why = CameraDistanceFreePlayWhy(pg, rno, true);
    const bool play = why == 0;
    const float k = g_farCam.k;
    // Keep the chosen distance across both transit (m_site 2/3) and ready/aim (m_site 0/1) tables;
    // rifle scope, binoculars, cutscenes, sub-screens and Separate Ways are excluded via `why`.
    const float want = (k > 1.0f && play) ? k : 1.0f;

    g_farCam.init = init;
    g_farCam.site = site;

    static int s_lastWhy = -2;
    static float s_lastK = 0.0f;
    if (k > 1.0f && (why != s_lastWhy || k != s_lastK)) {
        s_lastWhy = why;
        s_lastK = k;
        RT_LOGF(RT_TAG_RUNTIME, "camera distance: %s (%.2fx, back, Rno0 %u, Status_flg bit %d, site %u)\n",
                play ? "on" : "off", k, rno >> 24, why, static_cast<unsigned>(site));
    }

    if (init) {
        g_farCam.ratio = want;
    } else {
        g_farCam.ratio += (want - g_farCam.ratio) * kEase;
        if (std::fabs(want - g_farCam.ratio) < 0.001f) g_farCam.ratio = want;
    }

    float eye[3], close[3];
    if (!ReadVec3(ofs, eye) || !ReadVec3(ofs + 12u, close)) return;
    g_farCam.close[0] = close[0];
    g_farCam.close[1] = close[1];
    g_farCam.close[2] = close[2];
    g_farCam.validClose = true;

    const float dx = eye[0] - close[0], dy = eye[1] - close[1], dz = eye[2] - close[2];
    g_farCam.rawDist = std::sqrt(dx * dx + dy * dy + dz * dz);
    g_farCam.pushedDist = g_farCam.rawDist;

    if (g_farCam.ratio > 1.001f) {
        const float pushed[3] = {
            close[0] + dx * g_farCam.ratio,
            close[1] + dy * g_farCam.ratio,
            close[2] + dz * g_farCam.ratio,
        };
        WriteVec3(ofs, pushed);
        g_farCam.pushedDist = g_farCam.rawDist * g_farCam.ratio;
        g_farCam.active = true;
    }
}

void FarCameraAfterHitCheck(uint32_t ofs, uint32_t prm) {
    // Track wall-clearance fraction (hitDist / pushedDist) rather than raw distance so table
    // transitions (walk <-> run <-> aim) never stall behind wall-recovery rate limiting.
    // Real walls pull in immediately (no clipping); outward recovery eases smoothly once cleared.
    constexpr float kWallOutEase = 0.18f;
    constexpr float kWallOutMinStep = 0.03f;
    if (CameraDistanceFovMode() || !g_farCam.validClose) return;
    if (g_farCam.k <= 1.0f && g_farCam.ratio <= 1.001f) {
        g_farCam.wallFrac = -1.0f;
        return;
    }
    float out[3];
    if (!ReadVec3(prm, out)) return;
    const float dx = out[0] - g_farCam.close[0];
    const float dy = out[1] - g_farCam.close[1];
    const float dz = out[2] - g_farCam.close[2];
    const float hitDist = std::sqrt(dx * dx + dy * dy + dz * dz);
    const float targetFrac =
        g_farCam.pushedDist > 1e-3f ? std::clamp(hitDist / g_farCam.pushedDist, 0.0f, 1.0f) : 1.0f;
    float finalDist = hitDist;
    if (g_farCam.init || g_farCam.wallFrac < 0.0f || targetFrac <= g_farCam.wallFrac) {
        g_farCam.wallFrac = targetFrac;
    } else {
        const float step = std::max((targetFrac - g_farCam.wallFrac) * kWallOutEase, kWallOutMinStep);
        g_farCam.wallFrac = std::min(targetFrac, g_farCam.wallFrac + step);
        if (g_farCam.wallFrac < targetFrac - 1e-4f && hitDist > 1e-4f) {
            finalDist = g_farCam.pushedDist * g_farCam.wallFrac;
            const float scale = finalDist / hitDist;
            const float clamped[3] = {
                g_farCam.close[0] + dx * scale,
                g_farCam.close[1] + dy * scale,
                g_farCam.close[2] + dz * scale,
            };
            WriteVec3(prm, clamped);
        }
    }

    static const int s_camLog = [] {
        const char* e = std::getenv("RE4_CAMERA_LOG");
        return e != nullptr ? std::atoi(e) : 0;
    }();
    if (s_camLog > 0) {
        static uint32_t s_tick = 0;
        ++s_tick;
        if (s_camLog >= 2 || (s_tick % 15u == 1u)) {
            uint32_t fovBits = 0, pl = 0, plRno = 0;
            const float fovy = Memory::TryRead32(ofs + 40u, fovBits) ? FloatOf(fovBits) : 0.0f;
            if (Memory::TryRead32(0x8043DEA0u, pl) && GuestPointer(pl)) Memory::TryRead32(pl + 0xFCu, plRno);
            RT_LOGF(RT_TAG_RUNTIME,
                    "camdist: tick=%u k=%.2f ratio=%.3f site=%u init=%u pl=%u/%u raw=%.1f push=%.1f hit=%.1f out=%.1f fovy=%.1f\n",
                    s_tick, g_farCam.k, g_farCam.ratio, static_cast<unsigned>(g_farCam.site),
                    g_farCam.init ? 1u : 0u, plRno >> 24, (plRno >> 16) & 0xFFu, g_farCam.rawDist,
                    g_farCam.pushedDist, hitDist, finalDist, fovy);
        }
    }
}

// Speedrun Mode (Settings > Speedrun): the game's own play clock (IGT) and real time since New Game (RTA),
// split at each chapter end, shown by the overlay (settings_overlay.cpp). IGT is the game's GetGameTime:
// play_time + OSGetTime seconds - game_start_time. chapter counts the chapters ended (SceChapterEnd).
// Offsets carried over from the GameCube layout (the save block sits 0x10 further on the Wii, as room_id
// does); the log line below checks them against the game's own clock (save and results screens).
// Splits go to console.log and speedrun.csv beside Config.toml. Cheats and Stage Select are off while it
// is on (cheats.cpp, RequestRoomJump).
std::atomic<bool> g_speedrun{false};
std::atomic<uint32_t> g_srShows{kSpeedrunShowDefault};         // Settings > Speedrun: kSpeedrunShow* bits
std::atomic<uint32_t> g_srPauses{kSpeedrunPauseDefault};       // LRT pause bits (Doors | Menu | F10/Bg)
std::atomic<uint32_t> g_srPausesIgt{kSpeedrunPauseIgtDefault}; // IGT pause bits (Menu | F10/Bg)
std::atomic<uint32_t> g_srPausesRta{kSpeedrunPauseRtaDefault}; // RTA pause bits (none)
std::atomic<int> g_srStartMode{kSpeedrunStartNewGame};         // 0 New Game, 1 Player Control, 2 Manual
std::atomic<int> g_srEndPoint{kSpeedrunEndJetskiCutsceneEnd};  // 0..4 proven end points
std::atomic<int> g_srLayout{kSpeedrunLayoutCompact};           // 0 Compact, 1 LiveSplit
std::atomic<int> g_srMainClock{kSpeedrunMainLrt};              // 0 LRT, 1 IGT, 2 RTA
std::atomic<uint32_t> g_srComponents{kSpeedrunCompDefault};    // LiveSplit component bits
std::atomic<int> g_srSplitRows{5};                             // visible split rows in LiveSplit
std::atomic<int> g_srColorPreset{kSpeedrunColorClassic};       // 0..3 theme preset
std::atomic<int> g_srOffsetX{0}, g_srOffsetY{0}, g_srMargin{6};
constexpr uint32_t kGameStartTimeOffset = 0x5Cu;
constexpr uint32_t kStopFlgOffset = 0x170u;
constexpr uint32_t kChapterOffset = 0x4F9Au;
constexpr uint32_t kPlayTimeOffset = 0x4FA4u;
constexpr uint32_t kRoomIdWordOffset = 0x4FACu;
constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr int kMainChapters[] = {3, 3, 4, 4, 4};  // 1-1 .. 5-4 (0..17), plus Final Chapter (18)
constexpr uint32_t kMainChapterCount = kSpeedrunChapterCount; // 19

// Pause reasons tracked per run.
constexpr uint32_t kPauseReasonDoor = 1u;
constexpr uint32_t kPauseReasonMenu = 2u;

std::atomic<uint32_t> g_srIgt{kNone};      // LRT (Loadless Time)
std::atomic<uint32_t> g_srGameIgt{kNone};  // IGT (In-Game Time since run start)
std::atomic<uint32_t> g_srChapter{kNone};
std::atomic<int64_t> g_srRtaStartMs{0};   // 0: no active run (loaded save or waiting to start)
std::atomic<int64_t> g_srRtaEndMs{0};     // 0: running
std::atomic<int64_t> g_srPausedMs{0};     // total paused host ms (doors + pause menu) for logging
std::atomic<int64_t> g_srDoorPausedMs{0}; // total host ms paused in doors/room loads
std::atomic<int64_t> g_srMenuPausedMs{0}; // total host ms paused in game pause menu (rno0 == 6)
std::atomic<int64_t> g_srDoorPauseStartMs{0};
std::atomic<int64_t> g_srMenuPauseStartMs{0};
std::atomic<uint64_t> g_srHostPauseBaseNs{0};
std::atomic<int64_t> g_srHostPausedAtEndMs{0};
std::atomic<int64_t> g_srPauseStartMs{0}; // non-zero while currently paused (door or menu)
std::atomic<bool> g_srWaiting{false};     // true when waiting at 0:00 (Player Control or Manual start)
std::atomic<uint32_t> g_srLastSplit{kNone};
std::atomic<uint32_t> g_srLastChapter{kNone};
std::atomic<bool> g_srManualStartReq{false};
std::atomic<bool> g_srManualResetReq{false};

// LiveSplit PB / best-segment state (protected by g_srPbMutex; zero heap allocations on read).
std::mutex g_srPbMutex;
bool g_srPbLoaded = false;
uint32_t g_srPbTotalSec = 0;
uint32_t g_srPbSplits[kMainChapterCount]{};
uint32_t g_srBestSegs[kMainChapterCount]{};
uint32_t g_srRunSplits[kMainChapterCount]{};
uint32_t g_srRunSegs[kMainChapterCount]{};
int32_t g_srPrevSegDeltaSec = 0;
bool g_srPrevSegHasDelta = false;
bool g_srPrevSegGold = false;
bool g_srRunActiveFlag = false;

int64_t SteadyMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

uint32_t GuestSeconds() {
    uint32_t hi = 0, lo = 0, again = 0;
    do {
        hi = PPC_Mftbu();
        lo = PPC_Mftb();
        again = PPC_Mftbu();
    } while (hi != again);
    return static_cast<uint32_t>(((static_cast<uint64_t>(hi) << 32) | lo) / TimeBaseContract::kTicksPerSecond);
}

// "1-1".."5-4" for 0..17, "Final" for 18 (Saddler + Jetski escape), "end" after.
void ChapterLabel(uint32_t ended, char* out, size_t size) {
    if (ended == 18u) {
        std::snprintf(out, size, "Final");
        return;
    }
    if (ended >= kMainChapterCount) {
        std::snprintf(out, size, "end");
        return;
    }
    uint32_t left = ended;
    for (int c = 0; c < 5; ++c) {
        if (left < static_cast<uint32_t>(kMainChapters[c])) {
            std::snprintf(out, size, "%d-%u", c + 1, left + 1);
            return;
        }
        left -= kMainChapters[c];
    }
}

std::filesystem::path PbJsonPath() {
    return RuntimeConfigFile::ResolveConfigPath().parent_path() / "speedrun-pb.json";
}

void ClearRunSplitsLocked() {
    for (uint32_t i = 0; i < kMainChapterCount; ++i) {
        g_srRunSplits[i] = kNone;
        g_srRunSegs[i] = kNone;
    }
    g_srPrevSegDeltaSec = 0;
    g_srPrevSegHasDelta = false;
    g_srPrevSegGold = false;
}

void LoadPbLocked() {
    if (g_srPbLoaded) return;
    g_srPbLoaded = true;
    g_srPbTotalSec = 0;
    for (uint32_t i = 0; i < kMainChapterCount; ++i) {
        g_srPbSplits[i] = kNone;
        g_srBestSegs[i] = kNone;
        g_srRunSplits[i] = kNone;
        g_srRunSegs[i] = kNone;
    }
    FILE* f = std::fopen(RuntimeConfigFile::PathToUtf8(PbJsonPath()).c_str(), "rb");
    if (!f) return;
    std::string text;
    char buf[512];
    while (const size_t n = std::fread(buf, 1, sizeof(buf), f)) text.append(buf, n);
    std::fclose(f);
    const auto parseU32After = [&](const char* key, uint32_t& out) {
        const size_t pos = text.find(key);
        if (pos == std::string::npos) return;
        const size_t colon = text.find(':', pos);
        if (colon == std::string::npos) return;
        out = static_cast<uint32_t>(std::strtoul(text.c_str() + colon + 1, nullptr, 10));
    };
    const auto parseArrAfter = [&](const char* key, uint32_t* dst) {
        const size_t pos = text.find(key);
        if (pos == std::string::npos) return;
        const size_t open = text.find('[', pos);
        const size_t close = open != std::string::npos ? text.find(']', open) : std::string::npos;
        if (open == std::string::npos || close == std::string::npos) return;
        const char* p = text.c_str() + open + 1;
        const char* end = text.c_str() + close;
        for (uint32_t i = 0; i < kMainChapterCount && p < end; ++i) {
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',')) ++p;
            if (p >= end) break;
            if (*p == '-') {
                dst[i] = kNone;
                while (p < end && *p != ',') ++p;
            } else {
                char* next = nullptr;
                const unsigned long v = std::strtoul(p, &next, 10);
                dst[i] = (next > p) ? static_cast<uint32_t>(v) : kNone;
                p = next > p ? next : p + 1;
            }
        }
    };
    parseU32After("\"pb_total_s\"", g_srPbTotalSec);
    parseArrAfter("\"pb_splits\"", g_srPbSplits);
    parseArrAfter("\"best_segments\"", g_srBestSegs);
}

void SavePbLocked() {
    FILE* f = std::fopen(RuntimeConfigFile::PathToUtf8(PbJsonPath()).c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "{\n  \"pb_total_s\": %u,\n  \"pb_splits\": [", g_srPbTotalSec);
    for (uint32_t i = 0; i < kMainChapterCount; ++i) {
        if (i > 0) std::fputs(", ", f);
        if (g_srPbSplits[i] == kNone) std::fputs("-1", f);
        else std::fprintf(f, "%u", g_srPbSplits[i]);
    }
    std::fputs("],\n  \"best_segments\": [", f);
    for (uint32_t i = 0; i < kMainChapterCount; ++i) {
        if (i > 0) std::fputs(", ", f);
        if (g_srBestSegs[i] == kNone) std::fputs("-1", f);
        else std::fprintf(f, "%u", g_srBestSegs[i]);
    }
    std::fputs("]\n}\n", f);
    std::fclose(f);
}

void RecordSplitPb(uint32_t chapter, uint32_t totalSec, uint32_t segSec, bool isFinish) {
    std::lock_guard<std::mutex> lock(g_srPbMutex);
    LoadPbLocked();
    bool dirty = false;
    if (chapter < kMainChapterCount) {
        g_srRunSplits[chapter] = totalSec;
        g_srRunSegs[chapter] = segSec;
        const uint32_t prevBest = g_srBestSegs[chapter];
        g_srPrevSegGold = (prevBest == kNone || segSec < prevBest);
        if (prevBest != kNone) {
            g_srPrevSegDeltaSec = static_cast<int32_t>(segSec) - static_cast<int32_t>(prevBest);
            g_srPrevSegHasDelta = true;
        } else if (g_srPbSplits[chapter] != kNone) {
            g_srPrevSegDeltaSec = static_cast<int32_t>(totalSec) - static_cast<int32_t>(g_srPbSplits[chapter]);
            g_srPrevSegHasDelta = true;
        } else {
            g_srPrevSegHasDelta = false;
        }
        if (prevBest == kNone || segSec < prevBest) {
            g_srBestSegs[chapter] = segSec;
            dirty = true;
        }
    }
    if (isFinish && (g_srPbTotalSec == 0 || totalSec < g_srPbTotalSec)) {
        g_srPbTotalSec = totalSec;
        for (uint32_t i = 0; i < kMainChapterCount; ++i) {
            if (g_srRunSplits[i] != kNone) g_srPbSplits[i] = g_srRunSplits[i];
        }
        dirty = true;
    }
    if (dirty) SavePbLocked();
}

void FormatTime(uint32_t s, char* out, size_t size) {
    if (s >= 3600u) std::snprintf(out, size, "%u:%02u:%02u", s / 3600u, s / 60u % 60u, s % 60u);
    else std::snprintf(out, size, "%u:%02u", s / 60u, s % 60u);
}

std::filesystem::path SplitCsvPath() {
    return RuntimeConfigFile::ResolveConfigPath().parent_path() / "speedrun.csv";
}

void AppendSplitCsv(const char* line) {
    if ((g_srShows.load(std::memory_order_relaxed) & kSpeedrunSaveSplits) == 0) return;
    const std::filesystem::path path = SplitCsvPath();
    std::error_code ec;
    const bool fresh = !std::filesystem::exists(path, ec);
    if (FILE* f = std::fopen(RuntimeConfigFile::PathToUtf8(path).c_str(), "a")) {
        if (fresh) std::fputs("time,event,chapter,lrt_s,igt_s,rta_s,split_lrt_s,game_igt_s\n", f);
        std::fputs(line, f);
        std::fclose(f);
    }
}

void CsvLine(const char* event, uint32_t chapter, uint32_t lrt, uint32_t igt, int64_t rtaMs, uint32_t split,
             uint32_t gameIgt) {
    const std::time_t now = std::time(nullptr);
    char stamp[24] = "";
    if (const std::tm* t = std::localtime(&now)) std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", t);
    char label[8];
    ChapterLabel(chapter, label, sizeof(label));
    char line[224];
    std::snprintf(line, sizeof(line), "%s,%s,%s,%u,%u,%.1f,%s,%u\n", stamp, event, label, lrt, igt,
                  rtaMs >= 0 ? rtaMs / 1000.0 : -1.0, split == kNone ? "" : std::to_string(split).c_str(), gameIgt);
    AppendSplitCsv(line);
}

// Active RTA elapsed ms (respecting g_srPausesRta: Doors / Pause Menu / F10-Bg).
int64_t ActiveRtaMs(int64_t nowMs) {
    const int64_t start = g_srRtaStartMs.load(std::memory_order_relaxed);
    if (start == 0) return -1;
    const int64_t end = g_srRtaEndMs.load(std::memory_order_relaxed);
    const uint32_t mask = g_srPausesRta.load(std::memory_order_relaxed) & kSpeedrunPauseDefault;
    const int64_t ref = end != 0 ? end : nowMs;
    int64_t subMs = 0;
    if ((mask & kSpeedrunPauseDoors) != 0u) {
        subMs += g_srDoorPausedMs.load(std::memory_order_relaxed);
        const int64_t dp = g_srDoorPauseStartMs.load(std::memory_order_relaxed);
        if (end == 0 && dp != 0 && ref > dp) subMs += (ref - dp);
    }
    if ((mask & kSpeedrunPauseMenu) != 0u) {
        subMs += g_srMenuPausedMs.load(std::memory_order_relaxed);
        const int64_t mp = g_srMenuPauseStartMs.load(std::memory_order_relaxed);
        if (end == 0 && mp != 0 && ref > mp) subMs += (ref - mp);
    }
    if ((mask & kSpeedrunPauseHost) != 0u) {
        if (end != 0) {
            subMs += g_srHostPausedAtEndMs.load(std::memory_order_relaxed);
        } else {
            const uint64_t curNs = HostSuspend::PausedNanoseconds();
            const uint64_t baseNs = g_srHostPauseBaseNs.load(std::memory_order_relaxed);
            if (curNs > baseNs) subMs += static_cast<int64_t>((curNs - baseNs) / 1'000'000ull);
        }
    }
    return std::max<int64_t>(0, ref - start - subMs);
}

// True on the first frame the player has free movement control in the room:
// Rno0 == 3 (gameMainLoop), no movie/event/title/sub-screen/card access, Stop_flg SPF_KEY (bit 0) and
// SPF_PL (bit 3) both clear, and pPL alive in routine 0 (normal player control).
bool PlayerHasControl(uint32_t pg, uint32_t rno0, uint32_t sys, uint32_t stopFlg) {
    if (rno0 != 3u) return false;
    if ((sys & (0x80000000u >> 11)) != 0u) return false; // SYS_TRANS_STOP
    if ((stopFlg & 0x90000000u) != 0u) return false;     // SPF_KEY (bit 0) | SPF_PL (bit 3)
    if (StatusBit(pg, 3) || StatusBit(pg, 5) || StatusBit(pg, 13) || StatusBit(pg, 14) ||
        StatusBit(pg, 19) || StatusBit(pg, 76) || StatusBit(pg, 80)) {
        return false;
    }
    uint32_t pl = 0, beFlag = 0, plRno = 0;
    if (!Memory::TryRead32(0x8043DEA0u, pl) || !GuestPointer(pl) ||
        !Memory::TryRead32(pl, beFlag) || (beFlag & 0x20u) == 0u ||
        !Memory::TryRead32(pl + 0xFCu, plRno)) {
        return false;
    }
    return (plRno >> 24) == 0u;
}

void UpdateSpeedrun() {
    static bool s_was = false;
    static uint32_t s_lastRawIgt = kNone, s_splitIgt = 0, s_logCount = 0;
    static uint32_t s_chapter = kNone;
    static uint32_t s_igtBaseSec = 0;        // raw game IGT when run started (0 for New Game)
    static int64_t s_igtPausedMs = 0;        // paused ms during which game_igt ticked (doors/room loads)
    static uint32_t s_frozenIgt = 0;         // shown IGT captured when pause began
    static uint32_t s_pauseReason = 0;       // active kPauseReason* bits
    static uint16_t s_pauseFromRoom = 0;
    static uint32_t s_pauseStartRawIgt = 0;
    static uint32_t s_prevRno0 = 0;
    static uint16_t s_prevRoom = 0;
    static bool s_inDoorLoad = false;        // true from Rno0 -> 4/1/2 until new room runs (Rno0 == 3)
    static bool s_armedControl = false;      // New Game seen in r120/r100; waiting for Player Control
    static uint32_t s_ctrlFrames = 0;        // consecutive retraces with free control in r100 (skips 1-frame pre-cutscene gap)
    static bool s_runActive = false;         // true once a timed run is active
    static uint32_t s_splitMain = 0;         // main-clock total at previous split
    // r333 ending state machine (proven via RE4_SPEEDRUN_TRACE=1 on r333).
    static bool s_r333EvtStarted = false;
    static bool s_r333MovieSeen = false;
    static bool s_r333MovieEnded = false;
    static bool s_r333ResultsSeen = false;
    // A loaded save (no timed run) still shows the game clock; it stops at the end point too (2.1 report:
    // save loaded in r333, LRT kept running through the credits). No CSV / PB for it.
    static bool s_viewFrozen = false;

    const auto resetR333State = [&]() {
        s_r333EvtStarted = false;
        s_r333MovieSeen = false;
        s_r333MovieEnded = false;
        s_r333ResultsSeen = false;
    };

    static const bool s_trace = [] {
        const char* e = std::getenv("RE4_SPEEDRUN_TRACE");
        return e != nullptr && e[0] != '0';
    }();
    static const bool s_envRules = [] {
        uint32_t p = g_srPauses.load(std::memory_order_relaxed);
        int sm = g_srStartMode.load(std::memory_order_relaxed);
        bool any = false;
        if (const char* e = std::getenv("RE4_SPEEDRUN_PAUSES"); e != nullptr && *e != '\0') {
            p = static_cast<uint32_t>(std::atoi(e)) & kSpeedrunPauseDefault;
            any = true;
        }
        if (const char* e = std::getenv("RE4_SPEEDRUN_START"); e != nullptr && *e != '\0') {
            sm = std::clamp(std::atoi(e), kSpeedrunStartNewGame, kSpeedrunStartManual);
            any = true;
        }
        if (any) SetSpeedrunRules(p, sm);
        return true;
    }();
    (void)s_envRules;

    const auto clearRun = [&]() {
        g_srIgt.store(kNone, std::memory_order_relaxed);
        g_srGameIgt.store(kNone, std::memory_order_relaxed);
        g_srChapter.store(kNone, std::memory_order_relaxed);
        g_srRtaStartMs.store(0, std::memory_order_relaxed);
        g_srRtaEndMs.store(0, std::memory_order_relaxed);
        g_srPausedMs.store(0, std::memory_order_relaxed);
        g_srDoorPausedMs.store(0, std::memory_order_relaxed);
        g_srMenuPausedMs.store(0, std::memory_order_relaxed);
        g_srDoorPauseStartMs.store(0, std::memory_order_relaxed);
        g_srMenuPauseStartMs.store(0, std::memory_order_relaxed);
        g_srHostPauseBaseNs.store(0, std::memory_order_relaxed);
        g_srHostPausedAtEndMs.store(0, std::memory_order_relaxed);
        g_srPauseStartMs.store(0, std::memory_order_relaxed);
        g_srWaiting.store(false, std::memory_order_relaxed);
        g_srLastSplit.store(kNone, std::memory_order_relaxed);
        g_srLastChapter.store(kNone, std::memory_order_relaxed);
        s_lastRawIgt = kNone;
        s_splitIgt = 0;
        s_splitMain = 0;
        s_chapter = kNone;
        s_igtBaseSec = 0;
        s_igtPausedMs = 0;
        s_frozenIgt = 0;
        s_pauseReason = 0;
        s_pauseFromRoom = 0;
        s_pauseStartRawIgt = 0;
        s_inDoorLoad = false;
        s_armedControl = false;
        s_ctrlFrames = 0;
        s_runActive = false;
        resetR333State();
        {
            std::lock_guard<std::mutex> lock(g_srPbMutex);
            g_srRunActiveFlag = false;
            ClearRunSplitsLocked();
        }
    };

    const bool on = g_speedrun.load(std::memory_order_relaxed);
    if (!on) {
        if (s_was) clearRun();
        g_srManualStartReq.store(false, std::memory_order_relaxed);
        g_srManualResetReq.store(false, std::memory_order_relaxed);
        s_was = false;
        if (!s_trace) return;
    } else {
        s_was = true;
    }

    const int64_t nowMs = SteadyMs();
    const uint32_t pauseLrt = g_srPauses.load(std::memory_order_relaxed) & kSpeedrunPauseDefault;
    const uint32_t pauseIgt = g_srPausesIgt.load(std::memory_order_relaxed) & kSpeedrunPauseDefault;
    const uint32_t pauseRta = g_srPausesRta.load(std::memory_order_relaxed) & kSpeedrunPauseDefault;
    const int startMode = g_srStartMode.load(std::memory_order_relaxed);
    const int endPoint = g_srEndPoint.load(std::memory_order_relaxed);
    const int mainClock = g_srMainClock.load(std::memory_order_relaxed);

    const auto startNewRun = [&](int64_t rtaStart, uint32_t igtBase, uint32_t initChapter, uint32_t initLrt,
                                 uint32_t initIgt, uint32_t rawIgtVal) {
        g_srRtaStartMs.store(rtaStart, std::memory_order_relaxed);
        g_srRtaEndMs.store(0, std::memory_order_relaxed);
        g_srPausedMs.store(0, std::memory_order_relaxed);
        g_srDoorPausedMs.store(0, std::memory_order_relaxed);
        g_srMenuPausedMs.store(0, std::memory_order_relaxed);
        g_srDoorPauseStartMs.store(0, std::memory_order_relaxed);
        g_srMenuPauseStartMs.store(0, std::memory_order_relaxed);
        g_srHostPauseBaseNs.store(HostSuspend::PausedNanoseconds(), std::memory_order_relaxed);
        g_srHostPausedAtEndMs.store(0, std::memory_order_relaxed);
        g_srPauseStartMs.store(0, std::memory_order_relaxed);
        g_srWaiting.store(false, std::memory_order_relaxed);
        g_srLastSplit.store(kNone, std::memory_order_relaxed);
        g_srLastChapter.store(kNone, std::memory_order_relaxed);
        s_igtBaseSec = igtBase;
        s_igtPausedMs = 0;
        s_frozenIgt = 0;
        s_pauseReason = 0;
        s_splitIgt = 0;
        s_splitMain = 0;
        s_chapter = initChapter;
        s_runActive = true;
        s_armedControl = false;
        s_ctrlFrames = 0;
        s_lastRawIgt = rawIgtVal;
        resetR333State();
        {
            std::lock_guard<std::mutex> lock(g_srPbMutex);
            LoadPbLocked();
            g_srRunActiveFlag = true;
            ClearRunSplitsLocked();
        }
        g_srIgt.store(initLrt, std::memory_order_relaxed);
        g_srGameIgt.store(initIgt, std::memory_order_relaxed);
        g_srChapter.store(initChapter, std::memory_order_relaxed);
    };

    // Handle explicit Reset Timer request (F10 > Speedrun).
    if (on && g_srManualResetReq.exchange(false, std::memory_order_relaxed)) {
        if (s_runActive && g_srRtaEndMs.load(std::memory_order_relaxed) == 0) {
            const uint32_t shownLrt = g_srIgt.load(std::memory_order_relaxed);
            const uint32_t shownIgt = g_srGameIgt.load(std::memory_order_relaxed);
            const uint32_t raw = s_lastRawIgt != kNone ? s_lastRawIgt : 0u;
            CsvLine("reset", s_chapter != kNone ? s_chapter : 0u, shownLrt != kNone ? shownLrt : 0u,
                    shownIgt != kNone ? shownIgt : 0u, ActiveRtaMs(nowMs), kNone, raw);
            RT_LOGF(RT_TAG_RUNTIME, "speedrun: timer reset (lrt %u, igt %u, game_igt %u)\n",
                    shownLrt != kNone ? shownLrt : 0u, shownIgt != kNone ? shownIgt : 0u, raw);
        } else {
            RT_LOGF(RT_TAG_RUNTIME, "speedrun: timer reset (idle)\n");
        }
        g_srRtaStartMs.store(0, std::memory_order_relaxed);
        g_srRtaEndMs.store(0, std::memory_order_relaxed);
        g_srPausedMs.store(0, std::memory_order_relaxed);
        g_srDoorPausedMs.store(0, std::memory_order_relaxed);
        g_srMenuPausedMs.store(0, std::memory_order_relaxed);
        g_srDoorPauseStartMs.store(0, std::memory_order_relaxed);
        g_srMenuPauseStartMs.store(0, std::memory_order_relaxed);
        g_srHostPauseBaseNs.store(0, std::memory_order_relaxed);
        g_srHostPausedAtEndMs.store(0, std::memory_order_relaxed);
        g_srPauseStartMs.store(0, std::memory_order_relaxed);
        g_srLastSplit.store(kNone, std::memory_order_relaxed);
        g_srLastChapter.store(kNone, std::memory_order_relaxed);
        s_igtBaseSec = 0;
        s_igtPausedMs = 0;
        s_frozenIgt = 0;
        s_pauseReason = 0;
        s_inDoorLoad = false;
        s_runActive = false;
        s_splitIgt = 0;
        s_splitMain = 0;
        s_viewFrozen = false;
        resetR333State();
        {
            std::lock_guard<std::mutex> lock(g_srPbMutex);
            g_srRunActiveFlag = false;
            ClearRunSplitsLocked();
        }
        if (startMode == kSpeedrunStartManual || startMode == kSpeedrunStartPlayerControl) {
            g_srWaiting.store(true, std::memory_order_relaxed);
            g_srIgt.store(0u, std::memory_order_relaxed);
            g_srGameIgt.store(0u, std::memory_order_relaxed);
        } else {
            g_srWaiting.store(false, std::memory_order_relaxed);
            s_chapter = kNone;
        }
    }

    uint32_t pg = 0, rnoWord = 0, start = 0, played = 0, chapterWord = 0, roomWord = 0, sys = 0, stopFlg = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || !Memory::TryRead32(pg + 0x20u, rnoWord) ||
        !Memory::TryRead32(pg + kGameStartTimeOffset, start) || !Memory::TryRead32(pg + kPlayTimeOffset, played) ||
        !Memory::TryRead32(pg + (kChapterOffset & ~3u), chapterWord) ||
        !Memory::TryRead32(pg + kRoomIdWordOffset, roomWord) ||
        !Memory::TryRead32(pg + 0x54u, sys) || !Memory::TryRead32(pg + kStopFlgOffset, stopFlg)) {
        if (startMode == kSpeedrunStartManual && !s_runActive) {
            g_srWaiting.store(true, std::memory_order_relaxed);
            g_srIgt.store(0u, std::memory_order_relaxed);
            g_srGameIgt.store(0u, std::memory_order_relaxed);
        }
        return;
    }

    const uint32_t rno0 = rnoWord >> 24;
    const uint32_t rno1 = (rnoWord >> 16) & 0xFFu;
    const uint16_t room = static_cast<uint16_t>(roomWord >> 16);
    const uint32_t nowSec = GuestSeconds();
    const uint32_t rawIgt = nowSec - start + played;
    const uint32_t chapter = (chapterWord >> (8u * (3u - (kChapterOffset & 3u)))) & 0xFFu;
    const bool title = StatusBit(pg, 80) && rno0 != 3u;
    const bool hasControl = PlayerHasControl(pg, rno0, sys, stopFlg);

    if (s_trace) {
        static uint64_t s_trLast = 0xFFFFFFFFFFFFFFFFull;
        static uint32_t s_trLastStop = 0xFFFFFFFFu, s_trLastPlay = 0xFFFFFFFFu;
        uint32_t pl = 0, plRno = 0;
        if (Memory::TryRead32(0x8043DEA0u, pl) && GuestPointer(pl)) Memory::TryRead32(pl + 0xFCu, plRno);
        const uint64_t sig = (static_cast<uint64_t>(rno0) << 56) | (static_cast<uint64_t>(rno1) << 48) |
                             (static_cast<uint64_t>(chapter & 0xFFu) << 40) |
                             (static_cast<uint64_t>(room) << 24) |
                             (static_cast<uint64_t>((plRno >> 16) & 0xFFFFu) << 8) |
                             (hasControl ? 1u : 0u) | (StatusBit(pg, 13) ? 2u : 0u) |
                             (StatusBit(pg, 19) ? 4u : 0u) | (StatusBit(pg, 76) ? 8u : 0u) |
                             (StatusBit(pg, 3) ? 16u : 0u) | (StatusBit(pg, 5) ? 32u : 0u) |
                             (StatusBit(pg, 80) ? 64u : 0u) | ((sys & 0x80000000u) ? 128u : 0u);
        if (sig != s_trLast || stopFlg != s_trLastStop || played != s_trLastPlay) {
            s_trLast = sig;
            s_trLastStop = stopFlg;
            s_trLastPlay = played;
            RT_LOGF(RT_TAG_RUNTIME,
                    "speedrun trace: rno=%u/%u ch=%u room=%03X ctrl=%d rawIgt=%u play=%u start=%u stop=%08X sys=%08X "
                    "sub=%d evt=%d/%d mov=%d/%d title=%d pl=%u/%u\n",
                    rno0, rno1, chapter, room, hasControl ? 1 : 0, rawIgt, played, start, stopFlg, sys,
                    StatusBit(pg, 13) ? 1 : 0, StatusBit(pg, 19) ? 1 : 0, StatusBit(pg, 76) ? 1 : 0,
                    StatusBit(pg, 3) ? 1 : 0, StatusBit(pg, 5) ? 1 : 0, StatusBit(pg, 80) ? 1 : 0,
                    plRno >> 24, (plRno >> 16) & 0xFFu);
        }
    }
    if (!on) return;

    // Track room transitions (door / ladder / window / elevator / post-cutscene room jump / Continue):
    // every room change enters Rno0 4 (gameDoordemo) -> 1 (gameStageInit) -> 2 (gameRoomInit) -> 3 (gameMainLoop).
    if (!title && room != 0u) {
        if (!s_inDoorLoad && s_prevRno0 == 3u && (rno0 == 4u || rno0 == 1u || rno0 == 2u)) {
            s_inDoorLoad = true;
            s_pauseFromRoom = s_prevRoom != 0u ? s_prevRoom : room;
        } else if (s_inDoorLoad && rno0 == 3u) {
            // Room load finishes on the first frame the new room runs with control (or an entry cutscene/event/menu starts).
            const bool transStop = (sys & (0x80000000u >> 11)) != 0u;
            const bool entryEvent = StatusBit(pg, 19) || StatusBit(pg, 76) || StatusBit(pg, 3) || StatusBit(pg, 5);
            if (!transStop && (hasControl || entryEvent)) {
                s_inDoorLoad = false;
            }
        }
    } else if (title || room == 0u) {
        s_inDoorLoad = false;
    }

    const bool inPauseMenu = !title && room != 0u && rno0 == 6u;

    // Handle explicit Start Timer request (F10 button or Windows F9 hotkey).
    if (g_srManualStartReq.exchange(false, std::memory_order_relaxed)) {
        if (!s_runActive && rno0 == 3u && !title && room != 0u) {
            startNewRun(nowMs, rawIgt, chapter, 0u, 0u, rawIgt);
            CsvLine("start", chapter, 0u, 0u, 0, kNone, rawIgt);
            RT_LOGF(RT_TAG_RUNTIME, "speedrun: run started (manual, room %03X, game_igt %u)\n", room, rawIgt);
        } else if (!s_runActive) {
            // Keep pending until back in play if pressed while F10 paused or loading.
            g_srManualStartReq.store(true, std::memory_order_relaxed);
        }
    }

    // Track independent door-load and pause-menu spans while a timed run is active.
    if (s_runActive && g_srRtaEndMs.load(std::memory_order_relaxed) == 0) {
        // Door / room load span
        if (s_inDoorLoad && g_srDoorPauseStartMs.load(std::memory_order_relaxed) == 0) {
            g_srDoorPauseStartMs.store(nowMs, std::memory_order_relaxed);
            s_pauseStartRawIgt = s_lastRawIgt != kNone ? s_lastRawIgt : rawIgt;
            s_frozenIgt = g_srIgt.load(std::memory_order_relaxed);
            if (s_frozenIgt == kNone) s_frozenIgt = 0u;
            RT_LOGF(RT_TAG_RUNTIME, "speedrun: pause start (door/load from r%03X, rno0=%u, lrt %u, game_igt %u)\n",
                    s_pauseFromRoom, rno0, s_frozenIgt, s_pauseStartRawIgt);
        } else if (!s_inDoorLoad && g_srDoorPauseStartMs.load(std::memory_order_relaxed) != 0) {
            const int64_t pStart = g_srDoorPauseStartMs.exchange(0, std::memory_order_relaxed);
            const int64_t spanMs = std::max<int64_t>(0, nowMs - pStart);
            g_srDoorPausedMs.fetch_add(spanMs, std::memory_order_relaxed);
            g_srPausedMs.fetch_add(spanMs, std::memory_order_relaxed);
            const uint32_t rawDelta = rawIgt >= s_pauseStartRawIgt ? (rawIgt - s_pauseStartRawIgt) : 0u;
            const int64_t maxIgtAdd = static_cast<int64_t>(rawDelta) * 1000 + 999;
            s_igtPausedMs += std::min(spanMs, maxIgtAdd);
            RT_LOGF(RT_TAG_RUNTIME,
                    "speedrun: pause end (door r%03X -> r%03X, paused %.2f s, game_igt %u -> %u)\n",
                    s_pauseFromRoom, room, spanMs / 1000.0, s_pauseStartRawIgt, rawIgt);
        }
        // Pause menu span (rno0 == 6)
        if (inPauseMenu && g_srMenuPauseStartMs.load(std::memory_order_relaxed) == 0) {
            g_srMenuPauseStartMs.store(nowMs, std::memory_order_relaxed);
            RT_LOGF(RT_TAG_RUNTIME, "speedrun: pause start (pause menu, r%03X, game_igt %u)\n", room, rawIgt);
        } else if (!inPauseMenu && g_srMenuPauseStartMs.load(std::memory_order_relaxed) != 0) {
            const int64_t pStart = g_srMenuPauseStartMs.exchange(0, std::memory_order_relaxed);
            const int64_t spanMs = std::max<int64_t>(0, nowMs - pStart);
            g_srMenuPausedMs.fetch_add(spanMs, std::memory_order_relaxed);
            g_srPausedMs.fetch_add(spanMs, std::memory_order_relaxed);
            RT_LOGF(RT_TAG_RUNTIME, "speedrun: pause end (pause menu r%03X, paused %.2f s, game_igt %u)\n",
                    room, spanMs / 1000.0, rawIgt);
        }
        // Track whether the primary clock is currently paused (for overlay tint/indicator).
        const uint32_t mainPauseMask = mainClock == kSpeedrunMainIgt ? pauseIgt
                                     : mainClock == kSpeedrunMainRta ? pauseRta
                                                                     : pauseLrt;
        const bool mainPausedNow = ((mainPauseMask & kSpeedrunPauseDoors) != 0u && s_inDoorLoad) ||
                                   ((mainPauseMask & kSpeedrunPauseMenu) != 0u && inPauseMenu);
        g_srPauseStartMs.store(mainPausedNow ? nowMs : 0, std::memory_order_relaxed);
        s_pauseReason = (s_inDoorLoad ? kPauseReasonDoor : 0u) | (inPauseMenu ? kPauseReasonMenu : 0u);
    }

    s_prevRno0 = rno0;
    if (room != 0u) s_prevRoom = room;

    const bool finished = g_srRtaEndMs.load(std::memory_order_relaxed) != 0;

    // Helper: compute a game-clock-based timer (LRT or IGT) with per-clock pause rules (Doors/Menu/F10-Bg).
    const auto computeGameClock = [&](uint32_t mask) -> uint32_t {
        int64_t sec = rawIgt > s_igtBaseSec ? static_cast<int64_t>(rawIgt - s_igtBaseSec) : 0;
        if ((mask & kSpeedrunPauseDoors) != 0u) {
            sec -= s_igtPausedMs / 1000;
            if (s_inDoorLoad && rawIgt > s_pauseStartRawIgt) {
                sec -= static_cast<int64_t>(rawIgt - s_pauseStartRawIgt);
            }
        }
        if ((mask & kSpeedrunPauseMenu) == 0u) {
            int64_t menuMs = g_srMenuPausedMs.load(std::memory_order_relaxed);
            const int64_t mp = g_srMenuPauseStartMs.load(std::memory_order_relaxed);
            if (mp != 0 && nowMs > mp) menuMs += (nowMs - mp);
            sec += menuMs / 1000;
        }
        if ((mask & kSpeedrunPauseHost) == 0u) {
            const uint64_t curNs = HostSuspend::PausedNanoseconds();
            const uint64_t baseNs = g_srHostPauseBaseNs.load(std::memory_order_relaxed);
            if (curNs > baseNs) sec += static_cast<int64_t>((curNs - baseNs) / 1'000'000'000ull);
        }
        return sec > 0 ? static_cast<uint32_t>(sec) : 0u;
    };

    const auto finishRun = [&](const char* reason, uint32_t lrtVal, uint32_t igtVal) {
        if (g_srRtaEndMs.load(std::memory_order_relaxed) != 0) return;
        if (!s_runActive) {
            if (!s_viewFrozen) {
                s_viewFrozen = true;
                g_srIgt.store(lrtVal, std::memory_order_relaxed);
                g_srGameIgt.store(igtVal, std::memory_order_relaxed);
                RT_LOGF(RT_TAG_RUNTIME, "speedrun: end reached on a loaded save (%s, lrt %u, igt %u), clock stopped\n",
                        reason, lrtVal, igtVal);
            }
            return;
        }
        const uint64_t curNs = HostSuspend::PausedNanoseconds();
        const uint64_t baseNs = g_srHostPauseBaseNs.load(std::memory_order_relaxed);
        g_srHostPausedAtEndMs.store(curNs > baseNs ? static_cast<int64_t>((curNs - baseNs) / 1'000'000ull) : 0,
                                    std::memory_order_relaxed);
        g_srRtaEndMs.store(nowMs, std::memory_order_relaxed);
        g_srPauseStartMs.store(0, std::memory_order_relaxed);
        g_srIgt.store(lrtVal, std::memory_order_relaxed);
        g_srGameIgt.store(igtVal, std::memory_order_relaxed);
        const int64_t rtaMs = ActiveRtaMs(nowMs);
        const uint32_t mainTotal = mainClock == kSpeedrunMainIgt ? igtVal
                                 : mainClock == kSpeedrunMainRta ? static_cast<uint32_t>(std::max<int64_t>(0, rtaMs) / 1000)
                                                                 : lrtVal;
        const uint32_t finalCh = s_chapter != kNone ? std::min<uint32_t>(s_chapter, kMainChapterCount - 1u) : 18u;
        const uint32_t finalSplitLrt = lrtVal >= s_splitIgt ? (lrtVal - s_splitIgt) : 0u;
        const uint32_t finalSplitMain = mainTotal >= s_splitMain ? (mainTotal - s_splitMain) : 0u;
        CsvLine("split", finalCh, lrtVal, igtVal, rtaMs, finalSplitLrt, rawIgt);
        CsvLine("finish", finalCh, lrtVal, igtVal, rtaMs, kNone, rawIgt);
        g_srLastSplit.store(finalSplitMain, std::memory_order_relaxed);
        g_srLastChapter.store(finalCh, std::memory_order_relaxed);
        RecordSplitPb(finalCh, mainTotal, finalSplitMain, true);
        RT_LOGF(RT_TAG_RUNTIME, "speedrun: finish (%s, lrt %u, igt %u, rta %.1f s, game_igt %u)\n",
                reason, lrtVal, igtVal, rtaMs / 1000.0, rawIgt);
    };

    // Track proven r333 jetski ending milestones (even across rno0 == 3 -> 4 at end of GameResult).
    if ((s_runActive || !g_srWaiting.load(std::memory_order_relaxed)) && !finished && !s_viewFrozen &&
        room == 0x333u) {
        const bool evt0 = StatusBit(pg, 19);
        const bool mov0 = StatusBit(pg, 3);
        if (!s_r333EvtStarted && rno0 == 3u && evt0 && stopFlg == 0x80440100u) {
            s_r333EvtStarted = true;
            if (endPoint == kSpeedrunEndJetskiCutsceneStart) {
                finishRun("jetski cutscene start", computeGameClock(pauseLrt), computeGameClock(pauseIgt));
            }
        }
        if (s_r333EvtStarted && mov0) {
            s_r333MovieSeen = true;
        }
        if (s_r333MovieSeen && !s_r333MovieEnded && !mov0 && evt0 && stopFlg == 0x80440100u) {
            s_r333MovieEnded = true;
            if (endPoint == kSpeedrunEndJetskiCutsceneEnd) {
                finishRun("jetski cutscene end", computeGameClock(pauseLrt), computeGameClock(pauseIgt));
            }
        }
        if (s_r333MovieEnded && !s_r333ResultsSeen && stopFlg == 0xFFFFFFBFu) {
            s_r333ResultsSeen = true;
            if (endPoint == kSpeedrunEndResultsScreen) {
                finishRun("results screen", computeGameClock(pauseLrt), computeGameClock(pauseIgt));
            }
        }
        if (s_r333ResultsSeen && (rno0 == 4u || !evt0)) {
            if (endPoint == kSpeedrunEndResultsDone) {
                finishRun("results done", computeGameClock(pauseLrt), computeGameClock(pauseIgt));
            }
        }
    } else if (room != 0x333u && room != 0u) {
        resetR333State();
    }

    // Keep live clocks updated during door loads / pause menu according to each clock's own pause mask.
    const bool finishedNow = g_srRtaEndMs.load(std::memory_order_relaxed) != 0;
    if (s_runActive && !finishedNow && !title && room != 0u) {
        const bool lrtPaused = ((pauseLrt & kSpeedrunPauseDoors) != 0u && s_inDoorLoad) ||
                               ((pauseLrt & kSpeedrunPauseMenu) != 0u && inPauseMenu);
        const bool igtPaused = ((pauseIgt & kSpeedrunPauseDoors) != 0u && s_inDoorLoad) ||
                               ((pauseIgt & kSpeedrunPauseMenu) != 0u && inPauseMenu);
        if (!lrtPaused) g_srIgt.store(computeGameClock(pauseLrt), std::memory_order_relaxed);
        if (!igtPaused) g_srGameIgt.store(computeGameClock(pauseIgt), std::memory_order_relaxed);
    }

    // Outside free play (Rno0 != 3), wait for gameplay before running start/split logic.
    if (rno0 != 3u) {
        if (!s_runActive && (startMode == kSpeedrunStartManual || (startMode == kSpeedrunStartPlayerControl && s_armedControl))) {
            g_srWaiting.store(true, std::memory_order_relaxed);
            g_srIgt.store(0u, std::memory_order_relaxed);
            g_srGameIgt.store(0u, std::memory_order_relaxed);
        }
        return;
    }

    // Time went back (New Game or a loaded save): end any previous run and clear pause totals.
    if (s_lastRawIgt != kNone && rawIgt + 5u < s_lastRawIgt) {
        if (s_runActive && !finished) {
            const uint32_t prevLrt = g_srIgt.load(std::memory_order_relaxed);
            const uint32_t prevIgt = g_srGameIgt.load(std::memory_order_relaxed);
            CsvLine("reset", s_chapter != kNone ? s_chapter : 0u, prevLrt != kNone ? prevLrt : s_lastRawIgt,
                    prevIgt != kNone ? prevIgt : s_lastRawIgt, ActiveRtaMs(nowMs), kNone, s_lastRawIgt);
        }
        g_srRtaStartMs.store(0, std::memory_order_relaxed);
        g_srRtaEndMs.store(0, std::memory_order_relaxed);
        g_srPausedMs.store(0, std::memory_order_relaxed);
        g_srDoorPausedMs.store(0, std::memory_order_relaxed);
        g_srMenuPausedMs.store(0, std::memory_order_relaxed);
        g_srDoorPauseStartMs.store(0, std::memory_order_relaxed);
        g_srMenuPauseStartMs.store(0, std::memory_order_relaxed);
        g_srHostPauseBaseNs.store(0, std::memory_order_relaxed);
        g_srHostPausedAtEndMs.store(0, std::memory_order_relaxed);
        g_srPauseStartMs.store(0, std::memory_order_relaxed);
        g_srLastSplit.store(kNone, std::memory_order_relaxed);
        g_srLastChapter.store(kNone, std::memory_order_relaxed);
        s_chapter = kNone;
        s_igtBaseSec = 0;
        s_igtPausedMs = 0;
        s_frozenIgt = 0;
        s_pauseReason = 0;
        s_inDoorLoad = false;
        s_armedControl = false;
        s_ctrlFrames = 0;
        s_runActive = false;
        s_splitMain = 0;
        s_viewFrozen = false;
        resetR333State();
        {
            std::lock_guard<std::mutex> lock(g_srPbMutex);
            g_srRunActiveFlag = false;
            ClearRunSplitsLocked();
        }
    }

    // Run start logic (only when no run is active; changing startMode mid-run applies to the next run).
    if (!s_runActive) {
        if (startMode == kSpeedrunStartNewGame) {
            g_srWaiting.store(false, std::memory_order_relaxed);
            if (s_chapter == kNone && rawIgt < 10u && chapter == 0u) {
                startNewRun(nowMs - static_cast<int64_t>(rawIgt) * 1000, 0u, 0u, rawIgt, rawIgt, rawIgt);
                CsvLine("start", 0, rawIgt, rawIgt, static_cast<int64_t>(rawIgt) * 1000, kNone, rawIgt);
                RT_LOGF(RT_TAG_RUNTIME, "speedrun: run started (new game, igt %u)\n", rawIgt);
            }
        } else if (startMode == kSpeedrunStartPlayerControl) {
            if (!s_armedControl && s_chapter == kNone && chapter == 0u && rawIgt < 10u) {
                s_armedControl = true;
                s_ctrlFrames = 0;
                RT_LOGF(RT_TAG_RUNTIME, "speedrun: armed for player control in r%03X (game_igt %u)\n", room, rawIgt);
            }
            if (s_armedControl) {
                if (chapter != 0u) {
                    s_armedControl = false;
                    s_ctrlFrames = 0;
                    g_srWaiting.store(false, std::memory_order_relaxed);
                } else if (room == 0x100u && hasControl) {
                    // Wait 4 consecutive retraces (~2 game frames) so the 1-frame gap between gameRoomInit
                    // and r100's opening cutscene does not fire before Leon actually gets control.
                    if (++s_ctrlFrames >= 4u) {
                        startNewRun(nowMs, rawIgt, 0u, 0u, 0u, rawIgt);
                        CsvLine("start", 0, 0u, 0u, 0, kNone, rawIgt);
                        RT_LOGF(RT_TAG_RUNTIME, "speedrun: run started (player control in r100, game_igt %u)\n",
                                rawIgt);
                    } else {
                        g_srWaiting.store(true, std::memory_order_relaxed);
                        g_srIgt.store(0u, std::memory_order_relaxed);
                        g_srGameIgt.store(0u, std::memory_order_relaxed);
                        g_srChapter.store(chapter, std::memory_order_relaxed);
                        s_lastRawIgt = rawIgt;
                        return;
                    }
                } else {
                    s_ctrlFrames = 0;
                    g_srWaiting.store(true, std::memory_order_relaxed);
                    g_srIgt.store(0u, std::memory_order_relaxed);
                    g_srGameIgt.store(0u, std::memory_order_relaxed);
                    g_srChapter.store(chapter, std::memory_order_relaxed);
                    s_lastRawIgt = rawIgt;
                    return;
                }
            } else {
                g_srWaiting.store(false, std::memory_order_relaxed);
            }
        } else { // kSpeedrunStartManual
            g_srWaiting.store(true, std::memory_order_relaxed);
            g_srIgt.store(0u, std::memory_order_relaxed);
            g_srGameIgt.store(0u, std::memory_order_relaxed);
            g_srChapter.store(chapter, std::memory_order_relaxed);
            s_lastRawIgt = rawIgt;
            return;
        }
    }

    const uint32_t shownLrt = computeGameClock(pauseLrt);
    const uint32_t shownIgt = computeGameClock(pauseIgt);
    const int64_t curRtaMs = ActiveRtaMs(nowMs);
    const uint32_t mainTotal = mainClock == kSpeedrunMainIgt ? shownIgt
                             : mainClock == kSpeedrunMainRta ? static_cast<uint32_t>(std::max<int64_t>(0, curRtaMs) / 1000)
                                                             : shownLrt;

    if (s_chapter == kNone) {
        s_chapter = chapter;
        if (!s_runActive) {
            s_splitIgt = shownLrt;
            s_splitMain = mainTotal;
        }
    } else if (chapter == s_chapter + 1u) {
        const uint32_t splitLrt = shownLrt >= s_splitIgt ? (shownLrt - s_splitIgt) : 0u;
        const uint32_t splitMain = mainTotal >= s_splitMain ? (mainTotal - s_splitMain) : 0u;
        CsvLine("split", s_chapter, shownLrt, shownIgt, curRtaMs, splitLrt, rawIgt);
        char label[8];
        ChapterLabel(s_chapter, label, sizeof(label));
        RT_LOGF(RT_TAG_RUNTIME, "speedrun: %s done in %u s (lrt %u, igt %u, rta %.1f s, game_igt %u)\n", label,
                splitLrt, shownLrt, shownIgt, curRtaMs / 1000.0, rawIgt);
        g_srLastSplit.store(splitMain, std::memory_order_relaxed);
        g_srLastChapter.store(s_chapter, std::memory_order_relaxed);
        if (s_runActive) RecordSplitPb(s_chapter, mainTotal, splitMain, false);
        s_splitIgt = shownLrt;
        s_splitMain = mainTotal;
        s_chapter = chapter;
        if (chapter >= 18u && endPoint == kSpeedrunEndChapter18 && s_runActive &&
            g_srRtaEndMs.load(std::memory_order_relaxed) == 0) {
            finishRun("chapter 5-4 end", shownLrt, shownIgt);
        }
    } else if (chapter != s_chapter) {
        s_chapter = chapter;  // a loaded save
        s_splitIgt = shownLrt;
        s_splitMain = mainTotal;
    }
    s_lastRawIgt = rawIgt;
    if (!finishedNow && !s_viewFrozen && g_srRtaEndMs.load(std::memory_order_relaxed) == 0) {
        g_srIgt.store(shownLrt, std::memory_order_relaxed);
        g_srGameIgt.store(shownIgt, std::memory_order_relaxed);
    }
    g_srChapter.store(chapter, std::memory_order_relaxed);
    // Every minute: the raw fields, to check the offsets against the game's own clock.
    if (++s_logCount % 3600u == 1u) {
        RT_LOGF(RT_TAG_RUNTIME,
                "speedrun: lrt %u, igt %u (game_igt %u, play_time %u, game_start_time %u, now %u, paused %.1f s), chapter %u\n",
                shownLrt, shownIgt, rawIgt, played, start, nowSec,
                g_srPausedMs.load(std::memory_order_relaxed) / 1000.0, chapter);
    }
}

} // namespace

} // namespace GameTweaks

// C_MTXPerspective (SDK mtx44.c), done natively so the game camera's call can be widened for
// Camera Distance (fovY) and Real Widescreen (aspect, Hor+ adapted from CubeEvil4 0214).
extern "C" void MtxPerspective_HLE_801825c4(CpuContext* ctx) {
    constexpr uint32_t kExamineProjReturn = 0x800FAFD8u;
    constexpr uint32_t kTexRenderProjReturn = 0x8015BA78u;
    constexpr uint32_t kTitleCameraProjReturn = 0x8015CA34u;
    const uint32_t m = ctx->gpr[3];
    const uint32_t lr = ctx->lr;
    float fovY = static_cast<float>(ctx->fpr[1].d);
    const float origAspect = static_cast<float>(ctx->fpr[2].d);
    float aspect = origAspect;
    const float n = static_cast<float>(ctx->fpr[3].d);
    const float f = static_cast<float>(ctx->fpr[4].d);
    if (lr == GameTweaks::kCameraMoveProjectionReturn) fovY = GameTweaks::CameraFovy(m, fovY);
    if (std::fabs(origAspect - (4.0f / 3.0f)) < 0.01f) {
        if (lr == GameTweaks::kCameraMoveProjectionReturn || lr == kTitleCameraProjReturn ||
            lr == kTexRenderProjReturn) {
            aspect = GameTweaks::WideAspectForCamera();
        } else if (lr == kExamineProjReturn) {
            aspect = GameTweaks::CameraProjAspect();
        }
    }
    if (GameTweaks::LogOrthoEnabled()) {
        static uint32_t s_seenLr[16]{};
        static uint8_t s_seenWide[16]{};
        static int s_seenCount = 0;
        const uint8_t widened = aspect > 1.3334f ? 1u : 0u;
        bool known = false;
        for (int i = 0; i < s_seenCount; ++i) {
            if (s_seenLr[i] == lr && s_seenWide[i] == widened) {
                known = true;
                break;
            }
        }
        if (!known && s_seenCount < 16) {
            s_seenLr[s_seenCount] = lr;
            s_seenWide[s_seenCount] = widened;
            ++s_seenCount;
            RT_LOGF(RT_TAG_RUNTIME,
                    "ortho: C_MTXPerspective lr=%08X dst=%08X fov=%.2f aspect %.4f -> %.4f (near=%.2f far=%.1f)\n",
                    lr, m, fovY, origAspect, aspect, n, f);
        }
    }
    const float cot = 1.0f / std::tan(fovY * 0.5f * 0.01745329252f);
    const float tmp = 1.0f / (f - n);
    const float v[16] = {cot / aspect, 0.0f, 0.0f, 0.0f, 0.0f, cot, 0.0f, 0.0f,
                         0.0f, 0.0f, -n * tmp, -(f * n) * tmp, 0.0f, 0.0f, -1.0f, 0.0f};
    for (int i = 0; i < 16; ++i) Memory::Write32(m + 4u * i, GameTweaks::BitsOf(v[i]));
}
PPC_NATIVE_OVERRIDE_VOID(801825C4, MtxPerspective_HLE_801825c4, (CpuContext* ctx), (ctx));

// C_MTXLightPerspective (0x80182388): the 12 screen-copy / shimmer / refraction / mirror callers
// pass 4/3 (while the 3 shadow callers pass 1.0). Match pG->Camera.ProjMat's widened aspect.
extern "C" void func_80182388(CpuContext* ctx);
extern "C" void MtxLightPerspective_80182388(CpuContext* ctx) {
    const float aspect = static_cast<float>(ctx->fpr[2].d);
    if (GameTweaks::RealWideActive() && std::fabs(aspect - (4.0f / 3.0f)) < 0.01f) {
        const float wide = GameTweaks::CameraProjAspect();
        if (wide > 1.3334f) ctx->fpr[2].d = static_cast<double>(wide);
    }
    func_80182388(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x80182388, MtxLightPerspective_80182388, "MtxLightPerspective_80182388");

// C_MTXOrtho (0x801826B0): narrow messageCamera (mes.cpp, func_8010FE8C: 0..448, 0..512, 0..-100)
// horizontally around 256 so 2D text keeps its 16:9 shape and aligns with IDSystem 3D HUD icons.
extern "C" void func_801826B0(CpuContext* ctx);
extern "C" void MtxOrtho_801826B0(CpuContext* ctx) {
    const float t = static_cast<float>(ctx->fpr[1].d);
    const float b = static_cast<float>(ctx->fpr[2].d);
    const float l = static_cast<float>(ctx->fpr[3].d);
    const float r = static_cast<float>(ctx->fpr[4].d);
    const float n = static_cast<float>(ctx->fpr[5].d);
    const float f = static_cast<float>(ctx->fpr[6].d);
    const bool isMessageCam = t == 0.0f && (b == 448.0f || b == 384.0f) && l == 0.0f && r == 512.0f &&
                              n == 0.0f && f == -100.0f;
    if (isMessageCam && GameTweaks::RealWideActive()) {
        const float camAspect = GameTweaks::CameraProjAspect();
        if (camAspect > 1.3334f) {
            const float half = r * 0.5f;
            const float wider = half * (camAspect / (4.0f / 3.0f));
            ctx->fpr[3].d = static_cast<double>(half - wider);
            ctx->fpr[4].d = static_cast<double>(half + wider);
            if (GameTweaks::LogOrthoEnabled()) {
                static float s_loggedAspect = 0.0f;
                if (std::fabs(camAspect - s_loggedAspect) > 1e-3f) {
                    s_loggedAspect = camAspect;
                    RT_LOGF(RT_TAG_RUNTIME, "ortho: messageCamera narrowed [%.1f..%.1f] for aspect %.4f\n",
                            half - wider, half + wider, camAspect);
                }
            }
        }
    }
    func_801826B0(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x801826B0, MtxOrtho_801826B0, "MtxOrtho_801826B0");

// VIEW::move (0x8016B418) and VIEW::initPerspective (0x8016B4A0): widen the culling frustum to
// match Real Widescreen so objects at the left and right edges are not culled early.
namespace {
float g_lastViewAspect = 4.0f / 3.0f;
} // namespace

extern "C" void func_8016B418(CpuContext* ctx);
extern "C" void ViewMove_8016B418(CpuContext* ctx) {
    const float target = GameTweaks::WideAspectForCamera();
    const uint32_t view = ctx->gpr[3];
    if (std::fabs(target - g_lastViewAspect) > 1e-4f && Memory::Contains(view, 32)) {
        // Invalidate _old_fovy (view + 24) so VIEW::move immediately calls VIEW::initPerspective.
        Memory::TryWrite32(view + 24u, GameTweaks::BitsOf(-1.0f));
    }
    func_8016B418(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x8016B418, ViewMove_8016B418, "ViewMove_8016B418");

extern "C" void func_8016B4A0(CpuContext* ctx);
extern "C" void ViewInitPerspective_8016B4A0(CpuContext* ctx) {
    const float aspect = static_cast<float>(ctx->fpr[2].d);
    if (std::fabs(aspect - (4.0f / 3.0f)) < 0.01f) {
        const float target = GameTweaks::WideAspectForCamera();
        ctx->fpr[2].d = static_cast<double>(target);
        g_lastViewAspect = target;
        if (GameTweaks::LogOrthoEnabled()) {
            static float s_logged = 0.0f;
            if (std::fabs(target - s_logged) > 1e-3f) {
                s_logged = target;
                RT_LOGF(RT_TAG_RUNTIME, "ortho: VIEW::initPerspective aspect -> %.4f\n", target);
            }
        }
    }
    func_8016B4A0(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x8016B4A0, ViewInitPerspective_8016B4A0, "ViewInitPerspective_8016B4A0");

// IDSystem::drawUnit (0x8010D254): place the life gauge tree (IDC_LIFE_METER = 33, unit 0) into the
// bottom-right corner of the widened picture with a 4% margin (adapted from CubeEvil4 0215).
// On Wii, ID_UNIT fields from 0x6C onward sit +0x0C further than GC (pParent +0x68, pos0 +0x94,
// stride 0x144); IDSystem::m_scrn_mat is at 0x80332158.
extern "C" void func_8010D254(CpuContext* ctx);
extern "C" void IdDrawUnit_8010D254(CpuContext* ctx) {
    static const bool s_hudCorner = [] {
        const char* e = std::getenv("RE4_HUD_CORNER");
        return !(e != nullptr && e[0] == '0');
    }();
    constexpr uint32_t kIdScrnMatAddr = 0x80332158u;
    constexpr uint32_t kIdUnitStride = 0x144u;
    constexpr uint8_t kIdcLifeMeter = 33u;
    const float camAspect = GameTweaks::CameraProjAspect();
    bool shifted = false;
    uint32_t savedX = 0, savedY = 0;
    if (s_hudCorner && GameTweaks::RealWideActive() && camAspect > 1.3334f) {
        uint32_t root = ctx->gpr[3];
        for (int depth = 0; depth < 16 && GameTweaks::GuestPointer(root); ++depth) {
            uint32_t parent = 0;
            if (!Memory::TryRead32(root + 0x68u, parent) || parent == 0u) break;
            root = parent;
        }
        uint32_t hdr0 = 0, hdr1 = 0, rootParent = 1;
        if (GameTweaks::GuestPointer(root) && Memory::TryRead32(root, hdr0) &&
            Memory::TryRead32(root + 4u, hdr1) && Memory::TryRead32(root + 0x68u, rootParent) &&
            rootParent == 0u) {
            const uint8_t classNo = static_cast<uint8_t>((hdr0 >> 8) & 0xFFu);
            const uint8_t markNo = static_cast<uint8_t>(hdr0 & 0xFFu);
            const uint8_t levelNo = static_cast<uint8_t>((hdr1 >> 16) & 0xFFu);
            if (classNo == kIdcLifeMeter && markNo == 0u && levelNo == 0u) {
                const float ax = GameTweaks::ReadFloatAt(root + 0x94u, 217.0f);
                const float ay = GameTweaks::ReadFloatAt(root + 0x98u, -130.0f);
                // Check partner ring (unit 1 immediately after unit 0 in IDSystem's unit array).
                float ringRight = 91.0f;
                uint32_t pHdr = 0;
                if (Memory::TryRead32(root + kIdUnitStride, pHdr)) {
                    const uint8_t pFlag = static_cast<uint8_t>((pHdr >> 24) & 0xFFu);
                    const uint8_t pClass = static_cast<uint8_t>((pHdr >> 8) & 0xFFu);
                    const uint8_t pMark = static_cast<uint8_t>(pHdr & 0xFFu);
                    if (pClass == kIdcLifeMeter && pMark == 1u && pFlag != 0xFFu && (pFlag & 8u) != 0u) {
                        ringRight = 96.0f;
                    }
                }
                const float side = 240.0f * camAspect;
                const float low = -180.0f;   // (224 - 392) * 480 / 448
                const float high = 180.0f;   // (224 - 56) * 480 / 448
                const float margin = 0.04f * (high - low);
                const float tx = side - margin - ringRight;
                const float ty = low + margin + 46.0f;
                if (Memory::TryRead32(kIdScrnMatAddr + 12u, savedX) &&
                    Memory::TryRead32(kIdScrnMatAddr + 28u, savedY)) {
                    const float curX = GameTweaks::FloatOf(savedX);
                    const float curY = GameTweaks::FloatOf(savedY);
                    Memory::TryWrite32(kIdScrnMatAddr + 12u, GameTweaks::BitsOf(curX + (tx - ax)));
                    Memory::TryWrite32(kIdScrnMatAddr + 28u, GameTweaks::BitsOf(curY + (ty - ay)));
                    shifted = true;
                }
            }
        }
    }
    func_8010D254(ctx);
    if (shifted) {
        Memory::TryWrite32(kIdScrnMatAddr + 12u, savedX);
        Memory::TryWrite32(kIdScrnMatAddr + 28u, savedY);
    }
}
REGISTER_NATIVE_FUNCTION_AS(0x8010D254, IdDrawUnit_8010D254, "IdDrawUnit_8010D254");

// C_MTXLookAt (SDK mtx.c), done natively so 60 FPS Lite can read the game camera's view matrix
// (and legacy RE4_CAMERA_DISTANCE_FOV=1 mode can raise the eye with its widened Fovy).
extern "C" void MtxLookAt_HLE_80182214(CpuContext* ctx) {
    const auto readVec = [](uint32_t a, float v[3]) {
        for (int i = 0; i < 3; ++i) {
            const uint32_t bits = Memory::Read32(a + 4u * i);
            std::memcpy(&v[i], &bits, sizeof(float));
        }
    };
    const uint32_t m = ctx->gpr[3];
    float eye[3], up[3], target[3];
    readVec(ctx->gpr[4], eye);
    readVec(ctx->gpr[5], up);
    readVec(ctx->gpr[6], target);
    // The first-person views (scope, binoculars: Status_flg 16, 21, 25) are checked again here, in case
    // their frame's projection did not come through CameraFovy and left the last widening behind.
    uint32_t pg = 0;
    const bool firstPerson = Memory::TryRead32(GameTweaks::kPGAddr, pg) && GameTweaks::GuestPointer(pg) &&
                             (GameTweaks::StatusBit(pg, 16) || GameTweaks::StatusBit(pg, 21) ||
                              GameTweaks::StatusBit(pg, 25) || GameTweaks::RifleAimed());
    if (ctx->lr == GameTweaks::kCameraMoveLookAtReturn && GameTweaks::g_cameraWidened > 1.0f && !firstPerson) {
        const float dx = eye[0] - target[0], dy = eye[1] - target[1], dz = eye[2] - target[2];
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        eye[1] += dist * (GameTweaks::g_cameraWidened - 1.0f) * 0.15f;
    }
    const auto normalize = [](float v[3]) {
        const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l > 0.0f) {
            for (int i = 0; i < 3; ++i) v[i] /= l;
        }
    };
    float look[3] = {eye[0] - target[0], eye[1] - target[1], eye[2] - target[2]};
    normalize(look);
    float right[3] = {up[1] * look[2] - up[2] * look[1], up[2] * look[0] - up[0] * look[2],
                      up[0] * look[1] - up[1] * look[0]};
    normalize(right);
    const float vup[3] = {look[1] * right[2] - look[2] * right[1], look[2] * right[0] - look[0] * right[2],
                          look[0] * right[1] - look[1] * right[0]};
    const float* rows[3] = {right, vup, look};
    float view[12];
    for (int r = 0; r < 3; ++r) {
        const float* v = rows[r];
        const float w = -(eye[0] * v[0] + eye[1] * v[1] + eye[2] * v[2]);
        const float out[4] = {v[0], v[1], v[2], w};
        for (int c = 0; c < 4; ++c) {
            Memory::Write32(m + 16u * r + 4u * c, GameTweaks::BitsOf(out[c]));
            view[r * 4 + c] = out[c];
        }
    }
    // 60 FPS Lite reprojects the frame's picture with the game camera's view (CameraMove's call).
    if (ctx->lr == GameTweaks::kCameraMoveLookAtReturn) aurora_set_scene_view(view);
}
PPC_NATIVE_OVERRIDE_VOID(80182214, MtxLookAt_HLE_80182214, (CpuContext* ctx), (ctx));

namespace GameTweaks {

void SetLaserColor(int preset) {
    g_laserColor.store(std::clamp(preset, 0, 3), std::memory_order_relaxed);
}

void SetCameraDistance(float k) {
    g_cameraDistance.store(std::isfinite(k) ? std::clamp(k, 1.0f, 3.0f) : 1.0f, std::memory_order_relaxed);
}

int LaserColor() {
    return g_laserColor.load(std::memory_order_relaxed);
}

float CameraDistance() {
    return g_cameraDistance.load(std::memory_order_relaxed);
}

void SetSpeedrunMode(bool on) {
    g_speedrun.store(on, std::memory_order_relaxed);
}

bool SpeedrunMode() {
    return g_speedrun.load(std::memory_order_relaxed);
}

namespace {
std::atomic<int> g_srCorner{1}, g_srSize{100}, g_srOpacity{40};
} // namespace

bool ClearSpeedrunSplits() {
    std::error_code ec;
    std::filesystem::remove(SplitCsvPath(), ec);
    RT_LOGF(RT_TAG_RUNTIME, "speedrun: speedrun.csv cleared%s\n", ec ? " (failed)" : "");
    return !ec;
}

bool ResetSpeedrunPb() {
    std::error_code ec;
    std::filesystem::remove(PbJsonPath(), ec);
    {
        std::lock_guard<std::mutex> lock(g_srPbMutex);
        g_srPbLoaded = true;
        g_srPbTotalSec = 0;
        for (uint32_t i = 0; i < kMainChapterCount; ++i) {
            g_srPbSplits[i] = kNone;
            g_srBestSegs[i] = kNone;
        }
        g_srPrevSegDeltaSec = 0;
        g_srPrevSegHasDelta = false;
        g_srPrevSegGold = false;
    }
    RT_LOGF(RT_TAG_RUNTIME, "speedrun: speedrun-pb.json cleared%s\n", ec ? " (failed)" : "");
    return !ec;
}

void SpeedrunChapterLabel(uint32_t chapter, char* out, size_t size) {
    ChapterLabel(chapter, out, size);
}

bool GetSpeedrunSnapshot(SpeedrunSnapshot& out) {
    if (!g_speedrun.load(std::memory_order_relaxed)) {
        out.active = false;
        return false;
    }
    out.active = true;
    out.waiting = g_srWaiting.load(std::memory_order_relaxed);
    out.paused = g_srPauseStartMs.load(std::memory_order_relaxed) != 0;
    out.finished = g_srRtaEndMs.load(std::memory_order_relaxed) != 0;
    out.lrtSec = g_srIgt.load(std::memory_order_relaxed);
    out.igtSec = g_srGameIgt.load(std::memory_order_relaxed);
    out.rtaMs = ActiveRtaMs(SteadyMs());
    out.chapter = g_srChapter.load(std::memory_order_relaxed);
    out.lastSplitSec = g_srLastSplit.load(std::memory_order_relaxed);
    out.lastSplitChapter = g_srLastChapter.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_srPbMutex);
    LoadPbLocked();
    out.runActive = g_srRunActiveFlag;
    out.prevSegDeltaSec = g_srPrevSegDeltaSec;
    out.prevSegHasDelta = g_srPrevSegHasDelta;
    out.prevSegGold = g_srPrevSegGold;
    out.pbTotalSec = g_srPbTotalSec;
    uint32_t sob = 0;
    bool anyBest = false;
    for (uint32_t i = 0; i < kMainChapterCount; ++i) {
        out.runSplits[i] = g_srRunSplits[i];
        out.runSegs[i] = g_srRunSegs[i];
        out.pbSplits[i] = g_srPbSplits[i];
        out.bestSegs[i] = g_srBestSegs[i];
        if (g_srBestSegs[i] != kNone) {
            sob += g_srBestSegs[i];
            anyBest = true;
        }
    }
    out.sumOfBestSec = sob;
    out.hasSumOfBest = anyBest;
    return true;
}

void SetSpeedrunOverlay(const SpeedrunOverlay& overlay) {
    g_srCorner.store(std::clamp(overlay.corner, 0, 3), std::memory_order_relaxed);
    g_srSize.store(std::clamp(overlay.sizePercent, 50, 300), std::memory_order_relaxed);
    g_srOpacity.store(std::clamp(overlay.opacityPercent, 0, 100), std::memory_order_relaxed);
    g_srShows.store(overlay.shows & 63u, std::memory_order_relaxed);
    g_srPauses.store(overlay.pauses & kSpeedrunPauseDefault, std::memory_order_relaxed);
    g_srPausesIgt.store(overlay.pausesIgt & kSpeedrunPauseDefault, std::memory_order_relaxed);
    g_srPausesRta.store(overlay.pausesRta & kSpeedrunPauseDefault, std::memory_order_relaxed);
    g_srStartMode.store(std::clamp(overlay.startMode, kSpeedrunStartNewGame, kSpeedrunStartManual),
                        std::memory_order_relaxed);
    g_srEndPoint.store(std::clamp(overlay.endPoint, kSpeedrunEndJetskiCutsceneEnd, kSpeedrunEndChapter18),
                       std::memory_order_relaxed);
    g_srLayout.store(std::clamp(overlay.layout, kSpeedrunLayoutCompact, kSpeedrunLayoutLiveSplit),
                     std::memory_order_relaxed);
    g_srMainClock.store(std::clamp(overlay.mainClock, kSpeedrunMainLrt, kSpeedrunMainRta),
                        std::memory_order_relaxed);
    g_srComponents.store(overlay.components & kSpeedrunCompDefault, std::memory_order_relaxed);
    g_srSplitRows.store(std::clamp(overlay.splitRows, 3, static_cast<int>(kMainChapterCount)),
                        std::memory_order_relaxed);
    g_srColorPreset.store(std::clamp(overlay.colorPreset, kSpeedrunColorClassic, kSpeedrunColorContrast),
                          std::memory_order_relaxed);
    g_srOffsetX.store(std::clamp(overlay.offsetX, -200, 200), std::memory_order_relaxed);
    g_srOffsetY.store(std::clamp(overlay.offsetY, -200, 200), std::memory_order_relaxed);
    g_srMargin.store(std::clamp(overlay.margin, 0, 40), std::memory_order_relaxed);
}

SpeedrunOverlay SpeedrunOverlaySettings() {
    SpeedrunOverlay overlay;
    overlay.corner = g_srCorner.load(std::memory_order_relaxed);
    overlay.sizePercent = g_srSize.load(std::memory_order_relaxed);
    overlay.opacityPercent = g_srOpacity.load(std::memory_order_relaxed);
    overlay.shows = g_srShows.load(std::memory_order_relaxed);
    overlay.pauses = g_srPauses.load(std::memory_order_relaxed);
    overlay.pausesIgt = g_srPausesIgt.load(std::memory_order_relaxed);
    overlay.pausesRta = g_srPausesRta.load(std::memory_order_relaxed);
    overlay.startMode = g_srStartMode.load(std::memory_order_relaxed);
    overlay.endPoint = g_srEndPoint.load(std::memory_order_relaxed);
    overlay.layout = g_srLayout.load(std::memory_order_relaxed);
    overlay.mainClock = g_srMainClock.load(std::memory_order_relaxed);
    overlay.components = g_srComponents.load(std::memory_order_relaxed);
    overlay.splitRows = g_srSplitRows.load(std::memory_order_relaxed);
    overlay.colorPreset = g_srColorPreset.load(std::memory_order_relaxed);
    overlay.offsetX = g_srOffsetX.load(std::memory_order_relaxed);
    overlay.offsetY = g_srOffsetY.load(std::memory_order_relaxed);
    overlay.margin = g_srMargin.load(std::memory_order_relaxed);
    return overlay;
}

void SetSpeedrunRules(uint32_t pauses, int startMode) {
    g_srPauses.store(pauses & kSpeedrunPauseDefault, std::memory_order_relaxed);
    g_srStartMode.store(std::clamp(startMode, kSpeedrunStartNewGame, kSpeedrunStartManual),
                        std::memory_order_relaxed);
}

void StartSpeedrunTimer() {
    if (!g_speedrun.load(std::memory_order_relaxed)) return;
    g_srManualResetReq.store(false, std::memory_order_relaxed);
    g_srManualStartReq.store(true, std::memory_order_relaxed);
}

void ResetSpeedrunTimer() {
    if (!g_speedrun.load(std::memory_order_relaxed)) return;
    g_srManualStartReq.store(false, std::memory_order_relaxed);
    g_srManualResetReq.store(true, std::memory_order_relaxed);
}

bool SpeedrunTimerRunning() {
    return g_srRtaStartMs.load(std::memory_order_relaxed) != 0 && g_srRtaEndMs.load(std::memory_order_relaxed) == 0;
}

bool SpeedrunTimerPaused() {
    return g_srPauseStartMs.load(std::memory_order_relaxed) != 0;
}

// The top line holds the clocks (LRT, IGT, optional RTA), the bottom one the chapter and the last split,
// each part only when Settings > Speedrun shows it. An empty line stays empty.
bool SpeedrunLines(char* top, size_t topSize, char* bottom, size_t bottomSize) {
    if (!g_speedrun.load(std::memory_order_relaxed)) return false;
    const uint32_t shows = g_srShows.load(std::memory_order_relaxed);
    const uint32_t lrt = g_srIgt.load(std::memory_order_relaxed);
    const uint32_t igt = g_srGameIgt.load(std::memory_order_relaxed);
    const uint32_t chapter = g_srChapter.load(std::memory_order_relaxed);
    const bool waiting = g_srWaiting.load(std::memory_order_relaxed);
    const int64_t rtaMs = ActiveRtaMs(SteadyMs());
    char lrtText[16] = "--:--", igtText[16] = "--:--", rtaText[16] = "--:--";
    if (lrt != kNone) FormatTime(lrt, lrtText, sizeof(lrtText));
    if (igt != kNone) FormatTime(igt, igtText, sizeof(igtText));
    if (rtaMs >= 0) FormatTime(static_cast<uint32_t>(rtaMs / 1000), rtaText, sizeof(rtaText));
    else if (waiting) std::snprintf(rtaText, sizeof(rtaText), "0:00");
    const bool showLrt = (shows & kSpeedrunShowLrt) != 0;
    const bool showIgt = (shows & kSpeedrunShowIgt) != 0;
    const bool showRta = (shows & kSpeedrunShowRta) != 0;
    if (topSize > 0) top[0] = '\0';
    size_t pos = 0;
    const auto appendClock = [&](const char* name, const char* val) {
        if (topSize == 0 || pos >= topSize - 1) return;
        const int n = std::snprintf(top + pos, topSize - pos, "%s%s %s", pos > 0 ? "  " : "", name, val);
        if (n > 0) pos = std::min(topSize - 1, pos + static_cast<size_t>(n));
    };
    if (showLrt) appendClock("LRT", lrtText);
    if (showIgt) appendClock("IGT", igtText);
    if (showRta) appendClock("RTA", rtaText);
    char chapterText[16] = "";
    if ((shows & kSpeedrunShowChapter) != 0) {
        char label[8] = "--";
        if (chapter != kNone) ChapterLabel(chapter, label, sizeof(label));
        std::snprintf(chapterText, sizeof(chapterText), "Ch %s", label);
    }
    char splitText[32] = "";
    const uint32_t split = g_srLastSplit.load();
    const uint32_t splitChapter = g_srLastChapter.load();
    if ((shows & kSpeedrunShowSplit) != 0 && split != kNone && splitChapter != kNone) {
        char splitLabel[8], splitTime[16];
        ChapterLabel(splitChapter, splitLabel, sizeof(splitLabel));
        FormatTime(split, splitTime, sizeof(splitTime));
        std::snprintf(splitText, sizeof(splitText), "%s %s", splitLabel, splitTime);
    }
    std::snprintf(bottom, bottomSize, "%s%s%s", chapterText, chapterText[0] != '\0' && splitText[0] != '\0' ? "   " : "",
                  splitText);
    return true;
}

void SetRemoveBars(bool on) {
    g_removeBars.store(on, std::memory_order_relaxed);
}

bool MenuScreen() {
    return g_menuScreen.load(std::memory_order_relaxed);
}

bool RifleHold() {
    return g_rifleHold.load(std::memory_order_relaxed);
}

bool FramedScreen() {
    return g_framedScreen.load(std::memory_order_relaxed);
}

bool FramedBars() {
    return g_framedBars.load(std::memory_order_relaxed);
}

uint16_t CurrentRoom() {
    return g_room.load(std::memory_order_relaxed);
}

void NoteTitleMainMenu() {
    g_titleMainAt.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
}

namespace {
std::atomic<bool> g_autoRun{false};
std::atomic<bool> g_toggleAim{false};
std::atomic<float> g_aimSensitivity{1.0f};
} // namespace

void SetToggleAim(bool on) {
    g_toggleAim.store(on, std::memory_order_relaxed);
}

// Free play only (pG->Rno0 3, no menu or sub screen, no event STA_EVENT 19), and no prompt that asks
// for L or R (Cckpt.m_ActBttn.m_disp_flag 0x803295E5: 3 L+R, 9 L, 10 R; cheats.cpp Auto QTE): there
// the player's own presses go through, so a dodge or the castle's pillar run gets its trigger.
bool AimLatchAllowed() {
    // RE4_TOGGLE_AIM=1 (Windows tests).
    static const bool s_env = std::getenv("RE4_TOGGLE_AIM") != nullptr;
    if (!(s_env || g_toggleAim.load(std::memory_order_relaxed)) || MenuScreen()) return false;
    uint32_t pg = 0, gameRno = 0, disp = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || !Memory::TryRead32(pg + 0x20u, gameRno) ||
        (gameRno >> 24) != 3u || StatusBit(pg, 19) || !Memory::TryRead32(0x803295E4u, disp)) {
        return false;
    }
    const uint8_t prompt = static_cast<uint8_t>(disp >> 16);
    return prompt != 3u && prompt != 9u && prompt != 10u;
}

bool FreePlay(uint8_t* prompt) {
    if (MenuScreen()) return false;
    uint32_t pg = 0, gameRno = 0, disp = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || !Memory::TryRead32(pg + 0x20u, gameRno) ||
        (gameRno >> 24) != 3u || StatusBit(pg, 13) || StatusBit(pg, 14) || StatusBit(pg, 19) ||
        !Memory::TryRead32(0x803295E4u, disp)) {
        return false;
    }
    if (prompt != nullptr) *prompt = static_cast<uint8_t>(disp >> 16);
    return true;
}

void SetAimSensitivity(float scale) {
    g_aimSensitivity.store(std::isfinite(scale) ? std::clamp(scale, 0.25f, 6.0f) : 1.0f, std::memory_order_relaxed);
}

float AimStickScale() {
    // RE4_AIM_SENSITIVITY=<scale> (Windows tests).
    static const float s_env = [] {
        const char* e = std::getenv("RE4_AIM_SENSITIVITY");
        return e != nullptr ? std::strtof(e, nullptr) : 0.0f;
    }();
    const float scale = s_env > 0.0f ? s_env : g_aimSensitivity.load(std::memory_order_relaxed);
    return scale != 1.0f && PlayerAiming() ? scale : 1.0f;
}

bool PlayerAiming() {
    return PlayerAimingImpl();
}

bool EventRunning() {
    uint32_t pg = 0;
    return Memory::TryRead32(0x8043D580u, pg) && GuestPointer(pg) && StatusBit(pg, 76);
}

void SetAutoRun(bool on) {
    g_autoRun.store(on, std::memory_order_relaxed);
}

// Free play only (pG->Rno0 3: not the title, not the pause menu's Rno0 6), outside the sub screens and
// events (Status_flg 13, 14, 19, as MenuScreen plus STA_EVENT), with the player in routine 0 walking
// freely (r_no_1 footwork 0 .. turn 4, as the touch camera). B is cancel in every menu, so it must
// never be held there.
bool AutoRunActive() {
    // RE4_AUTO_RUN=1 (Windows tests).
    static const bool s_env = std::getenv("RE4_AUTO_RUN") != nullptr;
    if (!(s_env || g_autoRun.load(std::memory_order_relaxed)) || MenuScreen()) return false;
    uint32_t pg = 0, gameRno = 0, pl = 0, rno = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || !Memory::TryRead32(pg + 0x20u, gameRno) ||
        (gameRno >> 24) != 3u || StatusBit(pg, 13) || StatusBit(pg, 14) || StatusBit(pg, 19)) {
        return false;
    }
    if (!Memory::TryRead32(0x8043DEA0u, pl) || !GuestPointer(pl) || !Memory::TryRead32(pl + 0xFCu, rno)) return false;
    const bool active = (rno >> 24) == 0u && ((rno >> 16) & 0xFFu) <= 4u;
    // Logged on each change of routine / footwork, the first 16 (a walk 1 turning into a run 3 shows it works).
    static std::atomic<uint32_t> s_last{~0u};
    static std::atomic<int> s_lines{0};
    const uint32_t state = rno >> 16;
    if (s_last.exchange(state, std::memory_order_relaxed) != state &&
        s_lines.fetch_add(1, std::memory_order_relaxed) < 16) {
        RT_LOGF(RT_TAG_RUNTIME, "auto run: %s (routine %u/%u)\n", active ? "on" : "off", rno >> 24,
                (rno >> 16) & 0xFFu);
    }
    return active;
}

void SetReduceShadows(bool on) {
    g_reduceShadows.store(on, std::memory_order_relaxed);
}

void SetDrawDistance(float scale) {
    g_drawDistanceBits.store(BitsOf(std::clamp(scale, 0.1f, 1.0f)), std::memory_order_relaxed);
}

bool SkipBootPressesA() {
    return g_pressA.load(std::memory_order_relaxed);
}

void SetBrightness(int offset) {
    g_brightness.store(kBrightnessDefault + std::clamp(offset, -50, 50), std::memory_order_relaxed);
}

namespace {
void ApplyRoomJump();  // below, beside RequestRoomJump
} // namespace

void EnforceGameLanguageOnRetrace();

void OnRetrace() {
    EnforceGameLanguageOnRetrace();
    Minimap::OnRetrace();
    // The current room (pG +0x4FAC, room id in the high half) to the pipeline cache: it records the
    // pipelines each room draws, and when a room starts while the boot prewarm is still running (no shader
    // wait: PowerVR, OpenGL), that room's shaders compile first.
    {
        uint32_t pG = 0, roomWord = 0;
        if (Memory::TryRead32(0x8043D580u, pG) && Memory::Contains(pG + 0x4FACu, 4u) &&
            Memory::TryRead32(pG + 0x4FACu, roomWord)) {
            aurora_set_pipeline_room(roomWord >> 16);
        }
    }
    // Mouse aim at full speed at once. PlWepLockCtrl (Wii 0x8013B004, GC pl_wep.cpp) multiplies the stick
    // by repCtr (sdata 0x8043E274), which counts 0..7 over the frames the stick stays pushed and drops to
    // 0 when it is let go. The mouse's stick falls back to 0 between its reports, so every move started
    // slow again: aim felt heavy and late (1.1 report, Xiaomi Mali-G610, BT mouse). Held at 7 while the
    // mouse aims, the sight's speed follows the mouse's.
    if (VirtualRemote::MouseAiming()) {
        constexpr uint32_t kAimRepCtr = 0x8043E274u;
        Memory::TryWrite32(kAimRepCtr, 0x40E00000u);  // 7.0f
    }
    // The game's Aim option in the log, for touch / gyro aim reports.
    static int s_aimReversed = -1;
    static uint32_t s_aimCheck = 0;
    if (++s_aimCheck % 60 == 0) {
        const int reversed = AimReversed() ? 1 : 0;
        if (reversed != s_aimReversed) {
            s_aimReversed = reversed;
            RT_LOGF(RT_TAG_RUNTIME, "game aim option: %s\n", reversed ? "reverse" : "normal");
        }
    }
    static const bool s_camLogFov = std::getenv("RE4_CAMERA_LOG") != nullptr;
    if (s_camLogFov && (LookThroughView() || BinocularView())) {
        static uint32_t s_scopeTick = 0;
        if (++s_scopeTick % 5u == 0u) {
            uint32_t pg = 0, fovBits = 0;
            float fov = 0.0f;
            if (Memory::TryRead32(kPGAddr, pg) && GuestPointer(pg) &&
                Memory::TryRead32(pg + kCameraFovyOffset, fovBits)) {
                fov = FloatOf(fovBits);
            }
            RT_LOGF(RT_TAG_RUNTIME, "camlog-scope: tick=%u fov=%.2f lookThrough=%d bino=%d\n",
                    s_scopeTick, fov, LookThroughView() ? 1 : 0, BinocularView() ? 1 : 0);
        }
    }
    DumpMem1();
    ApplySkipBoot();
    ApplyBrightness();
    ApplyReduceShadows();
    ApplyEspOff();
    ApplyDrawDistance();
    UpdateSpeedrun();
    // RE4_LASER_COLOR=0..3, RE4_CAMERA_DISTANCE=1..3 and RE4_SPEEDRUN=0/1 (Windows tests): the Display options.
    static const bool s_displayEnv = [] {
        if (const char* e = std::getenv("RE4_LASER_COLOR")) SetLaserColor(std::atoi(e));
        if (const char* e = std::getenv("RE4_CAMERA_DISTANCE")) SetCameraDistance(std::strtof(e, nullptr));
        if (const char* e = std::getenv("RE4_SPEEDRUN")) SetSpeedrunMode(std::atoi(e) != 0);
        return true;
    }();
    (void)s_displayEnv;
    ApplyLaserColor();
    // RE4_NO_BARS=1 (Windows tests): Fill Screen without the letterbox.
    static const bool s_noBarsEnv = [] {
        const char* e = std::getenv("RE4_NO_BARS");
        return e && *e == '1';
    }();
    if (s_noBarsEnv) g_removeBars.store(true, std::memory_order_relaxed);
    UpdateMenuScreen();
    ApplyBars();
    RoomShaderWarmup();
    // RE4_ROOM_JUMP=<room hex>,<point>,<x>,<y>,<z>,<angle> (Windows tests): Stage Select once, at the
    // first free play (values from debug/roominfo.dat).
    static bool s_envJump = [] {
        const char* e = std::getenv("RE4_ROOM_JUMP");
        unsigned room = 0, point = 0;
        float x = 0, y = 0, z = 0, a = 0;
        if (e && std::sscanf(e, "%x,%u,%f,%f,%f,%f", &room, &point, &x, &y, &z, &a) == 6) {
            RequestRoomJump(static_cast<uint16_t>(room), static_cast<uint8_t>(point), x, y, z, a);
        }
        return true;
    }();
    (void)s_envJump;
    ApplyRoomJump();
    // RE4_DRAW_TRACE_AT=<retrace> (research, with AURORA_PVR_DIAG=1): aurora's one-frame draw trace.
    static const uint32_t traceAt = [] {
        const char* e = std::getenv("RE4_DRAW_TRACE_AT");
        return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 10)) : 0u;
    }();
    static uint32_t s_traceRetrace = 0;
    if (traceAt != 0 && ++s_traceRetrace == traceAt) {
        aurora_request_draw_trace(0);
    }
    // RE4_TEST_BLUR=<rate> (research): filter00's blur feedback alpha (blur_rate, r13-0x7738) every
    // retrace, so the room-light blur of Del Lago can be looked at in r100.
    static const int testBlur = [] {
        const char* e = std::getenv("RE4_TEST_BLUR");
        return e ? static_cast<int>(std::strtol(e, nullptr, 0)) : -1;
    }();
    if (testBlur >= 0) {
        uint32_t word = 0;
        if (Memory::TryRead32(0x8043D2E8u, word)) {
            Memory::TryWrite32(0x8043D2E8u, (word & 0x00FFFFFFu) | (static_cast<uint32_t>(testBlur & 0xFF) << 24));
        }
    }
    // RE4_LOG_ROCK_SPRINT=1 (test-only): log boulder chase sprint/dodge QTE state once per retrace.
    static const int s_logRock = [] {
        const char* e = std::getenv("RE4_LOG_ROCK_SPRINT");
        return (e && *e) ? std::atoi(e) : 0;
    }();
    if (s_logRock > 0) {
        static uint32_t s_rockFrame = 0;
        static uint32_t s_emiDumpedPtr = 0;
        ++s_rockFrame;
        uint32_t actWord = 0, pg = 0, rno = 0, pl = 0, mode = 0;
        Memory::TryRead32(0x803295E4u, actWord);
        const uint8_t disp = static_cast<uint8_t>(actWord >> 16);
        Memory::TryRead32(0x8043D580u, pg);
        if (GuestPointer(pg)) {
            uint32_t rw = 0, emi = 0, rnoW = 0;
            Memory::TryRead32(pg + 0x4FACu, rw);
            Memory::TryRead32(pg + 0x20u, rnoW);
            const uint16_t curRoom = static_cast<uint16_t>(rw >> 16);
            if ((rnoW >> 24) == 3u && curRoom != 0 && Memory::TryRead32(pg + 0x4F30u, emi) && GuestPointer(emi) &&
                emi != s_emiDumpedPtr) {
                uint32_t ecnt = 0;
                if (Memory::TryRead32(emi, ecnt) && ecnt > 0 && ecnt < 256u) {
                    s_emiDumpedPtr = emi;
                    for (uint32_t i = 0; i < ecnt; ++i) {
                        const uint32_t base = emi + 8u + i * 0x40u;
                        uint32_t w0 = 0;
                        if (Memory::TryRead32(base, w0)) {
                            const uint8_t et = static_cast<uint8_t>(w0 >> 24);
                            if (et == 6u || et == 8u) {
                                RT_LOGF(RT_TAG_RUNTIME, "[rock-emi] room=%03x emi=%08x idx=%u et=%u pos=(%.0f,%.0f,%.0f)\n",
                                        curRoom, emi, i, et, ReadFloatAt(base + 4u, 0.0f), ReadFloatAt(base + 8u, 0.0f),
                                        ReadFloatAt(base + 12u, 0.0f));
                            }
                        }
                    }
                }
            }
        }
        if (disp == 2u || disp == 3u || disp == 4u || (s_logRock >= 2 && (s_rockFrame % 30u) == 0u)) {
            if (GuestPointer(pg)) Memory::TryRead32(pg + 0x20u, rno);
            Memory::TryRead32(0x8043DEA0u, pl);
            Memory::TryRead32(0x8043E1FCu, mode);
            uint32_t onHi = 0, onLo = 0, trgHi = 0, trgLo = 0;
            Memory::TryRead32(0x80332E80u + 0x00u, onHi);
            Memory::TryRead32(0x80332E80u + 0x04u, onLo);
            Memory::TryRead32(0x80332E80u + 0x18u, trgHi);
            Memory::TryRead32(0x80332E80u + 0x1Cu, trgLo);
            uint32_t spd = 0, cnt = 0, lvlWord = 0, roomWord = 0;
            if (GuestPointer(pl)) {
                Memory::TryRead32(pl + 0x404u, spd);
                Memory::TryRead32(pl + 0x414u, cnt);
            }
            if (GuestPointer(pg)) {
                Memory::TryRead32(pg + 0x4F98u, lvlWord);
                Memory::TryRead32(pg + 0x4FACu, roomWord);
            }
            const uint8_t lvl = static_cast<uint8_t>(lvlWord >> 24);
            const uint16_t room = static_cast<uint16_t>(roomWord >> 16);
            RT_LOGF(RT_TAG_RUNTIME,
                    "[rock-sprint] f=%u room=%03x disp=%u rno0=%u menu=%d mode=%u on=%08x:%08x trg=%08x:%08x spd=%d cnt=%d lvl=%u\n",
                    s_rockFrame, room, disp, rno >> 24, MenuScreen() ? 1 : 0, mode,
                    onHi, onLo, trgHi, trgLo, static_cast<int32_t>(spd), static_cast<int32_t>(cnt), lvl);
        }
    }
    // RE4_TEST_THERMO=<file> (research): while that file exists, Status_flg STA_THERMO_GRAPH (37: pG +
    // 0x5020, 0x04000000) every retrace, so the infrared scope's thermal pass shows without the scope.
    static const char* testThermo = std::getenv("RE4_TEST_THERMO");
    static uint32_t s_thermoPoll = 0;
    static bool s_thermoOn = false;
    if (testThermo != nullptr && (++s_thermoPoll % 30u) == 0u) {
        const bool on = std::filesystem::exists(testThermo);
        if (on != s_thermoOn) RT_LOGF(RT_TAG_RUNTIME, "test thermo: %s\n", on ? "on" : "off");
        s_thermoOn = on;
    }
    if (s_thermoOn) {
        uint32_t pg = 0, word = 0;
        if (Memory::TryRead32(0x8043D580u, pg) && GuestPointer(pg) && Memory::TryRead32(pg + 0x5020u, word)) {
            Memory::TryWrite32(pg + 0x5020u, word | 0x04000000u);
        }
    }
    // Infinite Health: cSubChar::damageCheck (pl_npc) sets r_no_0=1, m_Work0=7/9 on shotgun/rifle/
    // explosion hits (dmg.m_Wep 0xD/0x12/0x13) regardless of ashley_life, and move_R0_1 (r_no_1==2)
    // then directly zeroes pG->ashley_life (+0x4FB8) when the fall ends, bypassing LifeDownSet2.
    // Switching m_Work0 7->8 / 9->10 (the non-lethal knockback variants) lets Ashley get back up.
    static const bool s_ashleyInfFix = [] {
        const char* e = std::getenv("RE4_ASHLEY_INF_FIX");
        return e == nullptr || e[0] != '0';
    }();
    if (s_ashleyInfFix && Cheats::InfiniteHealth() && !SpeedrunMode()) {
        uint32_t pg = 0, sub = 0, rno = 0, work0 = 0;
        if (Memory::TryRead32(0x8043D580u, pg) && GuestPointer(pg) &&
            static_cast<int16_t>(Memory::Read16(pg + 0x4FB8u)) > 0 &&
            Memory::TryRead32(0x8043DEA4u, sub) && GuestPointer(sub) &&
            Memory::TryRead32(sub + 0xFCu, rno) && ((rno >> 24) & 0xFFu) == 1u &&
            Memory::TryRead32(sub + 0x534u, work0) && (work0 == 7u || work0 == 9u)) {
            const uint32_t next = work0 + 1u; // 7->8 (front get-up), 9->10 (back get-up)
            Memory::TryWrite32(sub + 0x534u, next);
            RT_LOGF(RT_TAG_OS, "cheats: infinite health: kept Ashley alive on lethal knockback (m_Work0 %u -> %u)\n",
                    work0, next);
        }
    }
#if !defined(__ANDROID__)
    // Windows test-only: RE4_TEST_ASHLEY_HIT=<wep hex> injects one cSubChar::dmg hit once Ashley is idle.
    static const int s_testAshleyHit = [] {
        const char* e = std::getenv("RE4_TEST_ASHLEY_HIT");
        return (e && *e) ? static_cast<int>(std::strtol(e, nullptr, 0)) : -1;
    }();
    static bool s_testAshleyFired = false;
    if (s_testAshleyHit >= 0 && !s_testAshleyFired) {
        uint32_t sub = 0, rno = 0;
        if (Memory::TryRead32(0x8043DEA4u, sub) && GuestPointer(sub) &&
            Memory::TryRead32(sub + 0xFCu, rno) && ((rno >> 24) & 0xFFu) == 0u && ((rno >> 16) & 0xFFu) >= 1u) {
            s_testAshleyFired = true;
            Memory::Write8(sub + 0x328u, 1u); // dmg.m_Flag = 1
            Memory::Write8(sub + 0x32Au, static_cast<uint8_t>(s_testAshleyHit)); // dmg.m_Wep
            Memory::TryWrite32(sub + 0x338u, BitsOf(100.0f)); // dmg.m_Dist = 100.0f (< 9e6)
            RT_LOGF(RT_TAG_RUNTIME, "[ashley-test] injected dmg.m_Wep=0x%02X on sub=0x%08X\n",
                    s_testAshleyHit, sub);
        }
    }
#endif
    // RE4_LOG_ASHLEY_LIFE=1 (test-only): watch pG->ashley_life (+0x4FB8) and pSUB state per retrace.
    static const bool s_logAshley = [] {
        const char* e = std::getenv("RE4_LOG_ASHLEY_LIFE");
        return e != nullptr && e[0] != '\0' && e[0] != '0';
    }();
    if (s_logAshley) {
        static int32_t s_prevLife = -99999;
        static uint32_t s_prevRno = 0xFFFFFFFFu;
        static int32_t s_prevWork0 = -99999;
        static uint32_t s_prevSub = 0u;
        uint32_t pg = 0, sub = 0;
        if (Memory::TryRead32(0x8043D580u, pg) && GuestPointer(pg)) {
            const auto life = static_cast<int16_t>(Memory::Read16(pg + 0x4FB8u));
            const auto maxLife = static_cast<int16_t>(Memory::Read16(pg + 0x4FBAu));
            Memory::TryRead32(0x8043DEA4u, sub);
            uint32_t rno = 0, work0 = 0;
            uint8_t dmgWep = 0, dmgFlag = 0;
            if (GuestPointer(sub)) {
                Memory::TryRead32(sub + 0xFCu, rno);
                Memory::TryRead32(sub + 0x534u, work0);
                dmgFlag = Memory::Read8(sub + 0x328u);
                dmgWep = Memory::Read8(sub + 0x32Au);
            }
            if (life != s_prevLife || rno != s_prevRno || static_cast<int32_t>(work0) != s_prevWork0 ||
                sub != s_prevSub) {
                RT_LOGF(RT_TAG_RUNTIME,
                        "[ashley-watch] life=%d/%d sub=0x%08X rno=%u/%u/%u/%u work0=%d dmgFlag=%u dmgWep=0x%02X inf=%d\n",
                        life, maxLife, sub, (rno >> 24) & 0xFFu, (rno >> 16) & 0xFFu, (rno >> 8) & 0xFFu,
                        rno & 0xFFu, static_cast<int32_t>(work0), dmgFlag, dmgWep, Cheats::InfiniteHealth() ? 1 : 0);
                s_prevLife = life;
                s_prevRno = rno;
                s_prevWork0 = static_cast<int32_t>(work0);
                s_prevSub = sub;
            }
        }
    }
    // RE4_DISP_FLG=<hex> (research): bits OR'd into pG->Disp_flg (+0x58, the GameCube's DPF_* display
    // switches, MSB first) every retrace.
    static const uint32_t dispFlg = [] {
        const char* e = std::getenv("RE4_DISP_FLG");
        return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u;
    }();
    // RE4_CAPTURE_AT=<retrace>[,<retrace>...] (research): the game's own frame to capture_<retrace>.bmp in
    // the working folder (aurora's frame capture, not a screen grab).
    static uint32_t retrace = 0;
    static const char* captureAt = std::getenv("RE4_CAPTURE_AT");
    ++retrace;
    if (captureAt != nullptr) {
        for (const char* c = captureAt; *c;) {
            char* end = nullptr;
            const unsigned long at = std::strtoul(c, &end, 10);
            if (end == c) break;
            if (at == retrace) {
                static std::string path;
                path = "capture_" + std::to_string(retrace) + ".bmp";
                aurora_request_frame_capture(0, path.c_str());
            }
            c = (*end == ',') ? end + 1 : end;
        }
    }
    // RE4_CAPTURE_WHILE=<file> (research): each time that file appears, one capture_<retrace>.bmp (at most
    // 200 a run), so a test script can capture the moment it drives.
    static const char* captureWhile = std::getenv("RE4_CAPTURE_WHILE");
    static bool s_captureWhileOn = false;
    static uint32_t s_captureWhileCount = 0;
    if (captureWhile != nullptr && retrace % 15u == 0u) {
        const bool on = std::filesystem::exists(captureWhile);
        const bool rising = on && !s_captureWhileOn;
        s_captureWhileOn = on;
        if (rising && s_captureWhileCount < 200u) {
            ++s_captureWhileCount;
            static std::string path;
            path = "capture_" + std::to_string(retrace) + ".bmp";
            aurora_request_frame_capture(0, path.c_str());
        }
    }
    // RE4_CAPTURE_RANGE=<from>:<to>[:<step>] (research): every step-th frame in that retrace range.
    static const auto captureRange = [] {
        struct R { unsigned long from = 0, to = 0, step = 1; } r;
        if (const char* e = std::getenv("RE4_CAPTURE_RANGE")) {
            std::sscanf(e, "%lu:%lu:%lu", &r.from, &r.to, &r.step);
            if (r.step == 0) r.step = 1;
        }
        return r;
    }();
    if (captureRange.to != 0 && retrace >= captureRange.from && retrace <= captureRange.to &&
        (retrace - captureRange.from) % captureRange.step == 0) {
        static std::string rangePath;
        rangePath = "capture_" + std::to_string(retrace) + ".bmp";
        aurora_request_frame_capture(0, rangePath.c_str());
    }
    // RE4_LOG_STATUS=1 (research): the retrace at which movie / event / cinesco / sub screen / title
    // Status_flg bits and the crop change, to place a capture range on a transition.
    static const bool logStatus = std::getenv("RE4_LOG_STATUS") != nullptr;
    if (logStatus) {
        uint32_t pg = 0, w0 = 0, w2 = 0;
        static uint32_t last = 0xFFFFFFFFu;
        if (Memory::TryRead32(0x8043D580u, pg) && GuestPointer(pg) && Memory::TryRead32(pg + 0x501Cu, w0) &&
            Memory::TryRead32(pg + 0x501Cu + 8u, w2)) {
            const uint32_t bits = (w0 & 0x15141000u) | ((w2 & 0x00088000u) >> 8) | (g_cropActive.load() ? 1u : 0u);
            if (bits != last) {
                RT_LOGF(RT_TAG_VI, "status: retrace %u Status_flg[0] %08X [2] %08X crop %d\n", retrace, w0, w2,
                        g_cropActive.load() ? 1 : 0);
                last = bits;
            }
        }
    }
    // RE4_DISP_FLG_AT=<retrace>: RE4_DISP_FLG only from that retrace on (a before / after pair in one run).
    static const unsigned long dispFrom = [] {
        const char* e = std::getenv("RE4_DISP_FLG_AT");
        return e ? std::strtoul(e, nullptr, 10) : 0ul;
    }();
    if (dispFlg != 0 && retrace >= dispFrom) {
        uint32_t pg = 0;
        if (Memory::TryRead32(0x8043D580u, pg) && (pg & 0xFE000000u) == 0x80000000u) {
            Memory::TryWrite32(pg + 0x58u, Memory::Read32(pg + 0x58u) | dispFlg);
        }
    }
}

namespace {
struct RoomJump {
    uint16_t room;
    uint8_t point;
    float x, y, z, angle;
    uint8_t part;
    bool refillLife;
};
std::mutex g_roomJumpMutex;
std::optional<RoomJump> g_roomJump;

uint32_t FloatBits(float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    return bits;
}

// The GameCube's roomJumpExec + CRoomInfo::setNextPos + roomJumpExit, on the Wii's pG (fields below
// 0x60 as on the GameCube, the save block from 0x4F90 = the GameCube's + 0x10). Message windows are
// not cleared (cMes); the room change resets them.
void ApplyRoomJump() {
    std::optional<RoomJump> jump;
    {
        std::lock_guard<std::mutex> lock(g_roomJumpMutex);
        if (!g_roomJump) return;
        jump = g_roomJump;
    }
    uint32_t pg = 0, rno = 0, ids = 0, life = 0, sys = 0, dbg = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || !Memory::TryRead32(pg + 0x20u, rno) ||
        (rno >> 24) != 3u || g_menuScreen.load(std::memory_order_relaxed)) {
        return;  // not in free play yet: keep it for a later retrace
    }
    {
        std::lock_guard<std::mutex> lock(g_roomJumpMutex);
        g_roomJump.reset();
    }
    Memory::TryWrite32(pg + 0x2Cu, FloatBits(jump->x));
    Memory::TryWrite32(pg + 0x30u, FloatBits(jump->y));
    Memory::TryWrite32(pg + 0x34u, FloatBits(jump->z));
    Memory::TryWrite32(pg + 0x38u, FloatBits(jump->angle));
    // RoomNo_next (+0x28) = room, Part_next (+0x2A) = part, keeping +0x2B.
    uint32_t next = 0;
    Memory::TryRead32(pg + 0x28u, next);
    Memory::TryWrite32(pg + 0x28u, (static_cast<uint32_t>(jump->room) << 16) |
                                       (static_cast<uint32_t>(jump->part) << 8) | (next & 0xFFu));
    // room_id (+0x4FAC) .. Part (+0x4FAE), JumpPoint (+0x4FAF); room_id_prev (+0x4FB0), Part_old (+0x4FB2).
    if (Memory::TryRead32(pg + 0x4FACu, ids)) {
        Memory::TryWrite32(pg + 0x4FACu, (ids & 0xFFFFFF00u) | jump->point);
        uint32_t prev = 0;
        Memory::TryRead32(pg + 0x4FB0u, prev);
        Memory::TryWrite32(pg + 0x4FB0u, (ids & 0xFFFF0000u) | (((ids >> 8) & 0xFFu) << 8) | (prev & 0xFFu));
    }
    // pl_life = pl_life_max (Stage Select; Play As keeps the life).
    if (jump->refillLife && Memory::TryRead32(pg + 0x4FB4u, life)) Memory::TryWrite32(pg + 0x4FB4u, (life & 0xFFFFu) | (life << 16));
    // Debug_flg[2] DBG_ROOMJMP (bit 64 = word 2, MSB), System_flg SYS_START_EVT_SKIP (25) off.
    if (Memory::TryRead32(pg + 0x68u, dbg)) Memory::TryWrite32(pg + 0x68u, dbg | 0x80000000u);
    if (Memory::TryRead32(pg + 0x54u, sys)) Memory::TryWrite32(pg + 0x54u, sys & ~(0x80000000u >> 25));
    // Rno0 = 4 (room change), Rno1..3 = 0.
    Memory::TryWrite32(pg + 0x20u, 0x04000000u);
    RT_LOGF(RT_TAG_OS, "stage select: room %03X point %u at (%.0f, %.0f, %.0f) angle %.2f\n", jump->room,
            jump->point, jump->x, jump->y, jump->z, jump->angle);
}
} // namespace

void RequestRoomJump(uint16_t room, uint8_t point, float x, float y, float z, float angle, uint8_t part,
                     bool refillLife) {
    if (SpeedrunMode()) {
        RT_LOGF(RT_TAG_RUNTIME, "stage select: off in Speedrun Mode\n");
        return;
    }
    std::lock_guard<std::mutex> lock(g_roomJumpMutex);
    g_roomJump = RoomJump{room, point, x, y, z, angle, part, refillLife};
}

uint32_t RetracesPerFrame() {
    // system_vcnt, the last byte of this word: SetSystemVcnt (0x8011558C) stores it at r13-0x687D.
    uint32_t word = 0;
    if (!Memory::TryRead32(0x8043E1A0u, word)) {
        return 2;
    }
    return std::clamp<uint32_t>(word & 0xFFu, 1u, 3u);
}

bool AimReversed() {
    // pSys (sdata 0x8043D584) points at the system save; Config_flg at +0x00, CFG_AIM_REVERSE is
    // flag 0 (0x80000000 >> 0), as cam_qfps / pl_wep test it.
    uint32_t pSys = 0, flags = 0;
    if (!Memory::TryRead32(0x8043D584u, pSys) || (pSys & 0xF0000000u) != 0x80000000u
        || !Memory::TryRead32(pSys, flags)) {
        return false;
    }
    return (flags & 0x80000000u) != 0;
}

bool BinocularView() {
    uint32_t pg = 0;
    return Memory::TryRead32(kPGAddr, pg) && GuestPointer(pg) && StatusBit(pg, 21);
}

bool LookThroughView() {
    uint32_t pg = 0;
    return Memory::TryRead32(kPGAddr, pg) && GuestPointer(pg) && StatusBit(pg, 16);
}

bool RifleInHand() {
    uint32_t pg = 0, wep = 0;
    if (!Memory::TryRead32(kPGAddr, pg) || !GuestPointer(pg) || !Memory::TryRead32(pg + 0x4FC0u, wep)) return false;
    const uint32_t no = wep >> 24;
    return no == 0x09u || no == 0x0Au || no == 0x28u || no == 0x2Fu;
}

bool RifleAimed() {
    constexpr uint32_t kPlayerPtrAddr = 0x8043DEA0u;  // pPL (r13 - 0x6B80)
    uint32_t pl = 0, rno = 0;
    return RifleInHand() && Memory::TryRead32(kPlayerPtrAddr, pl) && GuestPointer(pl) &&
           Memory::TryRead32(pl + 0xFCu, rno) && (rno >> 24) == 0u && ((rno >> 16) & 0xFFu) == 6u;
}

// Touch camera, Swipe (Settings > Controls): the finger drives the camera the game itself places.
// CameraQuasiFPS::calcDepressionRatio (Wii 0x80089E8C, r3 = CamCtrl.m_QuasiFPS) sets the shoulder
// camera's pitch ratio (+0x204, -1..1) from the sub stick (Key 0x80332E80 +3, / 59; flipped by the
// Aim option) and its yaw (+0x208, +-60 degrees) from +2, easing both back by 0.9 a frame when the
// stick is let go, so on its own the camera only peeks and swings back behind Leon. A horizontal swipe
// turns Leon instead (pPL ang.y, +0xA4), which turns the camera with him, and the finger's height holds
// the pitch, set after the game's own computation, and the camera is handed his new matrix so it
// swings behind him even when he turns on the spot. Only while he walks freely: routine 0 (move) with
// r_no_1 footwork 0, walk 1, back 2, run 3 or turn 4 (player.cpp's move table); aiming (6), the quick
// turn, ladders, events and the rest keep the game's camera.
namespace {
std::atomic<float> g_touchYaw{0.0f};
std::atomic<float> g_touchLookUp{0.0f};
std::atomic<bool> g_touchLookHeld{false};
constexpr uint32_t kPPLAddr = 0x8043DEA0u;  // pPL (r13 - 0x6B80)
constexpr float kPi = 3.14159265f;
} // namespace

void TouchLook(float yawDelta, float lookUp, bool held) {
    if (std::isfinite(yawDelta) && yawDelta != 0.0f) {
        float cur = g_touchYaw.load(std::memory_order_relaxed);
        while (!g_touchYaw.compare_exchange_weak(cur, cur + yawDelta, std::memory_order_relaxed)) {
        }
    }
    g_touchLookUp.store(std::isfinite(lookUp) ? std::clamp(lookUp, -1.0f, 1.0f) : 0.0f, std::memory_order_relaxed);
    g_touchLookHeld.store(held, std::memory_order_relaxed);
}

void ApplyTouchLook(uint32_t qfps) {
    // RE4_CAMERA_LOG=1 (Windows tests): log camera FOV, look-through state and QFPS yaw/pitch.
    static const bool s_camLog = std::getenv("RE4_CAMERA_LOG") != nullptr;
    if (s_camLog) {
        static uint32_t s_camTick = 0;
        ++s_camTick;
        uint32_t pg = 0, fovBits = 0, pitchBits = 0, yawBits = 0;
        float fov = 0.0f, pitch = 0.0f, yawDeg = 0.0f;
        if (Memory::TryRead32(qfps + 0x208u, yawBits)) yawDeg = FloatOf(yawBits) * (180.0f / kPi);
        if (std::fabs(yawDeg) > 0.05f || (s_camTick % 15u == 0u)) {
            if (Memory::TryRead32(kPGAddr, pg) && GuestPointer(pg) &&
                Memory::TryRead32(pg + kCameraFovyOffset, fovBits)) {
                fov = FloatOf(fovBits);
            }
            if (Memory::TryRead32(qfps + 0x204u, pitchBits)) pitch = FloatOf(pitchBits);
            RT_LOGF(RT_TAG_RUNTIME, "camlog: tick=%u fov=%.2f lookThrough=%d bino=%d qfpsYaw=%.2fdeg pitch=%.3f\n",
                    s_camTick, fov, LookThroughView() ? 1 : 0, BinocularView() ? 1 : 0, yawDeg, pitch);
        }
    }
    // RE4_TOUCH_LOOK_TEST=1 (Windows tests): a steady swipe, turning 0.02 rad a frame, looking half up.
    static const bool s_test = std::getenv("RE4_TOUCH_LOOK_TEST") != nullptr;
    if (s_test) TouchLook(0.02f, 0.5f, true);
    const float yaw = g_touchYaw.exchange(0.0f, std::memory_order_relaxed);
    const bool held = g_touchLookHeld.load(std::memory_order_relaxed);
    static int s_sync = 0;  // frames left to hand Leon's matrix to the camera (below)
    if (yaw == 0.0f && !held && s_sync == 0) return;
    uint32_t pl = 0, rno = 0;
    if (!Memory::TryRead32(kPPLAddr, pl) || !GuestPointer(pl) || !Memory::TryRead32(pl + 0xFCu, rno)) return;
    const bool free = (rno >> 24) == 0u && ((rno >> 16) & 0xFFu) <= 4u;
    static int s_free = -1;
    if (static_cast<int>(free) != s_free) {
        s_free = free;
        RT_LOGF(RT_TAG_RUNTIME, "touch look: %s (routine %u/%u)\n", free ? "on" : "off", rno >> 24,
                (rno >> 16) & 0xFFu);
    }
    if (!free) return;
    uint32_t bits = 0;
    if (yaw != 0.0f && Memory::TryRead32(pl + 0xA4u, bits)) {
        float a = FloatOf(bits) + yaw;
        if (std::isfinite(a)) {
            a = std::remainder(a, 2.0f * kPi);
            Memory::TryWrite32(pl + 0xA4u, BitsOf(a));
            s_sync = 3;
        }
    }
    // The camera stays behind Leon: cPlayer::move hands its matrix to the camera
    // (setPlayerLocation 0x8008A060, QFPS m_pl_mat +0x178) only when his position changed, so a
    // turn on the spot left the camera looking the old way. Copied here (pPL mat +0xC, 3x4 floats)
    // for a few frames after each turn; calcBaseMatrix reads it on the next frame.
    if (s_sync > 0) {
        --s_sync;
        for (uint32_t i = 0; i < 12; ++i) {
            uint32_t w = 0;
            if (!Memory::TryRead32(pl + 0xCu + 4u * i, w) || !Memory::TryWrite32(qfps + 0x178u + 4u * i, w)) break;
        }
    }
    // The pitch the way the finger is held. calcDepressionRatio (0x80089E8C..0x8008A05C) never reads the
    // Aim option (pSys), so the game's free camera ignores Reverse; this used to flip it for Reverse and a
    // drag up looked down (1.2 report: log 'game aim option: reverse'). Windows: +0.5 looks up.
    if (held && Memory::Contains(qfps + 0x204u, 4)) {
        const float up = g_touchLookUp.load(std::memory_order_relaxed);
        Memory::TryWrite32(qfps + 0x204u, BitsOf(up));
    }
}

namespace {
std::atomic<float> g_touchAimYaw{0.0f};
std::atomic<float> g_touchAimPitch{0.0f};
// When PlWepLockCtrl last ran (steady ms): deltas sent while it is not running (the scope, a menu, the
// first frame of aiming) are dropped instead of being saved up and applied as one jump later.
std::atomic<int64_t> g_touchAimLastApplyMs{0};

int64_t TouchAimNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
constexpr uint32_t kM3rAddr = 0x80327A34u;  // m3r (+0x00 current, +0x04 target, +0x08 step)

bool TouchAimDirectEnabled() {
    static const bool s_on = [] {
        const char* e = std::getenv("RE4_TOUCH_AIM_DIRECT");
        return e == nullptr || e[0] != '0';
    }();
    return s_on;
}
} // namespace

void TouchAimDelta(float yawDelta, float pitchDelta) {
    if (TouchAimNowMs() - g_touchAimLastApplyMs.load(std::memory_order_relaxed) > 200) return;
    if (std::isfinite(yawDelta) && yawDelta != 0.0f) {
        float cur = g_touchAimYaw.load(std::memory_order_relaxed);
        while (!g_touchAimYaw.compare_exchange_weak(cur, cur + yawDelta, std::memory_order_relaxed)) {
        }
    }
    if (std::isfinite(pitchDelta) && pitchDelta != 0.0f) {
        float cur = g_touchAimPitch.load(std::memory_order_relaxed);
        while (!g_touchAimPitch.compare_exchange_weak(cur, cur + pitchDelta, std::memory_order_relaxed)) {
        }
    }
}

void ApplyTouchAimDelta(uint32_t pl) {
    // Test-only: RE4_TOUCH_AIM_TEST=slow|fast injects equal total delta (0.60 rad yaw, 0.40 pitch)
    // over 20 frames (slow) vs 4 frames (fast) once aiming starts, logging start and end angles.
    static const int s_testMode = [] {
        const char* e = std::getenv("RE4_TOUCH_AIM_TEST");
        if (e == nullptr) return 0;
        if (std::strcmp(e, "slow") == 0) return 1;
        if (std::strcmp(e, "fast") == 0) return 2;
        return 0;
    }();
    static int s_testFrames = 0;
    static float s_testStartYaw = 0.0f, s_testStartPitch = 0.0f;
    if (s_testMode != 0 && GuestPointer(pl)) {
        const int totalFrames = (s_testMode == 1) ? 20 : 4;
        if (s_testFrames == 0) {
            uint32_t yb = 0, pb = 0;
            if (Memory::TryRead32(pl + 0xA4u, yb)) s_testStartYaw = FloatOf(yb);
            if (Memory::TryRead32(kM3rAddr + 4u, pb)) s_testStartPitch = FloatOf(pb);
        }
        if (s_testFrames < totalFrames) {
            TouchAimDelta(0.60f / static_cast<float>(totalFrames), 0.40f / static_cast<float>(totalFrames));
            ++s_testFrames;
        }
    }

    g_touchAimLastApplyMs.store(TouchAimNowMs(), std::memory_order_relaxed);
    const float dyaw = g_touchAimYaw.exchange(0.0f, std::memory_order_relaxed);
    const float dpitch = g_touchAimPitch.exchange(0.0f, std::memory_order_relaxed);
    if (!TouchAimDirectEnabled() || !GuestPointer(pl) || (dyaw == 0.0f && dpitch == 0.0f)) return;

    if (dyaw != 0.0f) {
        uint32_t bits = 0;
        if (Memory::TryRead32(pl + 0xA4u, bits)) {
            float a = FloatOf(bits) + dyaw;
            if (std::isfinite(a)) {
                a = std::remainder(a, 2.0f * kPi);
                Memory::TryWrite32(pl + 0xA4u, BitsOf(a));
            }
        }
    }
    if (dpitch != 0.0f) {
        uint32_t targetBits = 0, stepBits = 0;
        if (Memory::TryRead32(kM3rAddr + 4u, targetBits)) {
            const float signedPitch = AimReversed() ? -dpitch : dpitch;
            float p = std::clamp(FloatOf(targetBits) + signedPitch, -1.0f, 1.0f);
            if (std::isfinite(p)) {
                Memory::TryWrite32(kM3rAddr + 4u, BitsOf(p));
                if (Memory::TryRead32(kM3rAddr + 8u, stepBits) && FloatOf(stepBits) == 0.0f) {
                    Memory::TryWrite32(kM3rAddr, BitsOf(p));
                }
            }
        }
    }
    if (s_testMode != 0) {
        const int totalFrames = (s_testMode == 1) ? 20 : 4;
        if (s_testFrames == totalFrames) {
            uint32_t yb = 0, pb = 0;
            const float endYaw = Memory::TryRead32(pl + 0xA4u, yb) ? FloatOf(yb) : 0.0f;
            const float endPitch = Memory::TryRead32(kM3rAddr + 4u, pb) ? FloatOf(pb) : 0.0f;
            RT_LOGF(RT_TAG_RUNTIME,
                    "[touch-aim-test] mode=%s frames=%d dyaw=%.4f dpitch=%.4f\n",
                    s_testMode == 1 ? "slow" : "fast", totalFrames,
                    std::remainder(endYaw - s_testStartYaw, 2.0f * kPi), endPitch - s_testStartPitch);
            ++s_testFrames;  // log once
        }
    }
}

} // namespace GameTweaks

extern "C" void func_8007FC04(CpuContext* ctx);
extern "C" void CameraFar_EmHitCheck_8007FC04(CpuContext* ctx) {
    if (GameTweaks::FarCameraSkipEnemyHit()) {
        ctx->gpr[3] = 0;
        return;
    }
    func_8007FC04(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x8007FC04, CameraFar_EmHitCheck_8007FC04, "CameraFar_EmHitCheck_8007FC04");

extern "C" void func_8008AB6C(CpuContext* ctx);
extern "C" void CameraQuasiFPS_HitCheck_8008AB6C(CpuContext* ctx) {
    const uint32_t qfps = ctx->gpr[3];
    const uint32_t ofs = ctx->gpr[5];
    const uint32_t prm = ctx->gpr[6];
    GameTweaks::FarCameraBeforeHitCheck(qfps, ofs);
    GameTweaks::g_farCam.inHitCheck = true;
    func_8008AB6C(ctx);
    GameTweaks::g_farCam.inHitCheck = false;
    GameTweaks::FarCameraAfterHitCheck(ofs, prm);
}
REGISTER_NATIVE_FUNCTION_AS(0x8008AB6C, CameraQuasiFPS_HitCheck_8008AB6C, "CameraQuasiFPS_HitCheck_8008AB6C");

extern "C" void func_80089E8C(CpuContext* ctx);
extern "C" void TouchLook_CalcDepressionRatio_80089E8C(CpuContext* ctx) {
    const uint32_t qfps = ctx->gpr[3];
    func_80089E8C(ctx);
    GameTweaks::ApplyTouchLook(qfps);
}
REGISTER_NATIVE_FUNCTION_AS(0x80089E8C, TouchLook_CalcDepressionRatio_80089E8C, "TouchLook_CalcDepressionRatio_80089E8C");

// PlWepLockCtrl 0x8013B004 (r3 cPlayer*): apply direct touch aim deltas before the game's stick
// update and motion blend so fast swipes are not capped by [-1, 1] stick clamping or repCtr.
extern "C" void func_8013B004(CpuContext* ctx);
extern "C" void TouchAim_PlWepLockCtrl_8013B004(CpuContext* ctx) {
    GameTweaks::ApplyTouchAimDelta(ctx->gpr[3]);
    func_8013B004(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x8013B004, TouchAim_PlWepLockCtrl_8013B004, "TouchAim_PlWepLockCtrl_8013B004");

// Fill Screen crop and the game's display copy setup. 0x80116DF8 (no arguments) reads the crop bit
// (*pSys word 0, kPSysCropBars) and sets the copy source and Y scale from it, but the game only calls it
// on screen changes (the GameCube's ScreenReSize: card, sub screen, movie, DVD load, options), not every
// frame. A save loaded from the title ran it while the screen still counted as framed (crop off) and
// nothing ran it again in play: the bars stayed until the next menu (Redmi, 2026-11-18). Draw_cinesco
// (0x8008CBC8, every frame of the main loop's draw, on the game thread between draws) runs the setup
// again when the bit no longer matches the one it last used.
namespace {
int g_copySetupCrop = -1;  // the crop bit 0x80116DF8 last used, -1 before its first call

int CropBitNow() {
    uint32_t sys = 0, word = 0;
    if (!Memory::TryRead32(GameTweaks::kPSysAddr, sys) || !GameTweaks::GuestPointer(sys) ||
        !Memory::TryRead32(sys, word)) {
        return -1;
    }
    return (word & GameTweaks::kPSysCropBars) != 0 ? 1 : 0;
}
} // namespace

extern "C" void func_80116DF8(CpuContext* ctx);
extern "C" void DispCopySetup_80116DF8(CpuContext* ctx) {
    g_copySetupCrop = CropBitNow();
    func_80116DF8(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x80116DF8, DispCopySetup_80116DF8, "DispCopySetup_80116DF8");

extern "C" void func_8008CBC8(CpuContext* ctx);
#if !defined(__ANDROID__)
namespace Cheats {
void TestArmTick(CpuContext* ctx);
}
#endif
extern "C" void DrawCinesco_8008CBC8(CpuContext* ctx) {
#if !defined(__ANDROID__)
    Cheats::TestArmTick(ctx);
#endif
    const int crop = CropBitNow();
    if (g_copySetupCrop >= 0 && crop >= 0 && crop != g_copySetupCrop) {
        RT_LOGF(RT_TAG_RUNTIME, "fill screen: display copy set up again (crop %d -> %d)\n", g_copySetupCrop, crop);
        const CpuContext saved = *ctx;
        DispCopySetup_80116DF8(ctx);
        *ctx = saved;
    }
    func_8008CBC8(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x8008CBC8, DrawCinesco_8008CBC8, "DrawCinesco_8008CBC8");

// titleMain (0x8015EB30, title task state 5): the main menu runs it every step, the Load / Options /
// Extras screens (state 6) do not. Fill crops only the main menu (GameTweaks::FramedBars).
extern "C" void func_8015EB30(CpuContext* ctx);
extern "C" void TitleMain_8015EB30(CpuContext* ctx) {
    GameTweaks::NoteTitleMainMenu();
    func_8015EB30(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x8015EB30, TitleMain_8015EB30, "TitleMain_8015EB30");

// RE4's "wait n frames" helper (0x8015145C) sleeps the task only when 0x801515F4(0x8034DDC8) returns
// nonzero; otherwise it returns at once and its caller busy-polls. The codec in r100 (module 81, Hunnigan's call)
// waits like that for a voice to end (0x800F9094). On the console interrupts keep running under the
// loop; here the sound stream's DVD callback waits for a retrace (dvd.cpp) and retraces only come with a
// sleep or OSRestoreInterrupts, so the voice never ended and the game froze. The poll now pumps them.
extern "C" void func_801515F4(CpuContext* ctx);
extern "C" void func_8015209C(CpuContext* ctx);

extern "C" void TaskWait_8015145C(CpuContext* ctx) {
    const uint32_t frames = ctx->gpr[3];
    ctx->gpr[3] = 0x8034DDC8u;
    func_801515F4(ctx);
    if (ctx->gpr[3] != 0) {
        ctx->gpr[3] = frames;
        func_8015209C(ctx);
        return;
    }
    OS_HLE_ServicePendingInterrupts();
}
PPC_NATIVE_OVERRIDE_VOID(8015145C, TaskWait_8015145C, (CpuContext* ctx), (ctx));

// Enemy module slots (4 x 0x98 at 0x8034D560; +0x80 enemy no, +0x82 u16 flags, +0x84 data, +0x88 REL module).
// 0x80140EFC links the slot's module (OSLink 0x80117888) unless flag bit 1 says it is linked already, then
// calls its prolog (module + 0x34). The loader (0x80140BA0) waits frames while it reads and fills +0x84 only
// at the end, so a slot being loaded looks free (+0x84 == 0) to a second request; the slot then holds a
// linked flag over a module read after it. Its prolog is still the raw offset: 1.1 crashed jumping to 0x16
// (Redmi Note 9 Pro, castle after Verdugo and at Ashley's rescue, 3 times). A linked module's prolog is a
// code address, so a flagged module with a raw prolog has its flag cleared and the game links it.
extern "C" void func_80140EFC(CpuContext* ctx);
extern "C" void EnemyModuleStart_80140EFC(CpuContext* ctx) {
    const uint32_t slot = ctx->gpr[3];
    uint32_t module = 0, prolog = 0;
    uint16_t flags = 0;
    if (Memory::Contains(slot + 0x80u, 0x10u) && Memory::TryRead32(slot + 0x88u, module) && module != 0 &&
        ((flags = Memory::Read16(slot + 0x82u)) & 2u) != 0 && Memory::TryRead32(module + 0x34u, prolog) &&
        prolog != 0 && prolog < 0x80000000u) {
        Memory::Write16(slot + 0x82u, static_cast<uint16_t>(flags & ~2u));
        const uint16_t enemy = Memory::Read16(slot + 0x80u);
        RT_LOGF(RT_TAG_OS, "enemy module: slot %08X (enemy %X) marked linked with an unlinked module %08X "
                "(prolog %X), linking it\n", slot, enemy, module, prolog);
    }
    func_80140EFC(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x80140EFC, EnemyModuleStart_80140EFC, "EnemyModuleStart_80140EFC");

// LifeDownSet2 (0x8009FAFC; r3 cEm*, r4 damage, r5 random range, r6 flags; returns the life left), the one
// place an enemy's hit takes life off the player (cEm id +0x100 == 0) or Ashley (id 1..0xD). Infinite
// Health refilled once per retrace, after the hit's frame, so a hit that took the last point still counted:
// the claw Plaga (Guadana) turns such a hit into its decapitation scene (pl_life <= 0 right after the
// hit), which killed players twice with Infinite Health on. With it on, the life goes back to its maximum
// right after the hit, as the debug build's no-death flag does in the same function. Attacks that set
// the life to 0 themselves (chainsaw, neck grab) stay instant deaths, as in the game.
extern "C" void func_8009FAFC(CpuContext* ctx);
extern "C" void LifeDownSet2_8009FAFC(CpuContext* ctx) {
    constexpr uint32_t kPGPointer = 0x8043D580u;
    const uint32_t em = ctx->gpr[3];
    const int32_t dmgArg = static_cast<int32_t>(ctx->gpr[4]);
    const uint32_t callerLr = ctx->lr;
    uint32_t pG = 0, lifeAddr = 0;
    uint8_t emId = 0xFFu;
    if (Memory::Contains(em + 0x100u, 1u)) emId = Memory::Read8(em + 0x100u);
    if (Cheats::InfiniteHealth() && !GameTweaks::SpeedrunMode() && emId != 0xFFu &&
        Memory::TryRead32(kPGPointer, pG) && Memory::Contains(pG + 0x4FB4u, 8u)) {
        lifeAddr = emId == 0 ? pG + 0x4FB4u : (emId <= 0xDu ? pG + 0x4FB8u : 0u);
    }
    // Only a living target is refilled: a hit on a player already at 0 (dying) changes nothing.
    const bool alive = lifeAddr != 0 && static_cast<int16_t>(Memory::Read16(lifeAddr)) > 0;
    int16_t ashBefore = -1;
    uint32_t pGLog = 0;
    static const bool s_logAshley = [] {
        const char* e = std::getenv("RE4_LOG_ASHLEY_LIFE");
        return e != nullptr && e[0] != '\0' && e[0] != '0';
    }();
    if (s_logAshley && emId >= 1u && emId <= 0xDu && Memory::TryRead32(kPGPointer, pGLog) &&
        Memory::Contains(pGLog + 0x4FB8u, 2u)) {
        ashBefore = static_cast<int16_t>(Memory::Read16(pGLog + 0x4FB8u));
    }
    static const bool s_clampEnabled = [] {
        const char* e = std::getenv("RE4_INF_HEALTH_CLAMP");
        return e == nullptr || e[0] != '0';
    }();
    Cheats::ApplyOneShotBeforeDamage(em);
    // Keep 1 HP inside LifeDownSet2 itself (flag bit 0) so a single hit larger than remaining HP
    // (e.g. Krauser's knife on Professional) never drops pl_life/ashley_life to 0 before post-hit refill.
    if (alive && s_clampEnabled) {
        ctx->gpr[6] |= 1u;
    }
    func_8009FAFC(ctx);
    if (s_logAshley && emId >= 1u && emId <= 0xDu && Memory::Contains(pGLog + 0x4FB8u, 2u)) {
        const auto ashAfter = static_cast<int16_t>(Memory::Read16(pGLog + 0x4FB8u));
        RT_LOGF(RT_TAG_RUNTIME,
                "[ashley-life] LifeDownSet2 lr=0x%08X em=0x%08X id=%u dmg=%d before=%d after=%d alive=%d inf=%d\n",
                callerLr, em, emId, dmgArg, ashBefore, ashAfter, alive ? 1 : 0, Cheats::InfiniteHealth() ? 1 : 0);
    }
    if (!alive) {
        return;
    }
    const auto life = static_cast<int16_t>(Memory::Read16(lifeAddr));
    const auto max = static_cast<int16_t>(Memory::Read16(lifeAddr + 2u));
    if (max > 0 && life < max) {
        Memory::Write16(lifeAddr, static_cast<uint16_t>(max));
        ctx->gpr[3] = static_cast<uint32_t>(static_cast<int32_t>(max));
        // The first refill of the session, then the first 8 hits that would have killed.
        static std::atomic<bool> s_first{true};
        static std::atomic<unsigned> s_lethal{0};
        if (s_first.exchange(false, std::memory_order_relaxed) ||
            (life <= 0 && s_lethal.fetch_add(1, std::memory_order_relaxed) < 8)) {
            RT_LOGF(RT_TAG_OS, "infinite health: a hit took %s to %d, life back to %d\n",
                    lifeAddr == pG + 0x4FB4u ? "the player" : "Ashley", life, max);
        }
    }
}
REGISTER_NATIVE_FUNCTION_AS(0x8009FAFC, LifeDownSet2_8009FAFC, "LifeDownSet2_8009FAFC");

// FilterTrans (0x800FB8AC), the game's post-process filters, every frame: while the render mode
// (pRender at r13-0x74A0, +0x20) is 3, 4 or 6, the screen is 512 x 448 (Screen 0x80332F54 +8 / +0xC
// against the sdata2 constants at r2-0x5788 / r2-0x5784) and the pause filter (filter09's bUse, r13-0x6994)
// is off, it runs filters 00, 01, 08, 02, 03, 04, 06, 07, 0A, 0B in that order (05 is empty). The same
// here, leaving out the ones Settings > Performance > Reduce Screen Filters turns off: each copies the
// frame (EFB copy) and draws it back, which costs a phone GPU a render pass each.
namespace {
std::atomic<unsigned> g_skipFilters{0};

using GuestFn = void (*)(CpuContext*);
extern "C" void func_800FB9F0(CpuContext*);
extern "C" void func_800FC8E0(CpuContext*);
extern "C" void func_80101BAC(CpuContext*);
extern "C" void func_800FD774(CpuContext*);
extern "C" void func_800FED98(CpuContext*);
extern "C" void func_800FF878(CpuContext*);
extern "C" void func_801009FC(CpuContext*);
extern "C" void func_8010105C(CpuContext*);
extern "C" void func_80103770(CpuContext*);
extern "C" void func_80104240(CpuContext*);
} // namespace

namespace GameTweaks {
void SetSkippedScreenFilters(unsigned mask) {
    g_skipFilters.store(mask, std::memory_order_relaxed);
}
} // namespace GameTweaks

extern "C" void FilterTrans_800FB8AC(CpuContext* ctx) {
    static const unsigned envMask = [] {
        const char* e = std::getenv("RE4_FILTER_SKIP");  // hex mask, Windows tests
        return e ? static_cast<unsigned>(std::strtoul(e, nullptr, 16)) : 0u;
    }();
    const uint32_t r13 = ctx->gpr[13], r2 = ctx->gpr[2];
    const uint8_t mode = static_cast<uint8_t>(Memory::Read32(Memory::Read32(r13 - 0x74A0u) + 0x20u) >> 24);
    if (mode != 3 && mode != 4 && mode != 6) return;
    if (Memory::Read32(0x80332F54u + 8u) != Memory::Read32(r2 - 0x5788u) ||
        Memory::Read32(0x80332F54u + 12u) != Memory::Read32(r2 - 0x5784u)) {
        return;
    }
    if (Memory::Read32(r13 - 0x6994u) != 0) return;
    static constexpr struct {
        unsigned id;
        GuestFn fn;
    } kFilters[] = {{0x0, func_800FB9F0}, {0x1, func_800FC8E0}, {0x8, func_80101BAC}, {0x2, func_800FD774},
                    {0x3, func_800FED98}, {0x4, func_800FF878}, {0x6, func_801009FC}, {0x7, func_8010105C},
                    {0xA, func_80103770}, {0xB, func_80104240}};
    // Menus (sub screen, merchant, typewriter) keep every filter: the merchant's selection glow went
    // missing with Reduce Effects on, leaving no way to see which item was picked (Beta 3).
    const unsigned skip =
        (GameTweaks::MenuScreen() ? 0u : g_skipFilters.load(std::memory_order_relaxed)) | envMask;
    const uint32_t sp = ctx->gpr[1];
    Memory::Write32(sp - 16u, sp);  // the frame the original makes: callees save their LR at its +4
    ctx->gpr[1] = sp - 16u;
    for (const auto& f : kFilters) {
        if (!(skip & (1u << f.id))) f.fn(ctx);
    }
    ctx->gpr[1] = sp;
}
PPC_NATIVE_OVERRIDE_VOID(800FB8AC, FilterTrans_800FB8AC, (CpuContext* ctx), (ctx));

// ExecOt (Wii 0x8016AC88): owner classification of ordering-table entries (object, callback,
// table+kind, effect life) for the GX FIFO owner tags, following CubeEvil4's patch 0137 (GPL-3.0).
namespace {
constexpr uint32_t kOtWorkAddr = 0x803527C8u;      // g_OtWork[23], 8 bytes each
constexpr uint32_t kEmMgrArrayPtr = 0x8032E274u;   // EmMgr.pArray (60 x 0xE04)
constexpr uint32_t kEmMgrCount = 60u;
constexpr uint32_t kEmMgrStride = 0xE04u;
constexpr uint32_t kPPLGlobal = 0x8043DEA0u;       // pPL
constexpr uint32_t kPSUBGlobal = 0x8043DEA4u;      // pSUB (Ashley)
constexpr uint32_t kEspSysGlobal = 0x8043DE90u;    // g_pEspSys

uint8_t ClassifyOtOwner(uint32_t data, uint32_t fn, uint32_t table, uint32_t& outLife) {
    outLife = 0xFFFFFFFFu;
    (void)fn;
    uint32_t pl = 0, sub = 0;
    if ((Memory::TryRead32(kPPLGlobal, pl) && pl != 0 && data == pl) ||
        (Memory::TryRead32(kPSUBGlobal, sub) && sub != 0 && data == sub)) {
        return 1u; // Leon / Ashley
    }
    uint32_t espSys = 0, espArr = 0, espN = 0;
    if (Memory::TryRead32(kEspSysGlobal, espSys) && espSys >= 0x80000000u && espSys < 0x98000000u &&
        Memory::TryRead32(espSys + 0xC5E0u, espArr) && espArr >= 0x80000000u && espArr < 0x98000000u &&
        Memory::TryRead32(espSys + 0xC5E8u, espN) && espN <= 4096u) {
        if (data >= espArr && data < espArr + espN * 0x150u && ((data - espArr) % 0x150u) == 0u) {
            uint32_t idWord = 0;
            uint32_t lifeWord = 0;
            if (Memory::TryRead32(data + 0x10u, idWord) && Memory::TryRead32(data + 0xB4u, lifeWord)) {
                const uint32_t id = (idWord >> 16) & 0xFFu;
                const uint32_t life = lifeWord & 0xFFFFu; // m_Life_time at +0xB6
                outLife = (id << 16) | life;
            }
            return 4u; // Effect / particle
        }
    }
    uint32_t emArr = 0;
    if (Memory::TryRead32(kEmMgrArrayPtr, emArr) && emArr >= 0x80000000u && emArr < 0x98000000u) {
        if (data >= emArr && data < emArr + kEmMgrCount * kEmMgrStride) {
            const uint32_t base = emArr + ((data - emArr) / kEmMgrStride) * kEmMgrStride;
            uint32_t idWord = 0;
            if (Memory::TryRead32(base + 0x100u, idWord)) {
                const uint8_t emId = static_cast<uint8_t>(idWord >> 24);
                return emId < 0x40u ? 2u : 3u; // Enemy vs MapObj prop
            }
            return 2u;
        }
    }
    if (table == 2u || table == 7u || table == 8u) {
        return 5u; // Shadow
    }
    if (table >= 18u || table == 3u || table == 5u || table == 12u) {
        return 6u; // HUD / screen / subscreen
    }
    return 3u; // MapObj / world / scroll
}
} // namespace

// OT owner tagging for 60 FPS interpolation (after CubeEvil4 patch 0137-ot-owner-tags.patch, GPL-3.0).
// This replaces the translated ExecOt (PPC_NATIVE_OVERRIDE_VOID makes func_8016AC88 call this function),
// so it always walks the table itself, like the game's ExecOt; it only adds the owner tags while 60 FPS
// is active (or RE4_60FPS_DIAG=1). RE4_60FPS_OWNERS=0 disables owner tagging.
extern "C" void ExecOt_HLE_8016AC88(CpuContext* ctx) {
    static const bool s_diag = [] {
        const char* v = std::getenv("RE4_60FPS_DIAG");
        return v != nullptr && v[0] == '1';
    }();
    static const bool s_owners = [] {
        const char* v = std::getenv("RE4_60FPS_OWNERS");
        return v == nullptr || v[0] != '0';
    }();
    const bool active = s_diag || (s_owners && aurora_frame_generation_active());
    const uint32_t type = ctx->gpr[3];
    const uint32_t w = kOtWorkAddr + (type << 3);
    const uint32_t r13 = ctx->gpr[13];
    Memory::Write32(r13 - 26136u, type);
    const uint16_t max = Memory::Read16(w + 4u);
    const uint32_t list = Memory::Read32(w);
    Memory::Write16(w + 6u, 0u);
    uint32_t p = list + (static_cast<uint32_t>(max - 1u) << 4);
    uint32_t count = 0;
    const uint32_t sp = ctx->gpr[1];
    Memory::Write32(sp - 32u, sp);
    ctx->gpr[1] = sp - 32u;
    while (p != 0u) {
        const uint32_t data = Memory::Read32(p);
        if (data != 0u) {
            const uint32_t fn = Memory::Read32(p + 4u);
            if (active) {
                uint32_t life = 0xFFFFFFFFu;
                const uint8_t kind = ClassifyOtOwner(data, fn, type, life);
                GXSetDrawOwner(data, fn, (type & 0xFFu) | (static_cast<uint32_t>(kind) << 8), life);
            }
            ctx->gpr[3] = data;
            ctx->ctr = fn;
            InvokeIndirectCpu(fn, ctx);
            const uint16_t prevKind = Memory::Read16(p + 12u);
            Memory::Write16(w + 6u, prevKind);
            ++count;
        }
        p = Memory::Read32(p + 8u);
    }
    if (active) {
        GXSetDrawOwner(0u, 0u, 0xFFu, 0xFFFFFFFFu);
    }
    ctx->gpr[3] = 7u;
    ctx->gpr[4] = 0u;
    ctx->gpr[5] = 1u;
    ctx->gpr[6] = 7u;
    ctx->gpr[7] = 0u;
    InvokeDirectCpu<0x801A5764u>(ctx);
    Memory::Write32(r13 - 26136u, 23u);
    ctx->gpr[1] = sp;
    ctx->gpr[3] = count;
}
PPC_NATIVE_OVERRIDE_VOID(8016AC88, ExecOt_HLE_8016AC88, (CpuContext* ctx), (ctx));

// Game Language override (US disc RB4E08):
// systemStartInit (0x80115154) runs inlined setLanguage (0x80115984) which forces pSys->language = 1,
// pSys->eff_country = 1, pG->game_country = 1, and immediately calls func_80095150 (sole caller).
// Later inside systemStartInit, func_80115488 (sole caller) copies pSys->language -> pG->game_country.
// We override pSys->language at 0x80095150 and keep eff_country = 1 and game_country = 1 after 0x80115488
// so US gameplay/gore rules stay active for every language (including Japanese = 0).
namespace {
// Maps setting value (0=en, 1=es, 2=fr, 3=de, 4=it, 5=ja, 6=auto) to Wii pSys->language (0=jpn, 1=eng,
// 3=ger, 4=fra, 5=esp, 6=ita), or -1 when English (no override needed).
int MapAutoGameLanguage() {
#if defined(_WIN32)
    switch (PRIMARYLANGID(::GetUserDefaultUILanguage())) {
        case LANG_SPANISH:  return 5;
        case LANG_FRENCH:   return 4;
        case LANG_GERMAN:   return 3;
        case LANG_ITALIAN:  return 6;
        case LANG_JAPANESE: return 0;
        default:            return -1;
    }
#else
    return -1;
#endif
}

int SettingToWiiLanguage(int setting) {
    switch (setting) {
        case 1:  return 5;  // es -> esp
        case 2:  return 4;  // fr -> fra
        case 3:  return 3;  // de -> ger
        case 4:  return 6;  // it -> ita
        case 5:  return 0;  // ja -> jpn
        case 6:  return MapAutoGameLanguage();
        default: return -1; // 0 (en) -> default US English
    }
}

int ParseEnvGameLanguage(const char* env) {
    if (!env || !env[0]) return -2;  // unset
    std::string s(env);
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (s == "en" || s == "eng") return -1;
    if (s == "es" || s == "esp") return 5;
    if (s == "fr" || s == "fra") return 4;
    if (s == "de" || s == "ger") return 3;
    if (s == "it" || s == "ita") return 6;
    if (s == "ja" || s == "jpn") return 0;
    if (s == "auto") return MapAutoGameLanguage();
    char* end = nullptr;
    const long v = std::strtol(env, &end, 10);
    if (end != env && *end == '\0' && v >= 0 && v <= 6) {
        return v == 1 ? -1 : static_cast<int>(v);
    }
    return -2;
}

// Resolved once at boot so changing game_language in F10 never switches language live.
int ResolveBootGameLanguage() {
    static const int s_lang = [] {
        const int fromEnv = ParseEnvGameLanguage(std::getenv("RE4_GAME_LANGUAGE"));
        if (fromEnv != -2) return fromEnv;
        const int cfg = static_cast<int>(std::lround(RuntimeConfigFile::GameValue("game_language", 0.0)));
        return SettingToWiiLanguage(cfg);
    }();
    return s_lang;
}

void ApplyBootGameLanguage(const char* stage, bool setLang) {
    const int lang = ResolveBootGameLanguage();
    if (lang < 0) return;
    constexpr uint32_t kPSysAddr = 0x8043D584u;
    constexpr uint32_t kPGAddr = 0x8043D580u;
    constexpr uint32_t kGameCountryOffset = 0x4FA3u;
    uint32_t pSys = 0, pG = 0;
    if (Memory::TryRead32(kPSysAddr, pSys) && (pSys & 0xFE000000u) == 0x80000000u) {
        if (setLang) {
            Memory::Write8(pSys + 8u, static_cast<uint8_t>(lang));
        }
        Memory::Write8(pSys + 9u, 1u);
    }
    if (Memory::TryRead32(kPGAddr, pG) && (pG & 0xFE000000u) == 0x80000000u) {
        Memory::Write8(pG + kGameCountryOffset, 1u);
    }
    const uint8_t curLang = (pSys & 0xFE000000u) == 0x80000000u ? Memory::Read8(pSys + 8u) : 0xFFu;
    const uint8_t curEff = (pSys & 0xFE000000u) == 0x80000000u ? Memory::Read8(pSys + 9u) : 0xFFu;
    const uint8_t curGc = (pG & 0xFE000000u) == 0x80000000u ? Memory::Read8(pG + kGameCountryOffset) : 0xFFu;
    RT_LOGF(RT_TAG_OS, "game language (%s): language=%u eff_country=%u game_country=%u\n",
            stage, curLang, curEff, curGc);
}
}  // namespace

namespace GameTweaks {
void EnforceGameLanguageOnRetrace() {
    const int lang = ResolveBootGameLanguage();
    if (lang < 0) return;
    constexpr uint32_t kPSysAddr = 0x8043D584u;
    constexpr uint32_t kPGAddr = 0x8043D580u;
    constexpr uint32_t kGameCountryOffset = 0x4FA3u;
    uint32_t pSys = 0, pG = 0;
    if (Memory::TryRead32(kPSysAddr, pSys) && (pSys & 0xFE000000u) == 0x80000000u && Memory::Contains(pSys + 8u, 2u)) {
        if (Memory::Read8(pSys + 8u) != static_cast<uint8_t>(lang)) {
            Memory::Write8(pSys + 8u, static_cast<uint8_t>(lang));
        }
        if (Memory::Read8(pSys + 9u) != 1u) {
            Memory::Write8(pSys + 9u, 1u);
        }
    }
    if (Memory::TryRead32(kPGAddr, pG) && (pG & 0xFE000000u) == 0x80000000u &&
        Memory::Contains(pG + kGameCountryOffset, 1u)) {
        if (Memory::Read8(pG + kGameCountryOffset) != 1u) {
            Memory::Write8(pG + kGameCountryOffset, 1u);
        }
    }
}
}  // namespace GameTweaks

extern "C" void func_80095150(CpuContext* ctx);
extern "C" void GameLang_AfterSetLanguage_80095150(CpuContext* ctx) {
    ApplyBootGameLanguage("boot", true);
    func_80095150(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x80095150, GameLang_AfterSetLanguage_80095150, "GameLang_AfterSetLanguage_80095150");

extern "C" void func_80115488(CpuContext* ctx);
extern "C" void GameLang_AfterSubInit_80115488(CpuContext* ctx) {
    func_80115488(ctx);
    ApplyBootGameLanguage("post-subinit", false);
}
REGISTER_NATIVE_FUNCTION_AS(0x80115488, GameLang_AfterSubInit_80115488, "GameLang_AfterSubInit_80115488");

// cCard::loadSystemFile (0x8002235C) runs memcpy(pSys, pSysBuf + 0x1E40, 56) when loading bh4_system
// from NAND, overwriting pSys->language and pSys->eff_country with the saved US values. Restore our
// configured language immediately on return so cCard and subsequent screens stay in the chosen language.
extern "C" void func_8002235C(CpuContext* ctx);
extern "C" void GameLang_AfterLoadSystemSave_8002235C(CpuContext* ctx) {
    func_8002235C(ctx);
    if (ResolveBootGameLanguage() >= 0) {
        GameTweaks::EnforceGameLanguageOnRetrace();
        return;
    }
    // English: bh4_system written while another Game Language was on stores that language; put the
    // US disc's own values back (setLanguage forces 1 / 1), or switching back to English never sticks.
    uint32_t pSys = 0;
    if (Memory::TryRead32(0x8043D584u, pSys) && (pSys & 0xFE000000u) == 0x80000000u &&
        Memory::Contains(pSys + 8u, 2u) && (Memory::Read8(pSys + 8u) != 1u || Memory::Read8(pSys + 9u) != 1u)) {
        RT_LOGF(RT_TAG_OS, "game language: system save had language=%u eff_country=%u, back to English\n",
                Memory::Read8(pSys + 8u), Memory::Read8(pSys + 9u));
        Memory::Write8(pSys + 8u, 1u);
        Memory::Write8(pSys + 9u, 1u);
    }
}
REGISTER_NATIVE_FUNCTION_AS(0x8002235C, GameLang_AfterLoadSystemSave_8002235C, "GameLang_AfterLoadSystemSave_8002235C");

// func_800272D0 = "language is European" (pSys->language 2..6 plus a check at 0x80027334). The title screen
// uses it to add a 5th LANGUAGE SELECT entry (func_8015D038 menu_num 4 -> 5) and in its cursor/select code.
// With Game Language on, that in-game picker is always overridden by our setting, so answer "no" to callers
// in the title module (0x8015D038..0x801623FF: init, cursor, select, unit visibility) and keep the US menu.
extern "C" void func_800272D0(CpuContext* ctx);
extern "C" void GameLang_TitleNoLangSelect_800272D0(CpuContext* ctx) {
    const uint32_t lr = ctx->lr;
    if (ResolveBootGameLanguage() >= 0 && lr >= 0x8015D038u && lr < 0x80162400u) {
        ctx->gpr[3] = 0;
        return;
    }
    func_800272D0(ctx);
}
REGISTER_NATIVE_FUNCTION_AS(0x800272D0, GameLang_TitleNoLangSelect_800272D0, "GameLang_TitleNoLangSelect_800272D0");


