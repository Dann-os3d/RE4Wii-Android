#include "det_clock.h"
#include "display_settings.h"
#include "game_tweaks.h"
#include "hle_stubs.h"

#include "memory.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "thermal.h"

#include <dolphin/gx/GXAurora.h>
#include <dolphin/vi.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

#include <aurora/aurora.h>
#include <aurora/gfx.h>
#if defined(__ANDROID__)
#include <SDL3/SDL.h>
#include <android/native_window.h>
#include <dlfcn.h>
#endif

namespace DisplaySettings {
namespace {

// Only the host side (the renderer and aurora's 3D projection) follows the aspect; the game's own
// canvas is left alone (RE4 draws 16:9 itself when SCGetAspectRatio reports wide).
constexpr float kLinesPerScale = 480.0f;
constexpr float kRatio16x9 = 16.0f / 9.0f;

std::mutex g_mutex;
Settings g_current;
Settings g_pending;
bool g_hasPending = false;
bool g_rendererDirty = true;
// 4:3 Full Screen (1.0 suggestion: a 4:3 picture over the whole screen, not cropped, for speedruns):
// the game keeps its 4:3 view and the picture is stretched to the surface. RE4_STRETCH_43=1 at boot,
// SetStretch43 from the Display menu.
std::atomic<bool> g_stretch43{[] {
    const char* v = std::getenv("RE4_STRETCH_43");
    return v != nullptr && *v == '1';
}()};
// Real Widescreen: off by default; RE4_REAL_WIDESCREEN=0/1 overrides (lazy-read so Android env.txt
// works). Atomic copies of current aspect and surface ratio let guest camera hooks read lock-free.
std::atomic<bool> g_realWidescreen{false};
std::atomic<int32_t> g_aspectAtomic{kAspectFill};
std::atomic<float> g_surfaceAspectAtomic{0.0f};
uint32_t g_surfaceWidth = 0;
uint32_t g_surfaceHeight = 0;

// Dynamic resolution: a factor on the player's render lines, lowered while the renderer holds the
// game back and raised again once it has room. The player's choice stays the ceiling.
constexpr float kDynSteps[] = {1.0f, 0.9f, 0.8f, 0.7f, 0.6f, 0.5f};
constexpr int kDynStepCount = static_cast<int>(sizeof(kDynSteps) / sizeof(kDynSteps[0]));
// Floor 240 lines (0.5x), as in 1.1. 1.2 raised it to 480 for a sharper picture on Mali, and that
// left dynamic resolution with nothing to do at 1x, the most common setting on weak phones: ultimates
// and cutscenes that 1.1 carried at 240-360 lines stayed at 480 and fell to 5-20 fps (1.2 reports,
// Adreno 610/618, Mali-G52/G57). Coarse for a moment beats a slide show; the steps climb back.
constexpr float kDynMinLines = 240.0f;
// Emergency only: a GPU far past its budget (an ultimate's full-screen effects took a Mali-G52 MC2 to
// 46-64 ms a frame at 480 lines under the 30 FPS Lock) may drop below the floor to this many lines,
// in one jump, and climbs back to 480 the usual way once the GPU has room again.
constexpr float kDynEmergencyLines = 336.0f;
constexpr double kDynEmergencyGpuMs = 22.0;   // per 60 fps frame; doubled by the 30 fps budget
constexpr uint64_t kDynEmergencyDrops = 6;    // presenter drops in one window (a tenth of the frames)
// Predicted GPU spike jump (ported from SB3Utage 11a317c): a spike also jumps to the step
// predicted to fit (25% fixed + 75% pixel-scaling, aiming at 80% of frame period) down to the
// 240-line floor instead of stopping at 336 lines. RE4_DYNRES_JUMP=0 keeps emergency lines only.
constexpr double kDynJumpShare = 0.8;
constexpr double kDynJumpFixedShare = 0.25;
bool DynJumpEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("RE4_DYNRES_JUMP");
        return v == nullptr || v[0] != '0';
    }();
    return on;
}
// 2-second DRS window cap (ported from SB3Utage 8560e8e): a window ends at 60 frames OR after
// 2 s with at least 10 frames, so a 10-15 fps GPU stall reacts in 2 s instead of 4-6 s.
// RE4_DYNRES_WINDOW_2S=0 restores the fixed 60-frame window.
constexpr uint32_t kDynWindowMinFrames = 10;
constexpr double kDynWindowMaxSecs = 2.0;
bool DynWindow2sEnabled() {
    static const bool on = [] {
        const char* v = std::getenv("RE4_DYNRES_WINDOW_2S");
        return v == nullptr || v[0] != '0';
    }();
    return on;
}
// Under 480 lines already (Ultra Low: 360) the emergency floor is 70% of the player's lines, never
// below 240: 336 sat above 360 x 0.9, so dynamic resolution could not move there at all.
constexpr float kDynEmergencyMinLines = 240.0f;
bool g_dynEmergency = false;

float EmergencyLines(float lines) {
    return std::min(kDynEmergencyLines, std::max(kDynEmergencyMinLines, lines * 0.7f));
}
constexpr uint32_t kDynWindowFrames = 60;     // one decision a second at 60 fps
constexpr double kDynDownBusyMs = 15.0;       // worker this busy a cycle: it is the limit
constexpr double kDynDownWaitMs = 2.0;        // ...or the game waits this long a frame for it
constexpr double kDynDownWaitBusyMs = 13.0;  //    while the worker is at least this busy
constexpr double kDynUpBusyMs = 11.5;         // predicted worker time at the next step up
// Vulkan: the GPU's own time a presented frame (timestamps). The worker there hands the GPU its
// work and goes on, so a GPU that fills the frame barely shows in the worker's time.
constexpr double kDynDownGpuMs = 15.5;        // GPU this busy a frame: it is the limit
constexpr double kDynUpGpuMs = 14.0;          // predicted GPU time at the next step up
// GPU timestamps alone are not load: Adreno's governor clocks a lightly loaded GPU down until the
// work fills the frame, so 'gpu ms' tracks the budget instead of the load. Redmi (Adreno 618, 1.1,
// village): 64 draws in one 1067x480 pass read 11 ms, and 17-21 ms "a picture" at 56 pictures a
// second (over 100% of the GPU) while every picture was shown, the worker took 2 ms and the game
// waited under 1 ms; dynamic resolution still walked 100% -> 50%. A GPU that is the limit makes the
// worker wait in prepare for an in-flight frame (or the presenter drop pictures), so a GPU step
// down needs that pressure as well.
constexpr double kDynGpuPressurePrepareMs = 2.0;  // prepare waits this long a cycle: GPU frames behind
constexpr int kDynUpWindows = 3;              // calm windows in a row before stepping up
constexpr int kDynUpWindowsMax = 24;          // ...raised up to this while steps up keep bouncing back
constexpr int kDynBounceWindows = 5;          // a step down this soon after a step up is a bounce
constexpr int kDynMinGapWindows = 5;          // windows between two dynamic steps (each one rebuilds the targets)
int g_dynSinceChange = 1 << 20;
// While the phone runs hot (Thermal::Hot, ten seconds ahead), at least this step: the GPU shares the
// SoC's heat budget with the CPU, so fewer pixels keep the CPU clocks up in a long battle.
constexpr int kDynHotStep = 2;                // 80%
// ...but only while the GPU does a real share of the frame: a CPU-bound game gains nothing from it.
constexpr double kDynHotBusyMs = 8.0;
std::atomic<bool> g_dynEnabled{false};
int g_dynStep = 0;
int g_dynCalm = 0;
int g_dynUpNeed = kDynUpWindows;              // calm windows needed now (grows on bounces)
int g_dynSinceUp = 1 << 20;                   // windows since the last step up
uint32_t g_dynFrames = 0;
std::chrono::steady_clock::time_point g_dynWindowStart{};
bool g_dynSkipWindow = true;                  // the window after a resize carries its stall
AuroraFrameWorkerTotals g_dynLast{};
// Per room, after CubeEvil4's AutoLevel: a step up that bounced back down in a room is not tried there
// again for kDynRoomForget (a 60 FPS Full log, Adreno 618 in the village: 90 -> 50 -> 60 -> 50 % in the
// same place). Other rooms try it after the usual wait. A new room and the screens without play (title,
// Load, typewriter, logos) are not judged: the first windows of a room carry its loading, and the title
// says nothing about the GPU at play.
constexpr double kDynRoomForget = 600.0;      // seconds
constexpr int kDynRoomQuiet = 2;              // windows not judged after a new room
constexpr uint16_t kDynTitleMenuRoom = 0xFFF0;  // the title's main menu, a "room" for dynamic resolution
struct DynRoomBlock {
    uint16_t room = 0;
    int step = 0;                             // this step and every higher one did not hold here
    std::chrono::steady_clock::time_point at{};
};
DynRoomBlock g_dynRoomBlocks[32];
int g_dynRoomNext = 0;
uint16_t g_dynRoom = 0;
int g_dynQuiet = 0;
uint16_t g_dynHeldLogged = 0xFFFF;            // the room whose hold was logged last
// Draw-bound guard: if a step down cuts GPU frame time by less than 10% over the next two clean
// windows, the scene is draw-count-bound (not pixel-bound), so step back up and hold that room
// unless dropped presents and prepare pressure both persist. RE4_DYNRES_DRAWBOUND=0 disables.
constexpr int kDynDrawBoundProbeWindows = 2;
constexpr double kDynDrawBoundMinGain = 0.10;
struct DynStepDownProbe {
    bool active = false;
    uint16_t room = 0;
    int fromStep = 0;
    int toStep = 0;
    double beforeGpuMs = 0.0;
    int windows = 0;
    double afterGpuSum = 0.0;
    int afterGpuCount = 0;
};
DynStepDownProbe g_dynProbe{};
uint16_t g_dynDrawBoundRooms[64]{};
int g_dynDrawBoundCount = 0;
int g_dynDrawBoundSevereWindows = 0;

bool DynDrawBoundGuardEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("RE4_DYNRES_DRAWBOUND");
        return !(v != nullptr && v[0] == '0');
    }();
    return enabled;
}

bool DynIsDrawBoundRoom(uint16_t room) {
    if (room == 0) return false;
    for (int i = 0; i < g_dynDrawBoundCount; ++i) {
        if (g_dynDrawBoundRooms[i] == room) return true;
    }
    return false;
}

void DynMarkDrawBoundRoom(uint16_t room) {
    if (room == 0 || DynIsDrawBoundRoom(room)) return;
    if (g_dynDrawBoundCount < static_cast<int>(sizeof(g_dynDrawBoundRooms) / sizeof(g_dynDrawBoundRooms[0]))) {
        g_dynDrawBoundRooms[g_dynDrawBoundCount++] = room;
    }
}

void DynRememberBounce(uint16_t room, int step) {
    if (room == 0) return;
    const auto now = std::chrono::steady_clock::now();
    for (DynRoomBlock& b : g_dynRoomBlocks) {
        if (b.room == room) {
            b.step = std::max(b.step, step);
            b.at = now;
            return;
        }
    }
    g_dynRoomBlocks[g_dynRoomNext] = {room, step, now};
    g_dynRoomNext = (g_dynRoomNext + 1) % 32;
}

// The step this room did not hold, or -1.
int DynBlockedStep(uint16_t room) {
    if (room == 0) return -1;
    const auto now = std::chrono::steady_clock::now();
    for (const DynRoomBlock& b : g_dynRoomBlocks) {
        if (b.room == room && std::chrono::duration<double>(now - b.at).count() < kDynRoomForget) {
            return b.step;
        }
    }
    return -1;
}

// Every aspect applies while playing: widescreen is the host's (aurora's wide projection). Fill
// shows the boot logos and the typewriter's save screen at 16:9 with side bars instead: the logos'
// white fade filled the whole screen (tester video, Beta 4). The title's main menu is cropped and
// filled like play since the 1.0 reports (players asked for a full-screen main menu).
int32_t EffectiveAspect(int32_t aspect) {
    return aspect == kAspectFill && GameTweaks::FramedBars() ? kAspect16x9 : aspect;
}

bool SurfaceWiderThan169() {
    return g_surfaceWidth != 0 && g_surfaceHeight != 0 &&
           static_cast<float>(g_surfaceWidth) / static_cast<float>(g_surfaceHeight) > kRatio16x9;
}

// Render scale 0 ("match screen resolution"): exactly as many lines as the picture is tall on the
// surface, so it renders 1:1 (a 2560x1080 surface in Fill renders 2560x1080, with the game's view
// widened to match), not the window size with the EFB's workspace rows squeezed in.
float RenderLines(float renderScale, int32_t aspect) {
    if (renderScale > 0.0f || g_surfaceWidth == 0 || g_surfaceHeight == 0) {
        return LinesForScale(renderScale);
    }
    const float w = static_cast<float>(g_surfaceWidth), h = static_cast<float>(g_surfaceHeight);
    const bool fillsSurface = aspect == kAspectFill || (aspect == kAspect4x3 && g_stretch43.load(std::memory_order_relaxed));
    const float pictureAspect = aspect == kAspect4x3 ? 4.0f / 3.0f : kRatio16x9;
    return fillsSurface ? h : std::min(h, w / pictureAspect);
}

void ApplyRenderer(const Settings& settings) {
    const int32_t aspect = EffectiveAspect(settings.aspect);
    if (aspect == kAspect4x3) {
        AuroraSetViewportPolicy(g_stretch43.load(std::memory_order_relaxed) ? AURORA_VIEWPORT_STRETCH : AURORA_VIEWPORT_FIT);
        VILockAspectRatio(4, 3);
    } else if (aspect == kAspect16x9) {
        VIUnlockAspectRatio();
        AuroraSetViewportPolicy(AURORA_VIEWPORT_16_9);
    } else {
        // The framebuffer takes the surface's aspect; the game draws the wider view into it.
        VIUnlockAspectRatio();
        AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH);
    }
    const float lines = RenderLines(settings.renderScale, aspect);
    const float factor = kDynSteps[g_dynStep];  // 0 (100%) unless dynamic resolution or the heat lowered it
    const float floorLines = g_dynEmergency ? std::min(EmergencyLines(lines), kDynMinLines) : kDynMinLines;
    const float dynLines = factor < 1.0f && lines > 0.0f ? std::max(std::min(lines, floorLines), lines * factor)
                                                         : lines;
    VISetFrameBufferLines(dynLines);
    RT_LOGF(RT_TAG_VI, "display: aspect %d%s, render %.0f lines (%.2gx, dynamic %.0f%%), surface %ux%u\n", aspect,
            aspect != settings.aspect ? " (game booted in 4:3)" : "", dynLines, settings.renderScale,
            factor * 100.0f, g_surfaceWidth, g_surfaceHeight);
}

// Once a window: steps the dynamic factor from the frame worker's time. Returns true when it changed.
bool DynamicResolutionTick() {
    // Test-only overrides for Windows verification (unset = inactive).
    static const double s_testGpuMs = [] {
        const char* v = std::getenv("RE4_TEST_DYNRES_GPU_MS");
        return (v && *v) ? std::atof(v) : -1.0;
    }();
    static const double s_testPrepareMs = [] {
        const char* v = std::getenv("RE4_TEST_DYNRES_PREPARE_MS");
        return (v && *v) ? std::atof(v) : -1.0;
    }();
    static const int64_t s_testDrops = [] {
        const char* v = std::getenv("RE4_TEST_DYNRES_DROPS");
        return (v && *v) ? std::strtoll(v, nullptr, 10) : -1LL;
    }();
    const bool testOverride = s_testGpuMs >= 0.0 || s_testPrepareMs >= 0.0 || s_testDrops >= 0;
    const bool dynamic = g_dynEnabled.load(std::memory_order_relaxed) || testOverride;
    const bool hot = Thermal::Hot();
    if (!dynamic && !hot && g_dynStep == 0) {
        g_dynFrames = 0;
        g_dynWindowStart = {};
        g_dynSkipWindow = true;  // the worker totals since now are stale when this wakes up
        return false;
    }
    if (!dynamic && !hot) {
        // Neither the player's dynamic resolution nor the heat: back to full, a step a window.
        if (++g_dynFrames < kDynWindowFrames) {
            return false;
        }
        g_dynFrames = 0;
        g_dynWindowStart = {};
        RT_LOGF(RT_TAG_VI, "dynamic resolution: %.0f%% -> %.0f%% (cool again)\n", kDynSteps[g_dynStep] * 100.0f,
                kDynSteps[g_dynStep - 1] * 100.0f);
        g_dynStep -= 1;
        g_dynCalm = 0;
        if (g_dynStep == 0) g_dynEmergency = false;
        return true;
    }
    const auto windowNow = std::chrono::steady_clock::now();
    if (g_dynWindowStart == std::chrono::steady_clock::time_point{}) {
        g_dynWindowStart = windowNow;
    }
    ++g_dynFrames;
    const double windowSecs = std::chrono::duration<double>(windowNow - g_dynWindowStart).count();
    const bool timeReady = DynWindow2sEnabled() && g_dynFrames >= kDynWindowMinFrames && windowSecs >= kDynWindowMaxSecs;
    if (g_dynFrames < kDynWindowFrames && !timeReady) {
        return false;
    }
    const uint32_t windowFrames = g_dynFrames;
    const double fps = windowSecs > 0.1 ? static_cast<double>(windowFrames) / windowSecs : -1.0;
    g_dynWindowStart = windowNow;
    AuroraFrameWorkerTotals now{};
    aurora_get_frame_worker_totals(&now);
    const uint64_t cycles = now.cycles - g_dynLast.cycles;
    const double busyMs = cycles ? (now.busyNanos - g_dynLast.busyNanos) / 1e6 / cycles : 0.0;
    const double waitMs = (now.producerWaitNanos - g_dynLast.producerWaitNanos) / 1e6 / windowFrames;
    uint64_t gpuFrames = now.gpuFrames - g_dynLast.gpuFrames;
    // Per frame the worker rendered, not per present: the GPU time of frames the presenter dropped
    // lands on the next present, and a Mali-G57 MP1 then read 80-140 ms "a frame" and went to 50%.
    const uint64_t gpuDivisor = std::max<uint64_t>(gpuFrames, cycles);
    double gpuMs = gpuFrames ? (now.gpuNanos - g_dynLast.gpuNanos) / 1e6 / gpuDivisor : 0.0;
    // Signals that need no GPU timestamps (stock Adreno drivers give implausible ones, so 1.2 never
    // saw its ultimates as a GPU spike): the worker held in prepare by a GPU that is frames behind
    // (the in-flight bound waits there), and frames the presenter threw away.
    double prepareMs = cycles ? (now.prepareNanos - g_dynLast.prepareNanos) / 1e6 / cycles : 0.0;
    uint64_t dropped = now.droppedPresents - g_dynLast.droppedPresents;
    if (s_testGpuMs >= 0.0) {
        gpuMs = s_testGpuMs;
        gpuFrames = kDynWindowFrames;
    }
    if (s_testPrepareMs >= 0.0) prepareMs = s_testPrepareMs;
    if (s_testDrops >= 0) dropped = static_cast<uint64_t>(s_testDrops);
    g_dynLast = now;
    g_dynFrames = 0;
    if (g_dynSinceUp < (1 << 20)) {
        ++g_dynSinceUp;
        if (g_dynSinceUp % 30 == 0 && g_dynUpNeed > kDynUpWindows) {
            g_dynUpNeed = std::max(g_dynUpNeed / 2, kDynUpWindows);  // the steps up hold again
        }
    }
    if (g_dynSinceChange < (1 << 20)) {
        ++g_dynSinceChange;
    }
    if (g_dynSkipWindow || cycles == 0) {
        g_dynSkipWindow = false;
        return false;
    }
    uint16_t room = GameTweaks::CurrentRoom();
    // The title's main menu (framed, yet filled without bars since 1.1) is judged like a room of its own:
    // its background at 2x took a Mali-G52 MC2 40-50 ms a frame (2148x960, prepare waits 30 ms, 15-20
    // FPS, CPU 14%; OPPO CPH2579, 1.1 report) while room 0 kept dynamic resolution at 100%.
    if (room == 0 && GameTweaks::FramedScreen() && !GameTweaks::FramedBars()) room = kDynTitleMenuRoom;
    if (room != g_dynRoom) {
        g_dynRoom = room;
        g_dynQuiet = kDynRoomQuiet;
        g_dynCalm = 0;
        g_dynHeldLogged = 0xFFFF;
        g_dynProbe.active = false;
        g_dynDrawBoundSevereWindows = 0;
    }
    if (dynamic && (room == 0 || g_dynQuiet > 0)) {
        if (g_dynQuiet > 0) --g_dynQuiet;
        return false;
    }

    int step = g_dynStep;
    const char* reason = "";
    // The thresholds are for a 60 fps picture; RE4 plays at 30 (menus at 60), so a frame has twice
    // the time. At 1.0 a 15 ms worker on the Redmi (Adreno 618, 18 fps, game thread-bound) walked
    // the picture down to 50% without gaining a frame.
    const double budget = 2.0;
    // GPU time is per presented picture. With frame interpolation (60 FPS) every game frame presents
    // two, so a picture has a 60 fps frame's time again (Redmi Beta 8: 15 ms a picture, Present
    // blocked 28-31 ms and only 33-43 pictures a second, while the 30 fps budget stepped up to 100%).
    const double gpuBudget = aurora_get_frame_interpolation_fps() != 0 ? 1.0 : budget;
    static const bool s_cycleTest = [] {
        const char* v = std::getenv("RE4_DYNRES");
        return v && *v == '2';
    }();
    const bool drawBoundGuard = DynDrawBoundGuardEnabled();
    const float curLines = RenderLines(g_current.renderScale, EffectiveAspect(g_current.aspect));

    // Check whether the previous step down actually lowered GPU frame time.
    if (g_dynProbe.active) {
        if (!drawBoundGuard || !dynamic || s_cycleTest || room != g_dynProbe.room || g_dynStep != g_dynProbe.toStep) {
            g_dynProbe.active = false;
        } else {
            if (gpuFrames > 0) {
                g_dynProbe.afterGpuSum += gpuMs;
                ++g_dynProbe.afterGpuCount;
            }
            if (++g_dynProbe.windows >= kDynDrawBoundProbeWindows) {
                const double beforeGpuMs = g_dynProbe.beforeGpuMs;
                const double afterGpuMs = g_dynProbe.afterGpuCount > 0
                                              ? (g_dynProbe.afterGpuSum / g_dynProbe.afterGpuCount)
                                              : 0.0;
                const bool haveAfter = g_dynProbe.afterGpuCount > 0 && beforeGpuMs > 0.0;
                g_dynProbe.active = false;
                if (haveAfter && afterGpuMs > beforeGpuMs * (1.0 - kDynDrawBoundMinGain)) {
                    const int backStep = std::max(0, g_dynStep - 1);
                    DynMarkDrawBoundRoom(room);
                    g_dynDrawBoundSevereWindows = 0;
                    if (backStep != g_dynStep) {
                        RT_LOGF(RT_TAG_VI,
                                "dynamic resolution: back to %.0f%% in room %X (gpu %.2f -> %.2f ms, draw-bound)\n",
                                kDynSteps[backStep] * 100.0f, room, beforeGpuMs, afterGpuMs);
                        g_dynStep = backStep;
                        g_dynCalm = 0;
                        g_dynSinceChange = 0;
                        g_dynSkipWindow = true;
                        if (g_dynEmergency && (backStep == 0 || curLines * kDynSteps[backStep] >= kDynMinLines)) {
                            g_dynEmergency = false;
                        }
                        return true;
                    }
                }
            }
        }
    }

    const bool gpuPressure = prepareMs > kDynGpuPressurePrepareMs || dropped > 0;
    const bool severeBoth = dropped > 0 && prepareMs > kDynGpuPressurePrepareMs;
    g_dynDrawBoundSevereWindows = severeBoth ? g_dynDrawBoundSevereWindows + 1 : 0;
    const bool drawBoundBlocked = drawBoundGuard && DynIsDrawBoundRoom(room) && g_dynDrawBoundSevereWindows < 2;

    const bool gpuOver = (gpuMs > kDynEmergencyGpuMs * gpuBudget && gpuPressure) ||
                         prepareMs > kDynEmergencyGpuMs * budget;
    // One window over the line is a moment (a room load, a menu, a burst of effects): 1.0 jumped from
    // 80% to 50% on one 34 ms second at 60 FPS and stayed coarse (Samsung M15, Mali-G57, 2026-11-20).
    // The jump needs two windows in a row, or dropped pictures backed by GPU pressure (REL swaps such as
    // Sscrn.rel <-> st1_1.rel drop 7-22 stale presents while GPU is 7-14 ms and prepare < 0.5 ms).
    static int s_gpuOverWindows = 0;
    s_gpuOverWindows = gpuOver ? s_gpuOverWindows + 1 : 0;
    const bool emergencyDropBacked = (gpuFrames > 0 && gpuMs > kDynDownGpuMs * gpuBudget) ||
                                     prepareMs > kDynGpuPressurePrepareMs ||
                                     (gpuFrames == 0 && busyMs > kDynDownBusyMs * budget);
    const bool dropSpike = dropped >= kDynEmergencyDrops && (!drawBoundGuard || emergencyDropBacked);
    const bool gpuSpike = (gpuOver && s_gpuOverWindows >= 2) || dropSpike;
    if (dynamic && !s_cycleTest && !drawBoundBlocked && curLines > 0.0f && gpuSpike) {
        // GPU spike: jump straight to the deepest step that keeps the emergency lines, or deeper
        // to the step predicted to fit (kDynJumpShare, SB3Utage 11a317c), down to the 240-line floor.
        const float emergencyLines = EmergencyLines(curLines);
        int target = g_dynStep;
        while (target + 1 < kDynStepCount && curLines * kDynSteps[target + 1] >= emergencyLines - 0.5f) {
            ++target;
        }
        int predicted = -1;
        double frameMs = 0.0;
        if (DynJumpEnabled()) {
            frameMs = std::max(std::max(gpuMs, busyMs), prepareMs);
            const double jumpBudget = prepareMs >= gpuMs ? budget : gpuBudget;
            const double wantMs = kDynJumpShare * (1000.0 / 60.0) * jumpBudget;
            const double share =
                (wantMs / std::max(frameMs, 1.0) - kDynJumpFixedShare) / (1.0 - kDynJumpFixedShare);
            const float want = kDynSteps[g_dynStep] * static_cast<float>(std::sqrt(std::clamp(share, 0.0, 1.0)));
            const float floorLines = std::min(emergencyLines, kDynMinLines);
            predicted = g_dynStep;
            while (predicted + 1 < kDynStepCount && kDynSteps[predicted] > want + 0.001f &&
                   curLines * kDynSteps[predicted + 1] >= floorLines - 0.5f) {
                ++predicted;
            }
            target = std::max(target, predicted);
        }
        if (target > g_dynStep &&
            (predicted > g_dynStep || !g_dynEmergency || curLines * kDynSteps[g_dynStep] > emergencyLines)) {
            if (g_dynSinceUp <= kDynBounceWindows) DynRememberBounce(room, g_dynStep);
            if (drawBoundGuard && gpuFrames > 0 && gpuMs > 0.0 && room != 0) {
                g_dynProbe = {true, room, g_dynStep, target, gpuMs, 0, 0.0, 0};
            }
            g_dynEmergency = true;
            g_dynCalm = 0;
            g_dynSinceChange = 0;
            char predictedNote[64] = "";
            if (predicted > g_dynStep) {
                std::snprintf(predictedNote, sizeof(predictedNote), ", %.1f ms a frame predicts %.0f%%", frameMs,
                              kDynSteps[predicted] * 100.0f);
            }
            RT_LOGF(RT_TAG_VI,
                    "dynamic resolution: %.0f%% -> %.0f%% (gpu spike: gpu %.2f ms, prepare %.2f ms a frame, %llu "
                    "dropped, %.1f fps, %.0f lines%s)\n",
                    kDynSteps[g_dynStep] * 100.0f, kDynSteps[target] * 100.0f, gpuMs, prepareMs,
                    static_cast<unsigned long long>(dropped), fps, curLines * kDynSteps[target], predictedNote);
            g_dynStep = target;
            g_dynSkipWindow = true;
            return true;
        }
    }
    if (s_cycleTest) {
        // RE4_DYNRES=2 (test): walk down every step and back up, one a window.
        static int s_dir = 1;
        if (step + s_dir < 0 || step + s_dir >= kDynStepCount) s_dir = -s_dir;
        step += s_dir;
    } else if (dynamic && !drawBoundBlocked &&
               (busyMs > kDynDownBusyMs * budget || (gpuMs > kDynDownGpuMs * gpuBudget && gpuPressure) ||
                (waitMs > kDynDownWaitMs && busyMs > kDynDownWaitBusyMs * budget))) {
        g_dynCalm = 0;
        step = std::min(step + 1, kDynStepCount - 1);
        if (step != g_dynStep && g_dynSinceUp <= kDynBounceWindows) {
            g_dynUpNeed = std::min(g_dynUpNeed * 2, kDynUpWindowsMax);  // the last step up did not hold
            DynRememberBounce(room, g_dynStep);
        }
    } else if (hot && step < kDynHotStep && (busyMs >= kDynHotBusyMs * budget || gpuMs >= kDynHotBusyMs * gpuBudget)) {
        g_dynCalm = 0;
        step += 1;
        reason = ", running hot";
    } else if (hot && step <= kDynHotStep) {
        g_dynCalm = 0;  // hold: no step up while hot (CPU-bound: stays where it is, often 100%)
    } else if (!dynamic) {
        step -= 1;  // hot only: below the heat's step from an earlier dynamic run, back up to it
    } else if (step > 0) {
        // Predicted worker time one step up. Measured on Mali (G81, ~9,000 draws) the worker grows about
        // linearly with the line factor, not with the pixel count: most of it is per draw, not per pixel
        // (50% 8 ms, 100% 16.7 ms). The square kept it at 50% for good (8.2 ms -> 11.8 > 11.5).
        const float ratio = kDynSteps[step - 1] / kDynSteps[step];
        const double predicted = busyMs * ratio;
        // Linear like the worker's: on the Redmi (Adreno 618) a calm battle took 12.8 ms at 100% and still
        // 10.5 ms at 60%, most of it in passes at the display's size. The square kept it at 60% for good.
        const double predictedGpu = gpuMs * ratio;
        // Without pressure the GPU keeps up whatever its timestamps say; a step up that brings
        // pressure steps back down and is remembered as a bounce.
        const bool fits = predicted < kDynUpBusyMs * budget &&
                          (!gpuPressure || predictedGpu < kDynUpGpuMs * gpuBudget);
        const int blocked = DynBlockedStep(room);
        if (fits && blocked >= step - 1) {
            g_dynCalm = 0;  // the step up did not hold in this room: stay
            if (g_dynHeldLogged != room) {
                g_dynHeldLogged = room;
                RT_LOGF(RT_TAG_VI, "dynamic resolution: stays at %.0f%% in room %X (%.0f%% did not hold here)\n",
                        kDynSteps[step] * 100.0f, room, kDynSteps[blocked] * 100.0f);
            }
        } else if (fits && ++g_dynCalm >= g_dynUpNeed) {
            g_dynCalm = 0;
            step -= 1;
            g_dynSinceUp = 0;
        } else if (!fits) {
            g_dynCalm = 0;
        }
    }
    // At the 480-line floor a step down changes nothing on screen: hold instead of stepping in the
    // dark (a step up from there would then wait out windows that bought nothing).
    if (step > g_dynStep && !s_cycleTest) {
        const float floorLines = g_dynEmergency ? std::min(EmergencyLines(curLines), kDynMinLines) : kDynMinLines;
        if (curLines > 0.0f && curLines * kDynSteps[g_dynStep] <= floorLines) {
            return false;
        }
    }
    if (step == g_dynStep) {
        return false;
    }
    if (dynamic && !s_cycleTest && g_dynSinceChange < kDynMinGapWindows) {
        return false;  // too soon after the last step: wait (the calm count is kept)
    }
    if (step > g_dynStep && drawBoundGuard && !s_cycleTest && reason[0] == '\0' && gpuFrames > 0 && gpuMs > 0.0 &&
        room != 0) {
        g_dynProbe = {true, room, g_dynStep, step, gpuMs, 0, 0.0, 0};
    } else if (step < g_dynStep) {
        g_dynProbe.active = false;
    }
    g_dynSinceChange = 0;
    RT_LOGF(RT_TAG_VI,
            "dynamic resolution: %.0f%% -> %.0f%% (worker %.2f ms a cycle, gpu %.2f ms a frame, prepare %.2f ms, "
            "%llu dropped, %.1f fps, game waited %.2f ms a frame%s)\n",
            kDynSteps[g_dynStep] * 100.0f, kDynSteps[step] * 100.0f, busyMs, gpuMs, prepareMs,
            static_cast<unsigned long long>(dropped), fps, waitMs, reason);
    g_dynStep = step;
    g_dynSkipWindow = true;
    // Back at or above the normal floor: the emergency is over.
    if (g_dynEmergency && (step == 0 || curLines * kDynSteps[step] >= kDynMinLines)) {
        g_dynEmergency = false;
    }
    return true;
}

// The game's picture, 3D and 2D alike, is stretched to the canvas. Real Widescreen (Hor+, the 3D
// camera widened to the screen) was removed after Beta 4: RE4 draws HUD icons, gauges, menu panels
// and extra world passes with their own cameras, and widening some but not others moved them off
// the 2D text and doubled models.
void ApplyGameCanvas(int32_t aspect) {
    const bool fitted = aspect == kAspectFill && g_surfaceWidth != 0 && g_surfaceHeight != 0;
    // RE4_FILL_2D=1 (test): 2D (HUD, text, menus) keeps its 16:9 shape in the middle instead of
    // stretching to the edges. Off: players found the narrowed HUD and the bars in menus worse.
    static const bool s_fill2D = [] {
        const char* v = std::getenv("RE4_FILL_2D");
        return v && *v == '1';
    }();
    AuroraSetFill2D(fitted && s_fill2D);
}

} // namespace

float LinesForScale(float renderScale) {
    return renderScale > 0.0f ? kLinesPerScale * renderScale : 0.0f;
}

// Deterministic mode (network play) keeps every device on the same 16:9 canvas: how wide the game
// draws decides which enemies it wakes, so Fill's screen-dependent width would desync the session.
Settings Lockstep(Settings settings) {
    if (DetClock::Enabled()) {
        settings.aspect = kAspect16x9;
    }
    return settings;
}

void Initialize(const Settings& requested) {
    const Settings settings = Lockstep(requested);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_current = settings;
    g_aspectAtomic.store(g_current.aspect, std::memory_order_relaxed);
    g_rendererDirty = true;
}

void Request(const Settings& settings) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending = Lockstep(settings);
    g_hasPending = true;
}

#if defined(__ANDROID__)
// On 90/120 Hz panels the compositor and the panel otherwise run at the high rate for a 60 fps game.
// ANativeWindow_setFrameRate (API 30) asks for 60; with frame interpolation on (120-240 fps
// output) the preference is cleared so the panel can go high. Checked once a second because the
// window behind the SDL window changes when the surface is recreated. RE4_SURFACE_FPS=0: off.
void ApplySurfaceFrameRate() {
    static int s_frames = 0;
    if (++s_frames < 60) {
        return;
    }
    s_frames = 0;
    using SetFrameRateFn = int32_t (*)(ANativeWindow*, float, int8_t);
    static const SetFrameRateFn s_set = [] {
        const char* env = std::getenv("RE4_SURFACE_FPS");
        if (env != nullptr && std::strcmp(env, "0") == 0) {
            return static_cast<SetFrameRateFn>(nullptr);
        }
        void* lib = dlopen("libandroid.so", RTLD_NOW);
        return lib ? reinterpret_cast<SetFrameRateFn>(dlsym(lib, "ANativeWindow_setFrameRate")) : nullptr;
    }();
    if (s_set == nullptr) {
        return;
    }
    int count = 0;
    SDL_Window** windows = SDL_GetWindows(&count);
    SDL_Window* sdlWindow = windows != nullptr && count > 0 ? windows[0] : nullptr;
    SDL_free(windows);
    auto* window = sdlWindow != nullptr ? static_cast<ANativeWindow*>(SDL_GetPointerProperty(
                                              SDL_GetWindowProperties(sdlWindow),
                                              SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr))
                                        : nullptr;
    const float want = aurora_get_frame_interpolation_fps() > 60 ? 0.0f : 60.0f;
    static ANativeWindow* s_window = nullptr;
    static float s_want = -1.0f;
    if (window == nullptr || (window == s_window && want == s_want)) {
        return;
    }
    const int32_t result = s_set(window, want, 1 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE */);
    s_window = window;
    s_want = want;
    RT_LOGF(RT_TAG_VI, "display: surface frame rate %s (%d)\n", want > 0.0f ? "60 Hz" : "free", result);
}
#endif

// Adaptive 60 FPS (1.0 reports: on mid-range phones 30 felt better than a forced 60). 60 FPS Full
// draws every 3D draw again for the in-between picture, about twice the GPU work: a Mali-G57 MC2 at
// its 50% dynamic floor still spent 15-16 ms a picture (worst 40) and showed 40-55 new pictures a
// second, an uneven mix of 60 and 30 that reads as stutter. When two windows in a row show fewer
// than 45 new pictures a second, the in-between pictures are held off and the game runs a steady
// 30; 60 is tried again after 5 s, then 10 and 20 s while the area stays too heavy, and the wait is
// back at 5 s once 60 has held for a minute. The limit was 52 with holds up to 60 s, but on the
// Redmi (SD730G, 1.1 CPU work) 60 showed 48-52 new pictures a second and looked smooth, while the
// long 30 holds it caused were felt as slow motion. Menus and framed screens are not judged (they
// are held to 30 anyway). Only in 60 FPS Adaptive (RE4_60FPS=3) since 1.2; RE4_60FPS_ADAPTIVE=0/1 overrides.
std::atomic<bool> g_sixtyHeld{false};

void AdaptiveSixtyTick() {
    // RE4_60FPS_ADAPTIVE=0 off, =2 (test) judges every window too slow, to exercise the hold.
    // 1.2: only 60 FPS Adaptive (RE4_60FPS=3) holds; Lite and Full stay at 60 (1.1 held both).
    static const char* s_env = std::getenv("RE4_60FPS_ADAPTIVE");
    static const bool s_enabled = [] {
        if (s_env != nullptr && *s_env != 0) return *s_env != '0';
        const char* mode = std::getenv("RE4_60FPS");
        return mode != nullptr && mode[0] == '3';
    }();
    static const double s_minRate = s_env != nullptr && *s_env == '2' ? 61.0 : 45.0;
    using SteadyClock = std::chrono::steady_clock;
    static SteadyClock::time_point s_windowStart{}, s_holdUntil{}, s_goodSince{};
    static uint64_t s_motionBase = 0;
    static int s_badWindows = 0;
    static int s_holdSeconds = 5;
    const bool on = s_enabled && (aurora_get_frame_interpolation_fps() != 0 || aurora_get_frame_gen_lite());
    const auto now = SteadyClock::now();
    AuroraPresentTiming timing{};
    aurora_get_present_timing(&timing);
    const auto restartWindow = [&] {
        s_windowStart = now;
        s_motionBase = timing.totalNewMotionCount;
    };
    if (!on) {
        if (g_sixtyHeld.exchange(false, std::memory_order_relaxed)) {
            RT_LOGF(RT_TAG_VI, "adaptive 60: off\n");
        }
        s_badWindows = 0;
        restartWindow();
        return;
    }
    if (g_sixtyHeld.load(std::memory_order_relaxed)) {
        if (now >= s_holdUntil) {
            g_sixtyHeld.store(false, std::memory_order_relaxed);
            s_badWindows = 0;
            s_goodSince = now;
            restartWindow();
            RT_LOGF(RT_TAG_VI, "adaptive 60: trying 60 again\n");
        }
        return;
    }
    if (GameTweaks::MenuScreen() || GameTweaks::FramedScreen() || GameTweaks::RifleHold() || s_windowStart == SteadyClock::time_point{}) {
        restartWindow();
        return;
    }
    const double span = std::chrono::duration<double>(now - s_windowStart).count();
    if (span < 1.0) {
        return;
    }
    // A longer window spans a pause or a load: no verdict.
    const double rate = span > 1.5 ? 60.0 : (timing.totalNewMotionCount - s_motionBase) / span;
    restartWindow();
    static const bool s_diagAdapt = [] {
        const char* v = std::getenv("RE4_60FPS_DIAG");
        return v != nullptr && v[0] == '1';
    }();
    if (s_diagAdapt) {
        RT_LOGF(RT_TAG_VI, "[60diag-adapt] rate=%.1f/s min=%.1f badWin=%d held=%d holdSec=%d\n",
                rate, s_minRate, s_badWindows, g_sixtyHeld.load(std::memory_order_relaxed) ? 1 : 0, s_holdSeconds);
    }
    if (rate >= s_minRate) {
        s_badWindows = 0;
        if (s_goodSince == SteadyClock::time_point{}) s_goodSince = now;
        if (now - s_goodSince >= std::chrono::seconds(60)) s_holdSeconds = 5;
        return;
    }
    s_goodSince = {};
    if (++s_badWindows < 2) {
        return;
    }
    s_badWindows = 0;
    g_sixtyHeld.store(true, std::memory_order_relaxed);
    s_holdUntil = now + std::chrono::seconds(s_holdSeconds);
    RT_LOGF(RT_TAG_VI, "adaptive 60: %.1f new pictures/s, steady 30 for %d s\n", rate, s_holdSeconds);
    s_holdSeconds = std::min(s_holdSeconds * 2, 20);
}

bool SixtyHeldForPerformance() {
    return g_sixtyHeld.load(std::memory_order_relaxed);
}

void OnFrameBoundary(uint32_t surfaceWidth, uint32_t surfaceHeight) {
#if defined(__ANDROID__)
    ApplySurfaceFrameRate();
#endif
    AdaptiveSixtyTick();
    // RE4_TEX_FILTER_FILE=path (test): the digit in that file (0-2) is the Texture Detail mode,
    // read every 10 frames, so one scene can be compared with and without it.
    static const char* s_texFilterFile = std::getenv("RE4_TEX_FILTER_FILE");
    static uint32_t s_texFilterFrames = 0;
    if (s_texFilterFile && *s_texFilterFile && ++s_texFilterFrames % 10 == 0) {
        if (FILE* f = std::fopen(s_texFilterFile, "rb")) {
            const int c = std::fgetc(f);
            std::fclose(f);
            if (c >= '0' && c <= '2' && aurora_get_texture_filter() != c - '0') {
                aurora_set_texture_filter(c - '0');
                RT_LOGF(RT_TAG_VI, "texture filter test: mode %d\n", c - '0');
            }
        }
    }
    Settings settings;
    bool renderer = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_hasPending) {
            g_current = g_pending;
            g_hasPending = false;
            g_rendererDirty = true;
        }
        g_aspectAtomic.store(g_current.aspect, std::memory_order_relaxed);
        if (surfaceWidth != 0 && surfaceHeight != 0 &&
            (surfaceWidth != g_surfaceWidth || surfaceHeight != g_surfaceHeight)) {
            g_surfaceWidth = surfaceWidth;
            g_surfaceHeight = surfaceHeight;
            g_surfaceAspectAtomic.store(
                static_cast<float>(surfaceWidth) / static_cast<float>(surfaceHeight),
                std::memory_order_relaxed);
            // A "match screen" render follows every size.
            if (g_current.renderScale <= 0.0f) {
                g_rendererDirty = true;
            }
        }
        if (DynamicResolutionTick()) {
            g_rendererDirty = true;
        }
        // A framed screen opening or closing changes the effective aspect (EffectiveAspect).
        static int32_t s_lastEffective = -1;
        const int32_t effective = EffectiveAspect(g_current.aspect);
        if (effective != s_lastEffective) {
            s_lastEffective = effective;
            g_rendererDirty = true;
        }
        settings = g_current;
        renderer = g_rendererDirty;
        g_rendererDirty = false;
    }
    if (renderer) {
        ApplyRenderer(settings);
    }
    ApplyGameCanvas(EffectiveAspect(settings.aspect));
}

void SetDynamicResolution(bool enabled) {
    if (g_dynEnabled.exchange(enabled, std::memory_order_relaxed) != enabled) {
        RT_LOGF(RT_TAG_VI, "dynamic resolution %s\n", enabled ? "on" : "off");
    }
}

void SetStretch43(bool enabled) {
    if (g_stretch43.exchange(enabled, std::memory_order_relaxed) != enabled) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_rendererDirty = true;
        RT_LOGF(RT_TAG_VI, "display: 4:3 full screen %s\n", enabled ? "on" : "off");
    }
}

void SetRealWidescreen(bool enabled) {
    if (g_realWidescreen.exchange(enabled, std::memory_order_relaxed) != enabled) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_rendererDirty = true;
        RT_LOGF(RT_TAG_VI, "display: real widescreen %s\n", enabled ? "on" : "off");
    }
}

bool RealWidescreen() {
    static const int s_env = [] {
        const char* v = std::getenv("RE4_REAL_WIDESCREEN");
        if (v != nullptr && v[0] == '1') return 1;
        if (v != nullptr && v[0] == '0') return 0;
        return -1;
    }();
    if (s_env >= 0) return s_env != 0;
    return g_realWidescreen.load(std::memory_order_relaxed);
}

int32_t CurrentAspect() {
    return g_aspectAtomic.load(std::memory_order_relaxed);
}

float RealWidescreenAspect() {
    constexpr float kAspect4x3Val = 4.0f / 3.0f;
    if (!RealWidescreen() || g_aspectAtomic.load(std::memory_order_relaxed) != kAspectFill) {
        return kAspect4x3Val;
    }
    const float sa = g_surfaceAspectAtomic.load(std::memory_order_relaxed);
    if (!(sa > kRatio16x9 + 0.005f)) {
        return kAspect4x3Val;
    }
    return std::clamp(0.75f * sa, kAspect4x3Val, 4.0f);
}

bool DynamicResolutionEnabled() {
    return g_dynEnabled.load(std::memory_order_relaxed);
}

Settings Current() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_current;
}

Settings Latest() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_hasPending ? g_pending : g_current;
}

bool GameWidescreen() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return (g_hasPending ? g_pending : g_current).aspect != kAspect4x3;
}

bool SurfaceWide() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return SurfaceWiderThan169();
}

} // namespace DisplaySettings
