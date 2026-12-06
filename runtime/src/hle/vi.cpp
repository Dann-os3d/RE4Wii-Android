#include <sstream>
#ifdef __ANDROID__
#include <csignal>
#include <dlfcn.h>
#include <sched.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <unwind.h>
#include <dirent.h>
#endif
#include "frame_input.h"
#include "det_hash.h"
#include "timebase_contract.h"
#include "det_clock.h"
#include "hle_stubs.h"
#include "memory.h"
#include "abi_bridge.h"
#include "guest_interrupt_context.h"
#include "ppc_runtime.h"
#include "aurora_events.h"
#include "settings_overlay.h"
#include "fiber_manager.h"
#include "platform/host_platform.h"
#include "auto_save.h"
#include "game_tweaks.h"
#include "cheats.h"
#include "runtime_log.h"
#include "host_suspend.h"
#include "guest_profiler.h"
#include "cpu_boost.h"
#include "thermal.h"
#include "audio_backend.h"
#include "audio/ax_dsp.h"
#include "system_stats.h"

#include <dolphin/gx/GXAurora.h>
#include <dolphin/vi.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#elif defined(__ANDROID__)
#include <android/choreographer.h>
#include <android/looper.h>
#endif

#include <aurora/aurora.h>
#include <aurora/gfx.h>

// Forward declaration for OSWakeupThread - used to wake threads on VI retrace queue
extern "C" void OSWakeupThread_HLE_801aaaa4(CpuContext* ctx);

// Forward declaration for OSSleepThread - used by VIWaitForRetrace HLE
extern "C" void OSSleepThread_HLE_801aa9b8(CpuContext* cpu);

extern "C" uint32_t GX_HLE_TakeBreakPtCallback();
extern "C" bool AuroraGxThreadEnabled();
extern "C" void AuroraTakeGxThreadStats(uint64_t* chunks, uint64_t* closures, uint64_t* bytes, uint64_t* syncs,
                                        uint32_t syncCount, uint64_t* producerWaitNanos, uint64_t* gxBusyNanos);
extern "C" int g_gxFrameCount;
extern "C" uint64_t AuroraGxProducerWaitTotalNanos();
extern "C" int AuroraGxThreadTid();
extern "C" void AuroraGxThreadDebugState(char* out, size_t size);
extern "C" int AuroraFrameWorkerTid();
extern "C" int AuroraPresenterTid();
extern "C" void AuroraRenderDebugState(char* out, size_t size);
extern "C" void AuroraVulkanDebugDump(char* out, size_t size);
extern "C" int32_t OS__DisableInterrupts_801a65ac();
extern "C" int32_t OS__RestoreInterrupts_801a65d4(int32_t level);

// Aurora frame cycle tracking - needs external linkage for the GX HLE
// (declared in gx_internal.h, consumed by gx_frame.cpp). We need to call
// aurora_begin_frame() before GX commands and aurora_end_frame() after.
std::atomic_bool g_auroraFrameActive{false};
std::atomic_bool g_auroraFrameHadWork{false};

// dvd.cpp: disc reads so far, and the preload's bytes (-1 when off), for the stall watchdog.
uint32_t DvdReadCount();
int64_t DvdPreloadBytes();

// Set while a game-thread room-load shader wait (PowerVR BXM) is active, so the stall watchdog
// and Choreographer startup check do not misclassify the bounded room load wait as a hang.
static std::atomic<bool> g_loadingWait{false};

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr uint32_t kGuestGxRenderModeCopyBytes = 0x39;

bool ReadGuestRenderModeObj(uint32_t guestPtr, GXRenderModeObj& out) {
    if (guestPtr == 0 || !Memory::Contains(guestPtr, kGuestGxRenderModeCopyBytes)) {
        return false;
    }

    try {
        out.viTVmode = static_cast<VITVMode>(Memory::Read32(guestPtr + 0x00));
        out.fbWidth = Memory::Read16(guestPtr + 0x04);
        out.efbHeight = Memory::Read16(guestPtr + 0x06);
        out.xfbHeight = Memory::Read16(guestPtr + 0x08);
        out.viXOrigin = Memory::Read16(guestPtr + 0x0a);
        out.viYOrigin = Memory::Read16(guestPtr + 0x0c);
        out.viWidth = Memory::Read16(guestPtr + 0x0e);
        out.viHeight = Memory::Read16(guestPtr + 0x10);
        out.xFBmode = static_cast<VIXFBMode>(Memory::Read32(guestPtr + 0x14));
        out.field_rendering = Memory::Read8(guestPtr + 0x18);
        out.aa = Memory::Read8(guestPtr + 0x19);

        for (size_t i = 0; i < 12; ++i) {
            out.sample_pattern[i][0] = Memory::Read8(guestPtr + 0x1a + static_cast<uint32_t>(i * 2));
            out.sample_pattern[i][1] = Memory::Read8(guestPtr + 0x1a + static_cast<uint32_t>(i * 2) + 1);
        }
        for (size_t i = 0; i < 7; ++i) {
            out.vfilter[i] = Memory::Read8(guestPtr + 0x32 + static_cast<uint32_t>(i));
        }
    } catch (const Memory::AccessViolation&) {
        return false;
    }

    return true;
}

struct ViState {
    bool initialized = false;
    uint32_t tvFormat = 0; // VIGetTvFormat returns VI_NTSC before VIInit
    uint32_t nextFrameBuffer = 0;
    uint32_t currentFrameBuffer = 0;
    uint32_t retraceCount = 0;
    bool black = false;
    uint32_t preRetraceCallback = 0;
    uint32_t postRetraceCallback = 0;
    uint32_t renderWidth = 640;
    uint32_t renderHeight = 480;
    uint32_t viXOrigin = 0;
    uint32_t viYOrigin = 0;
    uint32_t xfbWidth = 640;
    uint32_t xfbHeight = 480;
    bool fieldOdd = false;
    Clock::time_point lastRetrace = Clock::now();
    std::chrono::microseconds retraceInterval{16666us}; // ~60 Hz
    // Deterministic mode: the virtual tick of the last retrace (see det_clock.h); lastRetrace above
    // keeps real time for presentation only.
    uint64_t detLastRetraceTicks = 0;
    bool hasValidXfb = false; // True once we've received at least one GXCopyDisp
    uint32_t readyXfb = 0;    // XFB address from the most recent GXCopyDisp

    // VIConfigure/VISetNextFrameBuffer/VISetBlack only write pending values below; VIFlush arms them but
    // the commit happens at the next retrace, matching real VI hardware. A VIFlush called from a
    // pre-retrace callback therefore misses the imminent field and lands one field late.

    // Pending values (written by VISetNextFrameBuffer, VISetBlack, VIConfigure)
    uint32_t pendingNextFrameBuffer = 0;
    bool pendingBlack = false;
    // Matches the active-state default (NTSC before VIInit) and the pending
    // 16666us interval below; a flush before any VIConfigure must not commit
    // PAL timing onto an NTSC-interval state.
    uint32_t pendingTvFormat = 0;
    uint32_t pendingRenderWidth = 640;
    uint32_t pendingRenderHeight = 480;
    uint32_t pendingViXOrigin = 0;
    uint32_t pendingViYOrigin = 0;
    uint32_t pendingXfbWidth = 640;
    uint32_t pendingXfbHeight = 480;
    std::chrono::microseconds pendingRetraceInterval{16666us};
    // V-Sync: the interval the display lock wants for the next retrace (0 = the game's own interval).
    std::chrono::nanoseconds lockedInterval{0};
    
    // Set by VIFlush(); cleared after commit in AdvanceRetrace
    bool flushArmed = false;
};

std::mutex g_viMutex;
ViState g_vi;


// Guest-side state addresses used by the SDK's VI globals.
constexpr uint32_t kViInitializedFlagAddr   = 0x8043E650;  // IsInitialized (RE4)
constexpr uint32_t kViTvFormatAddr          = 0x8043E6C0;  // CurrTvMode (RE4)
constexpr uint32_t kViRenderWidthAddr       = 0x803873F4;  // HorVer.DispSizeX (RE4)
constexpr uint32_t kViRenderHeightAddr      = 0x803873F6;  // HorVer.DispSizeY (RE4)
constexpr uint32_t kViXfbWidthAddr          = 0x80387402;  // HorVer.FBSizeX (RE4)
constexpr uint32_t kViXfbHeightAddr         = 0x8038740C;  // Basara (earlier port 0x8038fafc)  // HorVer+0x1C (PanSizeY)
constexpr uint32_t kViRetraceCountAddr      = 0x8043E6FC;  // retraceCount (RE4); // matches VIWaitForRetrace/handler
constexpr uint32_t kViTimingGuardAddr       = 0x8043E65C;  // Basara (earlier port 0x8042a7cc)  // IsInitialized+0xC = __VIDimming_All_Clear in the earlier port (offset-matched; MKW name unverified)
constexpr uint32_t kViPreRetraceCallback    = 0x8043E6D0;  // PreCB (RE4)
constexpr uint32_t kViPostRetraceCallback   = 0x8043E6CC;  // PostCB (RE4)
constexpr uint32_t kViNextFrameBufferAddr   = 0x8043E6B8;  // Basara (earlier port 0x8042a828)  // CurrBufAddr in the SDK layout (offset-matched to MKW)
constexpr uint32_t kViNextFrameBufferHwAddr = 0x80387420;  // HorVer.bufAddr (RE4)
constexpr uint32_t kViRetraceQueueAddr      = 0x8043E6D8;  // retraceQueue (RE4); // Thread queue for VIWaitForRetrace

// (MKW gated the post-retrace callback on EGG::BaseSystem::sSystem at 0x80386F60; not used for the earlier port.)


// ============================================================================
// V-Sync display lock (Windows)
// ============================================================================
// With V-Sync on, presents wait for vblank. A game clock of exactly 60.000 Hz against a display that
// really runs at 59.94 (or 179.96 / 3) drops or repeats a frame every few seconds, and a full flip
// queue makes Present block. So the VI clock runs at exactly k display periods per retrace (k = 1 on a
// 60 Hz display, 3 at 180 Hz), with its phase pulled gently toward the middle of a vblank interval so
// each frame lands on the same vblank every time. The compositor reports the display's exact period
// and the time of its last vblank. Displays with no whole fraction near 60 (75, 144 Hz) keep the
// game's own clock.

struct DisplayLock {
    bool valid = false;
    int k = 0;
    std::chrono::nanoseconds period{0};
    Clock::time_point vblank{};
    Clock::time_point lastQuery{};
    bool logged = false;
};
DisplayLock g_displayLock;  // under g_viMutex

#if defined(__ANDROID__)
// The display's vsync on Android, from the Choreographer: a thread of its own with a looper takes
// every frame callback (the vsync's CLOCK_MONOTONIC time, steady_clock's clock on Android) and the
// refresh period. Started the first time V-Sync asks for it, then runs for the process's life.
namespace AndroidVsync {
std::atomic<int64_t> g_lastVsync{0};
std::atomic<int64_t> g_period{0};         // from the refresh rate callback
std::atomic<int64_t> g_measuredPeriod{0}; // from the gaps between callbacks, until then
std::atomic<bool> g_gaveUp{false};         // the game clock no longer follows the display (this session)
int64_t g_previous = 0;
int64_t g_gapList[32] = {};
int g_gaps = 0;

// The period from a batch of gaps between callbacks. Callbacks can skip vsyncs (a gap of two or
// more periods), and some phones report one now and then a fraction of a vsync off the grid (a
// Xiaomi 120 Hz LTPO in CubeEvil4's reports: a 2.2 ms gap, "448 Hz"). The shortest gap took the
// off-grid one; the median alone would take a skipped one when the thread is busy. So: the shortest
// gap that is at least three quarters of the median.
int64_t PeriodFromGaps(int64_t* gaps, int count) {
    std::sort(gaps, gaps + count);
    const int64_t median = gaps[count / 2];
    for (int i = 0; i < count; ++i) {
        if (gaps[i] * 4 >= median * 3) {
            return gaps[i];
        }
    }
    return median;
}

void OnFrame(int64_t frameTimeNanos, void* data) {
    auto* choreographer = static_cast<AChoreographer*>(data);
    g_lastVsync.store(frameTimeNanos, std::memory_order_release);
    // Paused (the app in the background, or its Back menu): nothing paces to the display, so a callback
    // every half second instead of every vsync. Android ended a backgrounded game for "excessive cpu"
    // (10.4 s in 300 s against a 2% limit, OPPO CPH2375, 2026-11-19); this thread was the one waking at
    // the refresh rate. The gaps of a pause are no period: the measurement starts over.
    if (HostSuspend::Paused()) {
        g_previous = 0;
        g_gaps = 0;
        AChoreographer_postFrameCallbackDelayed64(choreographer, OnFrame, choreographer, 500);
        return;
    }
    // A batch of 32 gaps gives the period (PeriodFromGaps); a gap of a second or more is a stall.
    if (g_previous != 0) {
        const int64_t gap = frameTimeNanos - g_previous;
        if (gap > 1'000'000 && gap < 1'000'000'000) {
            g_gapList[g_gaps++] = gap;
        }
        if (g_gaps == 32) {
            g_measuredPeriod.store(PeriodFromGaps(g_gapList, g_gaps), std::memory_order_release);
            g_gaps = 0;
        }
    }
    g_previous = frameTimeNanos;
    // The presenter's picture rhythm (aurora.cpp PictureRhythm) snaps each present to this grid.
    int64_t period = g_period.load(std::memory_order_acquire);
    if (period <= 0) period = g_measuredPeriod.load(std::memory_order_acquire);
    aurora_note_display_vsync(frameTimeNanos, period);
    AChoreographer_postFrameCallback64(choreographer, OnFrame, choreographer);
}

void OnRefreshRate(int64_t vsyncPeriodNanos, void*) {
    g_period.store(vsyncPeriodNanos, std::memory_order_release);
}

void Start() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            ALooper_prepare(0);
            AChoreographer* choreographer = AChoreographer_getInstance();
            if (choreographer == nullptr) {
                return;
            }
            // API 30; on Android 10 the period comes from the measured gaps between frame callbacks.
            using RegisterFn = void (*)(AChoreographer*, AChoreographer_refreshRateCallback, void*);
            if (const auto registerRefreshRate = reinterpret_cast<RegisterFn>(
                    dlsym(RTLD_DEFAULT, "AChoreographer_registerRefreshRateCallback"))) {
                registerRefreshRate(choreographer, OnRefreshRate, nullptr);
            }
            AChoreographer_postFrameCallback64(choreographer, OnFrame, choreographer);
            while (true) {
                ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
            }
        }).detach();
        // A display that never sends a vsync. moto g67 (Adreno 710, Android 16, 1.0 report): V-Sync on,
        // the Choreographer never called back, the screen stayed grey after the first frame and the
        // retraces stopped at 8, while the same phone ran with V-Sync off. Fifo presents wait on the same
        // vsync. When none came in 3 s of play (pauses not counted), presents stop waiting for it for
        // this session (the setting stays; the game keeps its own clock as without a display lock).
        std::thread([] {
            int playedMs = 0;
            while (playedMs < 3000) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                if (!HostSuspend::Paused() && !g_loadingWait.load(std::memory_order_acquire)) playedMs += 250;
            }
            // moto g57 power (Adreno 710, Android 16, 1.2 test, 14 of 20 starts): vsyncs did come, yet the
            // retraces stopped at 7 after the first frame and the screen stayed grey. 3 s of play is over
            // 100 retraces; fewer than 30 is the same stall, so the game clock leaves the display too.
            uint32_t retraces = 0;
            {
                std::lock_guard<std::mutex> lock(g_viMutex);
                retraces = g_vi.retraceCount;
            }
            const bool noVsync = g_lastVsync.load(std::memory_order_acquire) == 0;
            if ((noVsync || retraces < 30) && settings_overlay::VSync()) {
                RT_LOGF(RT_TAG_VI, "V-Sync: %s in 3 s; presents and the game clock no longer wait for the "
                                   "display (this session)\n",
                        noVsync ? "the display sent no vsync" : "retraces stalled");
                g_gaveUp.store(true, std::memory_order_release);
                {
                    // A stalled clock refreshes its lock only on a retrace: drop the lock here.
                    std::lock_guard<std::mutex> lock(g_viMutex);
                    g_displayLock.valid = false;
                    g_vi.lockedInterval = std::chrono::nanoseconds(0);
                }
                aurora_set_vsync(false);
            }
        }).detach();
    });
}

// The display period and the time of a recent vsync, once both are known.
bool Timing(int64_t* period, int64_t* vsync) {
    Start();
    *vsync = g_lastVsync.load(std::memory_order_acquire);
    *period = g_period.load(std::memory_order_acquire);
    if (*period <= 0) {
        *period = g_measuredPeriod.load(std::memory_order_acquire);
    }
    return *vsync != 0 && *period > 0;
}
} // namespace AndroidVsync
#endif

void RefreshDisplayLockLocked(Clock::time_point now) {
    DisplayLock& d = g_displayLock;
#if defined(__ANDROID__)
    const bool vsync = settings_overlay::VSync() && !AndroidVsync::g_gaveUp.load(std::memory_order_acquire);
#else
    const bool vsync = settings_overlay::VSync();
#endif
    if (!vsync) {
        d.valid = false;
        d.logged = false;
        return;
    }
    if (d.lastQuery != Clock::time_point{} && now - d.lastQuery < 250ms) {
        return;
    }
    d.lastQuery = now;
#if defined(_WIN32)
    // Test-only override (RE4_TEST_LATE_PICTURE_SLACK, unset in normal runs): sets AURORA_PICTURE_SLACK
    // after static init (like Android env.txt in SDL_main) to test lazy env reading.
    static const bool s_lateSlackApplied = [] {
        const char* v = std::getenv("RE4_TEST_LATE_PICTURE_SLACK");
        if (v != nullptr && v[0] != '\0') {
            _putenv_s("AURORA_PICTURE_SLACK", v);
        }
        return true;
    }();
    (void)s_lateSlackApplied;
    // Test-only override (RE4_TEST_VSYNC_HZ, unset in normal runs): synthetic display refresh grid
    // so 60 Hz V-Sync pacing can be tested on high-refresh desktop monitors.
    static const double s_testVsyncHz = [] {
        const char* v = std::getenv("RE4_TEST_VSYNC_HZ");
        if (v == nullptr || v[0] == '\0') return 0.0;
        const double hz = std::atof(v);
        return (hz >= 24.0 && hz <= 240.0) ? hz : 0.0;
    }();
    if (s_testVsyncHz > 0.0) {
        static const Clock::time_point s_testAnchor = Clock::now();
        const auto steadyNow = Clock::now();
        const auto period = std::chrono::nanoseconds(static_cast<int64_t>(std::llround(1e9 / s_testVsyncHz)));
        const int64_t elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(steadyNow - s_testAnchor).count();
        const int64_t steps = elapsedNs >= 0 ? (elapsedNs / period.count()) : 0;
        const auto vblank = s_testAnchor + std::chrono::nanoseconds(steps * period.count());
        const double hz = 1e9 / static_cast<double>(period.count());
        const int k = static_cast<int>(std::lround(hz / 60.0));
        d.valid = k >= 1 && k <= 8 && std::fabs(hz / k - 60.0) < 60.0 * 0.02;
        d.k = k;
        d.period = period;
        d.vblank = vblank;
        aurora_note_display_vsync(
            std::chrono::duration_cast<std::chrono::nanoseconds>(d.vblank.time_since_epoch()).count(),
            d.period.count());
        if (!d.logged) {
            d.logged = true;
            RT_LOGF(RT_TAG_VI, "V-Sync: display %.3f Hz (test), %s\n", hz,
                    d.valid ? (std::string("game clock locked at ") + std::to_string(k) + " refresh(es) per frame").c_str()
                            : "no whole fraction near 60 Hz; the game keeps its own clock");
        }
        return;
    }
    using GetTimingFn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
    static const GetTimingFn getTiming = [] {
        HMODULE dwm = ::LoadLibraryW(L"dwmapi.dll");
        return dwm != nullptr ? reinterpret_cast<GetTimingFn>(
                                    reinterpret_cast<void*>(::GetProcAddress(dwm, "DwmGetCompositionTimingInfo")))
                              : nullptr;
    }();
    DWM_TIMING_INFO info{};
    info.cbSize = sizeof(info);
    LARGE_INTEGER frequency{}, qpcNow{};
    const HRESULT result = getTiming != nullptr ? getTiming(nullptr, &info) : E_NOTIMPL;
    if (FAILED(result) || info.qpcRefreshPeriod == 0 || !::QueryPerformanceFrequency(&frequency) ||
        !::QueryPerformanceCounter(&qpcNow)) {
        if (!d.logged) {
            d.logged = true;
            RT_LOGF(RT_TAG_VI, "V-Sync: no display timing (0x%08lX); the game keeps its own clock\n",
                    static_cast<unsigned long>(result));
        }
        d.valid = false;
        return;
    }
    const auto steadyNow = Clock::now();
    const double nsPerTick = 1e9 / static_cast<double>(frequency.QuadPart);
    const auto period = std::chrono::nanoseconds(static_cast<int64_t>(info.qpcRefreshPeriod * nsPerTick));
    const double hz = 1e9 / static_cast<double>(period.count());
    const int k = static_cast<int>(std::lround(hz / 60.0));
    d.valid = k >= 1 && k <= 8 && std::fabs(hz / k - 60.0) < 60.0 * 0.02;
    d.k = k;
    d.period = period;
    d.vblank = steadyNow - std::chrono::nanoseconds(static_cast<int64_t>(
                               static_cast<double>(qpcNow.QuadPart - static_cast<LONGLONG>(info.qpcVBlank)) * nsPerTick));
    aurora_note_display_vsync(
        std::chrono::duration_cast<std::chrono::nanoseconds>(d.vblank.time_since_epoch()).count(),
        d.period.count());
    if (!d.logged) {
        d.logged = true;
        RT_LOGF(RT_TAG_VI, "V-Sync: display %.3f Hz, %s\n", hz,
                d.valid ? (std::string("game clock locked at ") + std::to_string(k) + " refresh(es) per frame").c_str()
                        : "no whole fraction near 60 Hz; the game keeps its own clock");
    }
#elif defined(__ANDROID__)
    int64_t periodNanos = 0, vsyncNanos = 0;
    if (!AndroidVsync::Timing(&periodNanos, &vsyncNanos)) {
        d.valid = false;  // the Choreographer's first callbacks are still to come
        return;
    }
    const auto period = std::chrono::nanoseconds(periodNanos);
    const double hz = 1e9 / static_cast<double>(periodNanos);
    const int k = static_cast<int>(std::lround(hz / 60.0));
    const bool valid = k >= 1 && k <= 8 && std::fabs(hz / k - 60.0) < 60.0 * 0.02;
    // A display that changes its rate (a 120 Hz phone settling on 60) is logged again.
    if (!d.logged || valid != d.valid || k != d.k) {
        d.logged = true;
        RT_LOGF(RT_TAG_VI, "V-Sync: display %.3f Hz, %s\n", hz,
                valid ? (std::string("game clock locked at ") + std::to_string(k) + " refresh(es) per frame").c_str()
                      : "no whole fraction near 60 Hz; the game keeps its own clock");
    }
    d.valid = valid;
    d.k = k;
    d.period = period;
    d.vblank = Clock::time_point(std::chrono::nanoseconds(vsyncNanos));
#else
    d.valid = false;
#endif
}

// The interval to the retrace after `retrace`: k display periods, nudged toward the target phase.
std::chrono::nanoseconds LockedIntervalAfter(Clock::time_point retrace) {
    const DisplayLock& d = g_displayLock;
    if (!d.valid || d.period.count() <= 0) {
        return std::chrono::nanoseconds(0);
    }
    const int64_t period = d.period.count();
    // Presents go out about 6.5 ms after their retrace (aurora's kNativePresentOffsetNanos): put that
    // moment halfway between two vblanks, the most room either way.
    constexpr int64_t kPresentOffset = 6'500'000;
    int64_t target = (period / 2 - kPresentOffset) % period;
    if (target < 0) target += period;
    int64_t phase = (std::chrono::duration_cast<std::chrono::nanoseconds>(retrace - d.vblank).count()) % period;
    if (phase < 0) phase += period;
    int64_t error = phase - target;
    if (error > period / 2) error -= period;
    if (error < -period / 2) error += period;
    const int64_t correction = std::clamp<int64_t>(-error / 20, -100'000, 100'000);
    return std::chrono::nanoseconds(period * d.k + correction);
}

std::chrono::microseconds IntervalForFormat(uint32_t tvFormat) {
    // NTSC-ish defaults to 60 Hz; PAL uses 50 Hz.
    return tvFormat == 1 ? 20000us : 16666us;
}

// Shared busy-wait budget for deadline-precise sleeps (matches Aurora's
// presenter spin window). Larger windows burn a core for no visible gain.
constexpr std::chrono::microseconds kFinalSpinWindow{500};

inline bool ViClockOptEnabled() noexcept {
    static const bool enabled = [] {
        const char* v = std::getenv("RE4_CLOCK_OPT");
        return v == nullptr || v[0] != '0';
    }();
    return enabled;
}

inline std::chrono::microseconds RetraceSpinBudget(std::chrono::microseconds requested) noexcept {
    static const int s_spinOverrideUs = [] {
        const char* v = std::getenv("RE4_RETRACE_SPIN_US");
        if (v != nullptr && v[0] != '\0') {
            return std::max(0, std::atoi(v));
        }
        // Android keeps the full requested spin because spin 0 skipped frames on Redmi
        // (18/40 vs 2/38 10 s windows); RE4_RETRACE_SPIN_US=0 turns it off for A/B tests.
        return -1;
    }();
    if (s_spinOverrideUs >= 0) {
        return std::min(requested, std::chrono::microseconds(s_spinOverrideUs));
    }
    return requested;
}

void SleepPreciselyUntil(Clock::time_point deadline, bool finishWithSpin = false,
                         std::chrono::microseconds spinWindow = 750us) {
    const auto now = Clock::now();
    if (now >= deadline) {
        return;
    }
    const auto effectiveSpin = finishWithSpin ? RetraceSpinBudget(spinWindow) : std::chrono::microseconds{0};
    const bool doSpin = finishWithSpin && effectiveSpin.count() > 0;
    const auto timerDeadline =
        doSpin && deadline - now > effectiveSpin ? deadline - effectiveSpin : deadline;
#if defined(_WIN32)
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    struct HighResolutionTimer {
        HANDLE handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_MODIFY_STATE | SYNCHRONIZE);
        ~HighResolutionTimer() {
            if (handle != nullptr) {
                CloseHandle(handle);
            }
        }
    };
    static thread_local HighResolutionTimer timer;
    if (timer.handle != nullptr) {
        const auto remaining100ns =
            std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(timerDeadline - now);
        LARGE_INTEGER due{};
        due.QuadPart = -std::max<int64_t>(remaining100ns.count(), 1);
        if (SetWaitableTimerEx(timer.handle, &due, 0, nullptr, nullptr, nullptr, 0) != FALSE) {
            WaitForSingleObject(timer.handle, INFINITE);
            if (!doSpin) {
                return;
            }
        }
    }
#elif defined(__linux__)
    {
        const int64_t targetNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            (doSpin ? timerDeadline : deadline).time_since_epoch()).count();
        if (targetNs > 0) {
            timespec ts{};
            ts.tv_sec = static_cast<time_t>(targetNs / 1000000000LL);
            ts.tv_nsec = static_cast<long>(targetNs % 1000000000LL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
            if (!doSpin) {
                return;
            }
        }
    }
#endif
    if (!doSpin) {
        std::this_thread::sleep_until(deadline);
        return;
    }
    if (Clock::now() < timerDeadline) {
        std::this_thread::sleep_until(timerDeadline);
    }
    // This runs only for the final fraction of a VI interval. Do not yield the
    // host thread here: a scheduler quantum is larger than the remaining
    // budget and would recreate the 17-18 ms sawtooth this path removes.
    while (Clock::now() < deadline) {
#if defined(_WIN32)
        YieldProcessor();
#elif defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#endif
    }
}

void ViSetR3(CpuContext* ctx, uint32_t value)
{
    if (ctx) {
        ctx->gpr[3] = value;
    }
}

void WriteGuestStateLocked() {
    try {
        Memory::Write8(kViInitializedFlagAddr, 1);
        Memory::Write8(kViTimingGuardAddr, 1);
        Memory::Write32(kViTvFormatAddr, g_vi.tvFormat);
        Memory::Write16(kViRenderWidthAddr, static_cast<uint16_t>(g_vi.renderWidth));
        Memory::Write16(kViRenderHeightAddr, static_cast<uint16_t>(g_vi.renderHeight));
        Memory::Write16(kViXfbWidthAddr, static_cast<uint16_t>(g_vi.xfbWidth));
        Memory::Write16(kViXfbHeightAddr, static_cast<uint16_t>(g_vi.xfbHeight));
        Memory::Write32(kViRetraceCountAddr, g_vi.retraceCount);
        Memory::Write32(kViPreRetraceCallback, g_vi.preRetraceCallback);
        Memory::Write32(kViPostRetraceCallback, g_vi.postRetraceCallback);
        // Write PENDING frame buffer to guest memory so SDK code sees the queued value
        Memory::Write32(kViNextFrameBufferAddr, g_vi.pendingNextFrameBuffer);
        Memory::Write32(kViNextFrameBufferHwAddr, g_vi.pendingNextFrameBuffer);
    } catch (const ::Memory::AccessViolation& e) {
        LogMemoryError(RT_TAG_VI, "WriteGuestStateLocked", e);
    }
}

// The interval to the next retrace: the display lock's while V-Sync holds one (NTSC only).
std::chrono::nanoseconds ActiveIntervalLocked() {
    if (g_vi.lockedInterval.count() > 0 && g_vi.tvFormat != 1) {
        return g_vi.lockedInterval;
    }
    return g_vi.retraceInterval;
}

uint64_t IntervalTicks(std::chrono::microseconds interval) {
    return TimeBaseContract::NanosecondsToTicks(
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count()));
}

void EnsureInitializedLocked() {
    if (g_vi.initialized) {
        return;
    }
    g_vi.initialized = true;
    g_vi.retraceInterval = IntervalForFormat(g_vi.tvFormat);
    g_vi.lastRetrace = Clock::now();
    g_vi.detLastRetraceTicks = DetClock::Now();
    WriteGuestStateLocked();
}

// GXRenderModeObj::viTVmode encodes the output family (0 NTSC, 1 PAL, 2 MPAL,
// 5 EURGB60) in bits [4:2].
uint32_t ExtractTvFormat(uint32_t tvMode) {
    return (tvMode >> 2) & 0x7;
}

// Re-entry guard to prevent AdvanceRetrace calling itself via OSWakeupThread -> SelectThread
static std::atomic<bool> s_inAdvanceRetrace{false};

// Set while VI_HLE_PresentFrame runs its seal/pace/pre-warm sequence. Guest callbacks
// serviced during that window (pace-loop alarms, GX timing polls) still see the stale
// hasValidXfb/g_auroraFrameActive flags; a retrace-context present fired from them would
// end the freshly pre-warmed empty frame and show it as a black frame group.
static std::atomic<bool> s_presentSequenceActive{false};

// Bring-up: frames the guest actually handed to the presenter (an XFB was ready), and a one-shot
// watchdog that dumps every guest thread's state if none arrived after 12 s and again after 30 s, so
// a boot that stalls in a wait loop shows where each thread is parked.
static std::atomic<uint32_t> s_presentedXfbFrames{0};

#ifdef __ANDROID__
// Basara bring-up: sample the guest host thread's native stack from the watchdog (no root for
// debuggerd). PCs are printed as libmain.so offsets; symbolize offline with llvm-symbolizer.
static std::atomic<pid_t> s_guestTid{0};
static uintptr_t s_samplePcs[48];
static std::atomic<int> s_sampleCount{-1};
static _Unwind_Reason_Code SampleUnwind(_Unwind_Context* uc, void* arg) {
    int& n = *static_cast<int*>(arg);
    if (n >= 48) return _URC_END_OF_STACK;
    s_samplePcs[n++] = _Unwind_GetIP(uc);
    return _URC_NO_REASON;
}
static void SampleSignalHandler(int) {
    int n = 0;
    _Unwind_Backtrace(SampleUnwind, &n);
    s_sampleCount.store(n, std::memory_order_release);
}
static void SampleThread(pid_t tid, const char* label, int round) {
    if (tid == 0) return;
    static bool installed = false;
    if (!installed) { installed = true; signal(SIGUSR2, SampleSignalHandler); }
    Dl_info self{};
    dladdr(reinterpret_cast<void*>(&SampleSignalHandler), &self);
    const uintptr_t base = reinterpret_cast<uintptr_t>(self.dli_fbase);
    s_sampleCount.store(-1);
    syscall(SYS_tgkill, getpid(), tid, SIGUSR2);
    for (int i = 0; i < 200 && s_sampleCount.load(std::memory_order_acquire) < 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const int n = s_sampleCount.load();
    std::ostringstream os;
    os << "[sample " << round << "] " << label << " tid " << tid << ":";
    for (int i = 0; i < n; ++i) {
        const uintptr_t pc = s_samplePcs[i];
        if (pc >= base && pc - base < 0x20000000u) os << " 0x" << std::hex << (pc - base);
        else os << " ?";
    }
    RT_LOG(RT_TAG_VI) << os.str() << std::endl;
}
#endif

#ifdef __ANDROID__
// Each thread's CPU time (utime + stime, clock ticks) from /proc/self/task, with its name.
static std::unordered_map<int, std::pair<std::string, uint64_t>> ThreadCpuTicks() {
    std::unordered_map<int, std::pair<std::string, uint64_t>> out;
    DIR* dir = opendir("/proc/self/task");
    if (dir == nullptr) return out;
    while (dirent* entry = readdir(dir)) {
        const int tid = std::atoi(entry->d_name);
        if (tid <= 0) continue;
        char path[64];
        std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
        FILE* file = std::fopen(path, "r");
        if (file == nullptr) continue;
        char buf[512];
        const size_t n = std::fread(buf, 1, sizeof(buf) - 1, file);
        std::fclose(file);
        buf[n] = '\0';
        const char* open = std::strchr(buf, '(');
        const char* close = std::strrchr(buf, ')');
        if (open == nullptr || close == nullptr || close[1] == '\0') continue;
        const char* p = close + 2;  // field 3 (state); utime and stime are fields 14 and 15
        for (int field = 3; *p != '\0' && field < 14; ++p) {
            if (*p == ' ') ++field;
        }
        unsigned long long utime = 0, stime = 0;
        if (std::sscanf(p, "%llu %llu", &utime, &stime) == 2) {
            out[tid] = {std::string(open + 1, close), utime + stime};
        }
    }
    closedir(dir);
    return out;
}

// After a minute of a pause, which threads took CPU time in it (once a pause): Android ends a
// backgrounded app over 2% (OPPO CPH2375, 2026-11-19), and only the game thread stops.
static void PausedCpuReport() {
    using Clock = std::chrono::steady_clock;
    static bool wasPaused = false, logged = false;
    static Clock::time_point since;
    static std::unordered_map<int, std::pair<std::string, uint64_t>> before;
    if (!HostSuspend::Paused()) {
        wasPaused = false;
        return;
    }
    const auto now = Clock::now();
    if (!wasPaused) {
        wasPaused = true;
        logged = false;
        since = now;
        before = ThreadCpuTicks();
        return;
    }
    if (logged || now - since < std::chrono::seconds(60)) return;
    logged = true;
    const double msPerTick = 1000.0 / static_cast<double>(sysconf(_SC_CLK_TCK));
    const double seconds = std::chrono::duration<double>(now - since).count();
    std::vector<std::pair<uint64_t, std::string>> rows;
    uint64_t total = 0;
    for (const auto& [tid, now_] : ThreadCpuTicks()) {
        const auto it = before.find(tid);
        const uint64_t was = it != before.end() ? it->second.second : 0;
        const uint64_t used = now_.second > was ? now_.second - was : 0;
        total += used;
        if (used != 0) rows.emplace_back(used, now_.first + "/" + std::to_string(tid));
    }
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string top;
    for (size_t i = 0; i < rows.size() && i < 8; ++i) {
        char item[96];
        std::snprintf(item, sizeof(item), " %s %.0f ms;", rows[i].second.c_str(), rows[i].first * msPerTick);
        top += item;
    }
    RT_LOGF(RT_TAG_VI, "[watchdog] paused %.0f s: %.0f ms cpu (%.2f%%):%s\n", seconds, total * msPerTick,
            total * msPerTick / (seconds * 10.0), top.c_str());
}

#endif

// A stall dump: every guest thread, then native stacks of the game thread and the GX thread. A game
// stuck in GXDrawDone waits on the GX thread, whose own stack shows what it waits for (title ->
// movie hang on a moto g57, Beta 11).
static void DumpStall() {
    std::ostringstream dump;
    Fiber::GuestFiberManager::DumpGuestThreads(dump);
    RT_LOG(RT_TAG_VI) << dump.str() << std::endl;
    if (AuroraGxThreadEnabled()) {
        char state[160];
        AuroraGxThreadDebugState(state, sizeof(state));
        RT_LOGF(RT_TAG_VI, "[watchdog] gx thread: %s\n", state);
    }
    {
        // The game also waits on the frame worker (settings_overlay::Draw, GXDrawDone): its step and
        // the presenter's (moto g57 hangs, 1.1).
        char state[320];
        AuroraRenderDebugState(state, sizeof(state));
        RT_LOGF(RT_TAG_VI, "[watchdog] render: %s\n", state);
    }
    {
        // Which submit the GPU stopped at and what it waited on (2.0 wip, frozen after the menu).
        static char vk[4096];
        AuroraVulkanDebugDump(vk, sizeof(vk));
        if (vk[0] != '\0') {
            RT_LOGF(RT_TAG_VI, "[watchdog] %s", vk);
        }
    }
#ifdef __ANDROID__
    const pid_t gxTid = static_cast<pid_t>(AuroraGxThreadTid());
    const pid_t workerTid = static_cast<pid_t>(AuroraFrameWorkerTid());
    const pid_t presenterTid = static_cast<pid_t>(AuroraPresenterTid());
    for (int round = 0; round < 6; ++round) {
        SampleThread(s_guestTid.load(), "game", round);
        SampleThread(gxTid, "gx", round);
        if (workerTid > 0) SampleThread(workerTid, "frame worker", round);
        if (presenterTid > 0) SampleThread(presenterTid, "presenter", round);
        std::this_thread::sleep_for(std::chrono::milliseconds(37));
    }
#endif
}

void StartStallWatchdogOnce() {
    static std::once_flag once;
#ifdef __ANDROID__
    if (s_guestTid.load() == 0) s_guestTid.store(static_cast<pid_t>(syscall(SYS_gettid)));
#endif
    std::call_once(once, [] {
        std::thread([] {
            const auto start = std::chrono::steady_clock::now();
            // PausedNanoseconds() is the session total, so compare it, not test it for zero: one
            // earlier pause muted every later stall dump (black screen on Redmi, 2026-11-14).
            const uint64_t pausedAtStart = HostSuspend::PausedNanoseconds();
            for (const int seconds : {12, 20}) {
                std::this_thread::sleep_until(start + std::chrono::seconds(seconds));
                const uint32_t frames = s_presentedXfbFrames.load(std::memory_order_relaxed);
                const bool black = g_vi.black;  // racy read; diagnostics only
                // Retraces tell a stopped VI clock from a stuck game; the disc counters tell a stuck
                // host read from a game that never asks (preload -1 = off). Racy reads, diagnostics only.
                const int64_t preload = DvdPreloadBytes();
                RT_LOGF(RT_TAG_VI,
                        "[watchdog] %d s: %u guest frame(s) presented, VI black=%d, retraces %u, disc reads %u, "
                        "preload %lld MiB\n",
                        seconds, frames, black ? 1 : 0, g_vi.retraceCount, DvdReadCount(),
                        static_cast<long long>(preload < 0 ? -1 : preload >> 20));
                if (frames > 2 && !black) {  // frames still flowing: not a stall
                    continue;
                }
                // A pause (app in the background) stops frames on purpose: not a stall. Except a boot
                // that never got past its first frames: a player facing a frozen grey screen opens the
                // menu or leaves before 12 s, and the stuck thread never reached the pause anyway, so
                // its dump still shows where it hangs (moto g67, 60 FPS switched back to off, 1.0).
                const bool bootStall = frames <= 2 && g_vi.retraceCount < 30;
                if (!bootStall && (HostSuspend::Paused() || g_loadingWait.load(std::memory_order_acquire) ||
                                   HostSuspend::PausedNanoseconds() != pausedAtStart)) {
                    RT_LOGF(RT_TAG_VI, "[watchdog] game was paused; no stall dump\n");
                    continue;
                }
                RT_LOGF(RT_TAG_VI, "[watchdog] stalled; guest threads:\n");
                DumpStall();
            }
            // Later hangs: frames stop for 5 s while the VI clock still runs (not paused): dump once
            // per hang, again only after frames flowed in between.
            uint32_t lastFrames = s_presentedXfbFrames.load(std::memory_order_relaxed);
            uint64_t lastPaused = HostSuspend::PausedNanoseconds();
            bool dumped = false;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
#ifdef __ANDROID__
                PausedCpuReport();
#endif
                const uint32_t frames = s_presentedXfbFrames.load(std::memory_order_relaxed);
                const uint64_t paused = HostSuspend::PausedNanoseconds();
                const bool pausedInWindow = paused != lastPaused;
                lastPaused = paused;
                if (frames != lastFrames) {
                    lastFrames = frames;
                    dumped = false;
                    continue;
                }
                if (dumped || HostSuspend::Paused() || g_loadingWait.load(std::memory_order_acquire) || pausedInWindow) {
                    continue;
                }
                dumped = true;
                RT_LOGF(RT_TAG_VI, "[watchdog] no frame for 5 s (retraces %u, disc reads %u); guest threads:\n",
                        g_vi.retraceCount, DvdReadCount());
                DumpStall();
            }
        }).detach();
    });
}

// (the earlier port logged its four pre-linked boot RELs and dScene_c scene switches here, from
// __OSModuleInfoList and 0x80428730; Basara has no such RELs and 0x80428730 is its .text.)

void AdvanceRetrace(CpuContext* ctx, Clock::time_point retraceStamp, bool serviceAurora) {
    // Prevent re-entry - this can happen if OSWakeupThread triggers SelectThread
    // which goes idle and calls ProcessTimerEvents again
    if (s_inAdvanceRetrace.exchange(true)) {
        return;
    }
    StartStallWatchdogOnce();

    uint32_t preCb = 0;
    uint32_t postCb = 0;
    uint32_t retraceValue = 0;
    bool hasXfbReady = false;
    uint32_t readyXfb = 0;
    uint32_t currentFb = 0;
    bool isBlack = false;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        
        // Commit pending state if VIFlush armed it (see ViState).
        if (g_vi.flushArmed) {
            // Commit pending -> active
            g_vi.nextFrameBuffer = g_vi.pendingNextFrameBuffer;
            g_vi.black = g_vi.pendingBlack;
            g_vi.tvFormat = g_vi.pendingTvFormat;
            g_vi.renderWidth = g_vi.pendingRenderWidth;
            g_vi.renderHeight = g_vi.pendingRenderHeight;
            g_vi.viXOrigin = g_vi.pendingViXOrigin;
            g_vi.viYOrigin = g_vi.pendingViYOrigin;
            g_vi.xfbWidth = g_vi.pendingXfbWidth;
            g_vi.xfbHeight = g_vi.pendingXfbHeight;
            g_vi.retraceInterval = g_vi.pendingRetraceInterval;
            
            // Clear flush armed flag
            g_vi.flushArmed = false;
            
        }
        
        g_vi.retraceCount++;
        g_vi.fieldOdd = !g_vi.fieldOdd;
        g_vi.currentFrameBuffer = g_vi.nextFrameBuffer;
        currentFb = g_vi.currentFrameBuffer;
        g_vi.lastRetrace = retraceStamp;
        RefreshDisplayLockLocked(Clock::now());
        g_vi.lockedInterval = LockedIntervalAfter(retraceStamp);
        retraceValue = g_vi.retraceCount;
        preCb = g_vi.preRetraceCallback;
        postCb = g_vi.postRetraceCallback;
        hasXfbReady = g_vi.hasValidXfb;
        readyXfb = g_vi.readyXfb;
        isBlack = g_vi.black;
        WriteGuestStateLocked();
    }

    // Deterministic mode: this retrace starts a frame. Fingerprint guest memory as the previous
    // frame left it, then latch every channel's input for the new one before any guest code reads it.
    if (DetClock::Enabled()) {
        DetHash::OnRetrace(retraceValue);
        FrameInput::Latch(retraceValue);
    }

    // Cheats (cheats.cpp) keep their guest writes applied, once a retrace on the guest thread.
    Cheats::Apply();
    // Auto-save (auto_save.cpp): the room-entry checkpoint written to its slot.
    AutoSave::OnRetrace();
    // Skip Boot and the launcher's Brightness (game_tweaks.cpp).
    GameTweaks::OnRetrace();

    // Wake up threads sleeping on the VI retrace queue (VIWaitForRetrace).
    // The retrace count has been incremented and written to guest memory.
    if (ctx) {
        // Bring-up trace: the first wakeups show whether a VIWaitForRetrace sleeper was queued and
        // whether waking it made the OS see a runnable thread.
        static int s_wakeLogs = 0;
        const bool logWake = s_wakeLogs < 6;
        uint32_t queueHead = 0;
        if (logWake) {
            Memory::TryRead32(kViRetraceQueueAddr, queueHead);
        }
        ctx->gpr[3] = kViRetraceQueueAddr;
        OSWakeupThread_HLE_801aaaa4(ctx);
        if (logWake) {
            ++s_wakeLogs;
            uint32_t runQueueBits = 0;
            Memory::TryRead32(0x8043E4E8u, runQueueBits);  // RunQueueBits (RE4)
            RT_LOGF(RT_TAG_VI, "[retrace %u] woke retrace queue (head 0x%08X) -> RunQueueBits 0x%08X\n",
                    retraceValue, queueHead, runQueueBits);
        }
    }

    if (serviceAurora) {
        // Process window events (but don't present - that happens in GXCopyDisp)
        UpdateAuroraAndProcessEvents();

        // Start a new Aurora frame if one isn't already active
        if (!g_auroraFrameActive.load(std::memory_order_acquire)) {
            if (BeginAuroraFrame()) {
                g_auroraFrameActive.store(true, std::memory_order_release);
            }
        }
    }

    static int s_cbLogs = 0;  // Basara bring-up
    if (s_cbLogs < 6) {
        RT_LOGF(RT_TAG_VI, "[retrace %u] preCb=0x%08X postCb=0x%08X\n", retraceValue, preCb, postCb);
    }
    // Async DVD reads whose completion waits for a retrace (dvd.cpp CompleteDvdRead).
    DVD_HLE_RunDeferredCallbacks();
    if (ctx) {
        // Basara: GX breakpoint interrupt, see GX_HLE_TakeBreakPtCallback (gx_stubs.cpp).
        if (const uint32_t bpCb = GX_HLE_TakeBreakPtCallback()) {
            InvokeIndirectCpu(bpCb, ctx);
        }
        ctx->gpr[3] = retraceValue;
        if (preCb) {
            InvokeIndirectCpu(preCb, ctx);
        }
        if (postCb) {
            // Mario Kart Wii gated this on EGG::BaseSystem::sSystem being non-null because its
            // callback dereferenced it during early boot. The earlier port has no BaseSystem (its EGG is the
            // older TSystem<...>), and none of its direct VISetPostRetraceCallback calls install a
            // callback, so follow the SDK: call whatever callback is set.
            InvokeIndirectCpu(postCb, ctx);
        }
    }

    // VISetBlack(TRUE) keeps frame submission running but shows only the clear color: GX render work is
    // skipped and Aurora's end_frame() clears to black, matching the hardware manual's "signal continues,
    // pixels go black" behavior. When not black, submission waits for hasXfbReady (GXCopyDisp done).
    if (serviceAurora && !s_presentSequenceActive.load(std::memory_order_acquire)) {
        const bool frameActive = g_auroraFrameActive.load(std::memory_order_acquire);
        const bool xfbMatches = (readyXfb != 0 && readyXfb == currentFb);
        const bool shouldPresentXfb = hasXfbReady && !isBlack && xfbMatches;
        const bool shouldPresentBlack = isBlack && frameActive;
        const bool shouldSubmit = frameActive && (shouldPresentXfb || shouldPresentBlack);

        if (shouldSubmit) {
            if (!isBlack || settings_overlay::StartupScreenVisible()) {
                // Normal presentation: draw overlay on top of GX content
                settings_overlay::Draw();
            }
            // Outside startup, VI black remains a pure black presentation.
            // Unpaced: this present already runs in retrace context.
            VI_HLE_PresentFrame(shouldPresentXfb, false);
        } else if (g_auroraFrameHadWork.load(std::memory_order_acquire) && !shouldPresentXfb && !isBlack) {
            // GX work is in progress but frame not complete - just poll window events
            // Don't call aurora_end_frame() as that would present incomplete work
            UpdateAuroraAndProcessEvents();
        }
    }

    if (s_cbLogs < 6) {
        ++s_cbLogs;
        RT_LOGF(RT_TAG_VI, "[retrace %u] done\n", retraceValue);
    }
    // Clear re-entry guard
    s_inAdvanceRetrace.store(false);
}

// Elastic retrace (RE4_ELASTIC_VSYNC=1 turns it on; off by default). Made for a game that steps once
// per retrace: a due retrace is held back while the game is busy (up to one more interval) and the grid
// moves to the instant it fires. RE4 steps every second retrace and counts them in its post-retrace
// callback (vsync_cnt, main.cpp), so on the fixed grid a 35 ms frame already has its two retraces when
// it ends and starts the next at once (~28 fps). Held, the first retrace slid to 33 ms, the second came
// at 50: 20 fps and slow motion on the Redmi (2026-11-11).
bool ElasticVsync() {
    static const bool on = [] {
        const char* v = std::getenv("RE4_ELASTIC_VSYNC");
        return v != nullptr && std::strcmp(v, "0") != 0;
    }();
    return on;
}

// Frameskip catch-up instant (VI_HLE_SetCatchUpRetrace); 0 = off, retraces stay on the VI grid.
std::atomic<int64_t> g_catchUpRetraceNanos{0};

bool AdvanceDueRetraces(CpuContext* ctx, int maxToProcess, bool serviceAurora, bool guestIdle = true,
                        bool allowCatchUp = false)
{
    bool advancedAny = false;

    if (DetClock::Enabled()) {
        for (int catchUpCount = 0; catchUpCount < maxToProcess; ++catchUpCount) {
            {
                std::lock_guard<std::mutex> lock(g_viMutex);
                if (!g_vi.initialized) {
                    return advancedAny;
                }
                const uint64_t due = g_vi.detLastRetraceTicks + IntervalTicks(g_vi.retraceInterval);
                if (DetClock::Now() < due) {
                    return advancedAny;
                }
                g_vi.detLastRetraceTicks = due;
            }
            AdvanceRetrace(ctx, Clock::now(), serviceAurora);
            advancedAny = true;
        }
        return advancedAny;
    }

    // A paused app (Android in the background) blocks the game here; the retrace clock then
    // skips the paused time instead of catching up on it.
    if (const uint64_t pausedNs = HostSuspend::OnRetrace(); pausedNs != 0) {
        std::lock_guard<std::mutex> lock(g_viMutex);
        g_vi.lastRetrace += std::chrono::nanoseconds(pausedNs);
    }

    for (int catchUpCount = 0; catchUpCount < maxToProcess; ++catchUpCount) {
        Clock::time_point target;
        auto now = Clock::now();
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            if (!g_vi.initialized) {
                return advancedAny;
            }
            const auto interval = ActiveIntervalLocked();
            target = g_vi.lastRetrace + interval;
            if (now < target) {
                // Frameskip catch-up: the game is behind, so its next step may start now.
                const int64_t earliest = g_catchUpRetraceNanos.load(std::memory_order_acquire);
                if (!allowCatchUp || catchUpCount != 0 || earliest == 0 ||
                    now.time_since_epoch() < std::chrono::nanoseconds(earliest)) {
                    return advancedAny;
                }
                target = now;
            }
            if (ElasticVsync()) {
                if (!guestIdle && now < target + interval) {
                    return advancedAny;
                }
                // Late by more than a couple of ms: re-phase the grid instead of catching up.
                if (now - target > std::chrono::milliseconds(2)) {
                    target = now;
                }
            }
        }

        AdvanceRetrace(ctx, target, serviceAurora);
        advancedAny = true;
    }

    return advancedAny;
}

} // namespace

// Force one retrace boundary to pass, whether or not its wall-clock deadline
// has arrived, so the guest's retrace callbacks (AsyncDisplay's counters and
// friends) run. VI_HLE_PollRetrace below is the time-driven counterpart.
void VI_HLE_ForceRetrace(CpuContext* ctx) {
    Clock::time_point target;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        target = g_vi.lastRetrace + ActiveIntervalLocked();
    }
    AdvanceRetrace(ctx, target, true);
}

bool VI_HLE_IsAdvancingRetrace() {
    return s_inAdvanceRetrace.load(std::memory_order_acquire);
}

void VI_HLE_SetLoadingWait(bool active) {
    g_loadingWait.store(active, std::memory_order_release);
}

void VI_HLE_ShiftClockAfterWait(uint64_t waitedNs) {
    if (waitedNs == 0) {
        return;
    }
    HostSuspend::AddPausedNanoseconds(waitedNs);
    std::lock_guard<std::mutex> lock(g_viMutex);
    if (g_vi.initialized) {
        g_vi.lastRetrace += std::chrono::nanoseconds(waitedNs);
    }
}

// Advance every retrace whose interval has already elapsed. Called from the game's own VI queries
// (VIGetRetraceCount, VIGetNextFrameBuffer, VIGetNextField) in the middle of its frame, so the game
// is busy there: an elastic retrace stays held for the idle loop. Treating these calls as idle let
// the held retrace fire mid-frame, the grid moved there, and the frame's VIWaitForRetrace then
// waited a whole fresh interval (Redmi battles: ~9 ms idle and 1.7 retraces a frame at 30-45 fps).
void VI_HLE_PollRetrace(CpuContext* ctx) {
    AdvanceDueRetraces(ctx, 8, true, false);
}

void VI_HLE_PollRetraceIdle(CpuContext* ctx) {
    AdvanceDueRetraces(ctx, 8, true, true, true);
}

void VI_HLE_SetCatchUpRetrace(int64_t earliestNanos) {
    g_catchUpRetraceNanos.store(earliestNanos, std::memory_order_release);
}

// From the middle of guest work (a GX call): an elastic retrace may still wait for the idle loop.
void VI_HLE_PollRetraceBusy(CpuContext* ctx) {
    AdvanceDueRetraces(ctx, 8, true, false);
}

void VI_HLE_ProcessRetracesDeferred(int maxToProcess) {
    // A wall-clock pump (GX work, host frame waits); deterministic mode delivers retraces only from
    // the scheduler and the guest's own VI calls.
    if (maxToProcess <= 0 || !OS_HLE_InterruptsEnabled() || DetClock::Enabled()) {
        return;
    }

    // This entry point runs from the middle of an arbitrary translated function
    // (GX__Begin's timing service, the host frame loop). Retrace callbacks are
    // an interrupt from that function's point of view, so they get a private
    // copy of its register file exactly as the hardware interrupt would.
    GuestInterruptCallbackContext interrupt;
    CpuContext* cpu = interrupt.get();

    // Host renderer ownership is not a guest critical section. Deliver due VI
    // callbacks at wall-clock cadence while suppressing thread switches and
    // all recursive Aurora/event work until the native GX call has unwound.
    OS_HLE_BeginDeferredGuestCallbacks();
    try {
        AdvanceDueRetraces(cpu, maxToProcess, false, false);
    } catch (...) {
        OS_HLE_EndDeferredGuestCallbacks();
        throw;
    }
    OS_HLE_EndDeferredGuestCallbacks();
}

uint64_t VI_HLE_DetNextRetraceTicks() {
    std::lock_guard<std::mutex> lock(g_viMutex);
    if (!g_vi.initialized) {
        return DetClock::kNever;
    }
    return g_vi.detLastRetraceTicks + IntervalTicks(g_vi.retraceInterval);
}

// RE4_LOG_FPS: the scheduler's sleeps waiting for the next retrace.
std::atomic<uint32_t> g_retracePollSleeps{0}, g_retracePollEntries{0};
std::atomic<uint64_t> g_retracePollSleepNanos{0};

void VI_HLE_WaitForNextRetracePoll() {
    Clock::time_point retraceDeadline;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        retraceDeadline = g_vi.lastRetrace + ActiveIntervalLocked();
    }
    // A frameskip catch-up retrace (VI_HLE_PollRetraceIdle) may be due before the regular one.
    if (const int64_t earliest = g_catchUpRetraceNanos.load(std::memory_order_acquire); earliest != 0) {
        retraceDeadline = std::min(retraceDeadline, Clock::time_point(std::chrono::nanoseconds(earliest)));
    }

    const auto now = Clock::now();
    if (now >= retraceDeadline) {
        return;
    }
    // Audio DMA and alarm queues still need regular service even when the VI
    // deadline is farther away. The high-resolution wait removes the 1 ms
    // scheduler overshoot when retrace is the next event.
    const bool retraceIsNext = retraceDeadline <= now + 1ms;
    g_retracePollEntries.fetch_add(1, std::memory_order_relaxed);
    SleepPreciselyUntil(retraceIsNext ? retraceDeadline : now + 1ms, retraceIsNext,
                        kFinalSpinWindow);
    g_retracePollSleeps.fetch_add(1, std::memory_order_relaxed);
    if (!ViClockOptEnabled() || VI_HLE_IdleTimingEnabled()) {
        g_retracePollSleepNanos.fetch_add(static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - now).count()), std::memory_order_relaxed);
    }
}

namespace {

// Retrace count consumed by the most recent paced present. This is a slot memo
// against the VI timeline, not a second clock: it only answers "did a retrace
// already elapse while this frame was being produced?". Producer-thread only.
uint32_t s_lastPacedRetraceCount = ~0u;

// Last presentation anchor handed to Aurora, in nanoseconds on the VI retrace
// grid. Guarantees consecutive sealed frames never share an anchor (see the
// comment at the stamping site). Producer-thread only, like the memo above.
uint64_t s_lastPresentAnchorNanos = 0;
uint64_t s_lastPresentEndNanos = 0;

// Sleeps to the same VI retrace boundary VIWaitForRetrace targets, servicing alarms every 1 ms so audio
// DMA and timers keep running, then delivers that retrace so guest logic starts exactly on the grid.
void PaceToRetraceBoundary(Clock::time_point deadline) {
    constexpr auto kServiceSlice = 1ms;
    for (;;) {
        const auto now = Clock::now();
        if (now >= deadline) {
            break;
        }
        if (deadline - now > kServiceSlice + kFinalSpinWindow) {
            SleepPreciselyUntil(now + kServiceSlice);
            OS_HLE_ProcessAlarmsDeferred(8);
            // Audio DMA is a 3 ms cadence and this wait is up to a full display
            // period long. Without a pump here the blocks that came due during
            // the wait are all delivered at once when the guest next reaches
            // idle, which the guest observes as AI slack jitter.
            Audio_HLE_PollDeferred();
            continue;
        }
        SleepPreciselyUntil(deadline, true, kFinalSpinWindow);
        break;
    }
    VI_HLE_ProcessRetracesDeferred(1);
}

} // namespace

// Single owner of the Aurora frame presentation sequence: seals the active frame, optionally paces the
// producer to the VI retrace boundary, and pre-warms the next frame. Paced from GXCopyDisp; unpaced for
// the retrace-context black/boot present path in AdvanceRetrace.
// RE4_LOG_FPS (debug.re4.logfps on Android): every two seconds, the frames presented and where
// each frame's time went: the game (guest code and GX command building), aurora_end_frame (encoding,
// submission, and waiting on the GPU when it falls behind) and pacing to the retrace. A game share near
// the frame budget is CPU-bound; a large end_frame share is GPU-bound.
struct FrameTimes {
    Clock::time_point windowStart{};
    Clock::time_point lastPresentEnd{};
    double gameMs = 0, endFrameMs = 0, paceMs = 0, worstMs = 0, sumSq = 0;
    int slow = 0;
    int frames = 0;
};

static bool LogFpsEnabled() {
    static const bool on = std::getenv("RE4_LOG_FPS") != nullptr;
    return on;
}

// The scheduler's idle time (no guest thread runnable, though its idle loop runs the audio DMA
// callbacks, which are guest code), and how many of those waits ended within a millisecond after a
// retrace: the game was waiting for the display.
std::atomic<uint64_t> g_idleNanos{0};
std::atomic<uint32_t> g_idleWaits{0}, g_idleRetraceEnds{0};

// The performance overlay (settings_overlay.cpp) needs the scheduler's idle time too.
static std::atomic<bool> g_overlayTiming{false};

bool VI_HLE_IdleTimingEnabled() {
    return LogFpsEnabled() || g_overlayTiming.load(std::memory_order_relaxed);
}

void VI_HLE_SetOverlayTiming(bool enabled) {
    g_overlayTiming.store(enabled, std::memory_order_relaxed);
}

// Guest thread only (the scheduler's), read by the fps log on the same thread.
std::array<uint64_t, 6> g_idleByEnder{};
std::array<uint32_t, 6> g_idleCountByEnder{};
std::unordered_map<uint32_t, uint64_t> g_idleByThread;
// dMain::mainThread's sleeps, by (wait queue, guest return address): wall time blocked, and the
// scheduler idle inside it.
struct MainWait {
    uint64_t blocked = 0, idle = 0;
    uint32_t count = 0;
};
std::unordered_map<uint64_t, MainWait> g_mainWaits;
std::atomic<uint64_t> g_idleNanosTotal{0};

uint64_t VI_HLE_IdleNanosTotal() {
    return g_idleNanosTotal.load(std::memory_order_relaxed);
}

static std::atomic<uint64_t> g_schedulerIdleNanos{0};

void VI_HLE_AddSchedulerIdle(uint64_t nanos) {
    g_schedulerIdleNanos.fetch_add(nanos, std::memory_order_relaxed);
}

uint32_t VI_HLE_PresentedFramesTotal() {
    return s_presentedXfbFrames.load(std::memory_order_relaxed);
}

// The display's refresh period while V-Sync has the game's clock locked to it, else 0: the
// frametime graph shows frame times in whole refreshes then (settings_overlay.cpp).
double VI_HLE_LockedDisplayPeriodMs() {
    std::lock_guard<std::mutex> lock(g_viMutex);
    return g_displayLock.valid ? std::chrono::duration<double, std::milli>(g_displayLock.period).count() : 0.0;
}

void VI_HLE_NoteMainThreadWait(uint32_t queue, uint32_t lr, uint64_t blockedNanos, uint64_t idleNanos) {
    MainWait& wait = g_mainWaits[(uint64_t{queue} << 32) | lr];
    wait.blocked += blockedNanos;
    wait.idle += idleNanos;
    ++wait.count;
}

void VI_HLE_NoteSchedulerIdle(uint64_t nanos, int ender, uint32_t thread) {
    if (ender >= 0 && ender < 6) {
        g_idleByEnder[ender] += nanos;
        ++g_idleCountByEnder[ender];
    }
    g_idleByThread[thread] += nanos;
    g_idleNanos.fetch_add(nanos, std::memory_order_relaxed);
    g_idleNanosTotal.fetch_add(nanos, std::memory_order_relaxed);
    g_idleWaits.fetch_add(1, std::memory_order_relaxed);
    Clock::time_point lastRetrace;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        lastRetrace = g_vi.lastRetrace;
    }
    if (Clock::now() - lastRetrace < std::chrono::milliseconds(1)) {
        g_idleRetraceEnds.fetch_add(1, std::memory_order_relaxed);
    }
}

void OS_HLE_TakeIdleSteps(uint64_t* out);
void Audio_HLE_TakeTickStats(uint64_t* pushNanos, uint64_t* callbackNanos, uint32_t* blocks);
uint32_t Audio_HLE_TakeMixDeferrals();
void Audio_HLE_TakeOutputStats(uint32_t* peak, uint32_t* clipped, double* diffRatio);
namespace AxDspHle {
void TakeMixStats(uint64_t* mixNanos, uint64_t* waitNanos, uint32_t* mixes, int* lastCpu);
}

// dvd.cpp: time in the game's disc reads since start, and their count.
uint64_t DvdReadNanosTotal();
uint32_t DvdReadCount();

void VI_HLE_PresentFrame(bool presentedXfb, bool paceToRetrace) {
    if (s_presentSequenceActive.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // Test-only jitter (RE4_TEST_FRAME_JITTER=<max ms>, unset in normal runs): sleep a random
    // 0..max ms on the game thread before handing off and waiting for retrace, to test presenter pacing.
    static const int s_testFrameJitterMs = [] {
        const char* v = std::getenv("RE4_TEST_FRAME_JITTER");
        if (v == nullptr || v[0] == '\0') return 0;
        const int ms = std::atoi(v);
        return ms > 0 ? ms : 0;
    }();
    if (s_testFrameJitterMs > 0 && presentedXfb && paceToRetrace && !DetClock::Enabled()) {
        static uint32_t s_jitterRng = 0x51A7F3C1u;
        s_jitterRng = s_jitterRng * 1664525u + 1013904223u;
        const uint32_t maxUs = static_cast<uint32_t>(s_testFrameJitterMs) * 1000u;
        const uint32_t sleepUs = static_cast<uint32_t>((static_cast<uint64_t>(s_jitterRng) * (maxUs + 1u)) >> 32);
        if (sleepUs > 0) {
            SleepPreciselyUntil(Clock::now() + std::chrono::microseconds(sleepUs), false);
        }
    }
    GuestProfiler::OnFramePresented();
    static FrameTimes times;
    const Clock::time_point presentStart = Clock::now();
    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    struct SequenceGuard {
        ~SequenceGuard() { s_presentSequenceActive.store(false, std::memory_order_release); }
    } sequenceGuard;
    if (presentedXfb) {
        s_presentedXfbFrames.fetch_add(1, std::memory_order_relaxed);
        // Lift the runtime's startup cover at the game's first visible frame. Mario Kart's
        // runtime lifted it from a StrapScene::CheckInput hook that auto-accepted its strap screen;
        // The earlier port shows its own Wii Strap screen instead, and the player presses A as on a console.
        static std::once_flag firstVisibleFrame;
        if (!g_vi.black) {
            std::call_once(firstVisibleFrame, [] {
                RT_LOGF(RT_TAG_VI, "first visible guest frame presented; lifting the startup cover\n");
                settings_overlay::NotifyStrapInputAccepted();
            });
        }
    }
    Clock::time_point paceDeadline{};
    bool paceThisFrame = false;
    // Deterministic mode paces in the scheduler's idle wait instead, and must not deliver the
    // retrace from here (PaceToRetraceBoundary does), so frames present as soon as they are sealed.
    if (DetClock::Enabled()) {
        paceToRetrace = false;
    }
    if (paceToRetrace) {
        uint64_t baseNanos = 0;
        uint64_t intervalNanos = 0;
        uint32_t retraceCount = 0;
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            EnsureInitializedLocked();
            paceDeadline = g_vi.lastRetrace + ActiveIntervalLocked();
            retraceCount = g_vi.retraceCount;
            baseNanos = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    g_vi.lastRetrace.time_since_epoch())
                    .count());
            intervalNanos = static_cast<uint64_t>(
                ActiveIntervalLocked().count());
        }
        // Hold the frame to its boundary only when no retrace elapsed during
        // its production. A frame that missed its boundary presents
        // immediately: hardware would quantize down to the next vblank here,
        // but free-running late frames matches the previous pacer and keeps a
        // heavy scene at e.g. 50 fps instead of hard 30.
        const uint32_t retracesElapsed = retraceCount - s_lastPacedRetraceCount;
        paceThisFrame = retracesElapsed == 0;
        s_lastPacedRetraceCount = retraceCount;
        // With interpolation on, a game frame of N retraces (RE4: 2 in play, 1 in its menus) is the
        // period the inserted slots fill, and it kept up when no more than N retraces went by. Off,
        // the period stays one retrace, as before.
        const uint64_t retraceNanos = intervalNanos;
        const uint32_t frameRetraces = aurora_frame_generation_active() ? GameTweaks::RetracesPerFrame() : 1u;
        const uint64_t periodNanos = retraceNanos * frameRetraces;
        // aurora_report_producer_paced needs a different signal than the pace-wait above: the guest
        // self-paces via VIWaitForRetrace, so one retrace per produced frame is the healthy locked-60
        // cadence, and zero only happens when production outruns VI. "Kept up" means <=1 retrace
        // elapsed; 2+ means a boundary was missed, so Aurora seals that frame without its interpolated
        // slots (a windowed backstop lowers the slot target only under sustained overload).
        aurora_report_producer_paced(retracesElapsed <= frameRetraces);
        // Frameskip Auto: a game frame that took more retraces than the game asks for (system_vcnt)
        // leaves the next one undrawn, but only when the renderer held it back: the game waited over
        // 3 ms on the frame worker, or the GPU took over 90% of the game frame. A frame late from the
        // game's own CPU work gains nothing from an undrawn picture; skipping it only doubled the gap
        // (Redmi, 30 fps: late frames with game cpu 16 ms, render wait 0.3 ms, stutter with Auto).
        {
            static uint64_t s_skipWait = 0, s_skipGpu = 0, s_skipGpuFrames = 0, s_skipPrepare = 0;
            AuroraFrameWorkerTotals fw{};
            aurora_get_frame_worker_totals(&fw);
            const uint64_t waited = fw.producerWaitNanos - s_skipWait;
            const uint64_t gpuFrames = fw.gpuFrames - s_skipGpuFrames;
            const uint64_t gpuAvg = gpuFrames != 0 ? (fw.gpuNanos - s_skipGpu) / gpuFrames : 0;
            const uint64_t prepared = fw.prepareNanos - s_skipPrepare;
            s_skipWait = fw.producerWaitNanos;
            s_skipGpu = fw.gpuNanos;
            s_skipGpuFrames = fw.gpuFrames;
            s_skipPrepare = fw.prepareNanos;
            const uint32_t gameRetraces = GameTweaks::RetracesPerFrame();
            // GPU timestamps fill the frame on a down-clocked Adreno whatever the load (see
            // kDynGpuPressurePrepareMs), so the GPU counts only while the worker also waits in prepare
            // for an in-flight frame.
            const bool gpuBound = gpuAvg * 10 > retraceNanos * gameRetraces * 9 && prepared > 2000000u;
            const bool rendererBound = waited > 3000000u || gpuBound;
            aurora_report_frame_late(retracesElapsed > gameRetraces && rendererBound);
        }
        // Cutscenes keep real time (GitHub #41: voices ahead of the picture). An event counts its own
        // frames (29.97 a second) and starts its voice stream once, which then plays on the audio clock.
        // RE4's main loop drops the retraces a late frame ran over (vsync_cnt = 0), so every late frame
        // left the picture further behind the voice (Redmi r104s00: 28.5 game fps, ~0.5 s per 10 s).
        // In an event, a game behind real time gets its next retraces at once (catch-up) until it is
        // level again. A stall over 1 s (loading) is forgiven instead of raced through.
        // RE4_EVENT_CATCHUP=0 turns it off; the drift is logged at the end of every event either way.
        {
            static const bool s_catchUpOn = [] {
                const char* v = std::getenv("RE4_EVENT_CATCHUP");
                return v == nullptr || v[0] != '0';
            }();
            static bool s_inEvent = false;
            static Clock::time_point s_evStart{};
            static uint64_t s_evFrames = 0, s_evCatchUpFrames = 0;
            static int64_t s_evMaxBehind = 0, s_evForgiven = 0;
            const Clock::time_point evNow = Clock::now();
            const int64_t frameNanos =
                static_cast<int64_t>(retraceNanos) * static_cast<int64_t>(GameTweaks::RetracesPerFrame());
            if (!GameTweaks::EventRunning() || frameNanos <= 0) {
                if (s_inEvent) {
                    const int64_t wall = std::chrono::duration_cast<std::chrono::nanoseconds>(evNow - s_evStart).count();
                    const int64_t behind = wall - s_evForgiven - static_cast<int64_t>(s_evFrames) * frameNanos;
                    RT_LOGF(RT_TAG_VI,
                            "event clock: %llu frames in %.2f s, picture behind real time %.0f ms at the end "
                            "(max %.0f), %llu catch-up frames, %.0f ms of stalls forgiven, catch-up %s\n",
                            static_cast<unsigned long long>(s_evFrames), wall / 1e9, behind / 1e6,
                            s_evMaxBehind / 1e6, static_cast<unsigned long long>(s_evCatchUpFrames),
                            s_evForgiven / 1e6, s_catchUpOn ? "on" : "off (RE4_EVENT_CATCHUP=0)");
                    VI_HLE_SetCatchUpRetrace(0);
                }
                s_inEvent = false;
            } else if (!s_inEvent) {
                s_inEvent = true;
                s_evStart = evNow;
                s_evFrames = s_evCatchUpFrames = 0;
                s_evMaxBehind = s_evForgiven = 0;
            } else {
                ++s_evFrames;
                const int64_t wall = std::chrono::duration_cast<std::chrono::nanoseconds>(evNow - s_evStart).count();
                int64_t behind = wall - s_evForgiven - static_cast<int64_t>(s_evFrames) * frameNanos;
                if (behind > 1000000000) {
                    s_evForgiven += behind;
                    behind = 0;
                }
                s_evMaxBehind = std::max(s_evMaxBehind, behind);
                const bool catchUp = s_catchUpOn && behind > frameNanos / 2;
                if (catchUp) {
                    ++s_evCatchUpFrames;
                }
                VI_HLE_SetCatchUpRetrace(
                    catchUp ? std::chrono::duration_cast<std::chrono::nanoseconds>(evNow.time_since_epoch()).count()
                            : 0);
            }
        }
#if defined(__ANDROID__) || defined(__linux__)
        {
            // Late frames against on-time ones: the game thread's own CPU time, its waits for the GX
            // thread and the frame worker, and the wall time between two of these points. Shows
            // whether a late frame did more work or waited on the renderer (logged every 10 s).
            struct Split { uint64_t frames = 0; double cpu = 0, gxWait = 0, renderWait = 0, wall = 0; };
            static Split s_late, s_onTime;
            static uint64_t s_lastCpu = 0, s_lastGxWait = 0, s_lastRenderWait = 0;
            static Clock::time_point s_lastPoint{}, s_lastLog{};
            timespec ts{};
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
            const uint64_t cpuNow = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + ts.tv_nsec;
            const uint64_t gxWaitNow = AuroraGxProducerWaitTotalNanos();
            AuroraFrameWorkerTotals worker{};
            aurora_get_frame_worker_totals(&worker);
            const Clock::time_point now = Clock::now();
            if (s_lastPoint != Clock::time_point{}) {
                Split& split = retracesElapsed > frameRetraces ? s_late : s_onTime;
                ++split.frames;
                split.cpu += (cpuNow - s_lastCpu) / 1e6;
                split.gxWait += (gxWaitNow - s_lastGxWait) / 1e6;
                split.renderWait += (worker.producerWaitNanos - s_lastRenderWait) / 1e6;
                split.wall += std::chrono::duration<double, std::milli>(now - s_lastPoint).count();
            } else {
                s_lastLog = now;
            }
            s_lastCpu = cpuNow;
            s_lastGxWait = gxWaitNow;
            s_lastRenderWait = worker.producerWaitNanos;
            s_lastPoint = now;
            if (now - s_lastLog >= std::chrono::seconds(10) && s_late.frames + s_onTime.frames != 0) {
                const auto avg = [](const Split& x, double v) { return x.frames ? v / x.frames : 0.0; };
                RT_LOGF(RT_TAG_VI,
                        "late frames: %llu of %llu; a late one: wall %.1f ms, game cpu %.1f, waited gx %.1f, "
                        "render %.1f; an on-time one: wall %.1f, game cpu %.1f, waited gx %.1f, render %.1f\n",
                        static_cast<unsigned long long>(s_late.frames),
                        static_cast<unsigned long long>(s_late.frames + s_onTime.frames), avg(s_late, s_late.wall),
                        avg(s_late, s_late.cpu), avg(s_late, s_late.gxWait), avg(s_late, s_late.renderWait),
                        avg(s_onTime, s_onTime.wall), avg(s_onTime, s_onTime.cpu), avg(s_onTime, s_onTime.gxWait),
                        avg(s_onTime, s_onTime.renderWait));
                s_late = {};
                s_onTime = {};
                s_lastLog = now;
            }
        }
#endif
#if MKW_FP_SINGLE_FAST && defined(__aarch64__)
        // On arm64 the single-precision fast paths take guest FPSCR[NI] from FPCR.FZ alone, with
        // AH clear (SB3Utage a76f149). Verify once a frame on the game thread and restore if drifted.
        {
            const uint32_t fpcr = MkwGetHostFpControl();
            if (((fpcr & kMkwFpControlFlushToZeroBits) != 0) != g_mkwHostNiActive ||
                (fpcr & kMkwFpControlGuestClearBits) != 0) [[unlikely]] {
                static bool s_fpcrLogged = false;
                if (!s_fpcrLogged) {
                    s_fpcrLogged = true;
                    RT_LOGF(RT_TAG_RUNTIME, "fp: FPCR %08x on the game thread disagreed with guest NI %s; set again\n",
                            fpcr, g_mkwHostNiActive ? "on" : "off");
                }
                MkwApplyHostNiMode(g_mkwHostNiActive ? 0x4u : 0u);
            }
        }
#endif
        // Stamp the sealed frame's presentation schedule so Aurora paces interpolated slots against
        // this same VI timeline. Anchor to the NEXT retrace boundary, not the period just produced,
        // since slots anchored to the current period would already be expired by seal time. Encoding
        // overruns are corrected by sliding the whole slot group forward onto a later boundary of this
        // same grid, so this stays the single cadence authority. Anchors must also be strictly
        // monotonic: two frames sealed before lastRetrace advances would collide on one boundary and
        // burst-present, so a colliding anchor steps onto the next grid point instead of repeating it.
        // RE4_PRESENT_DRAIN=0 keeps the legacy monotonic cursor (A/B); default ON drains an
        // ahead-of-real-time 60 FPS anchor back to normal depth by skipping one in-between slot
        // per frame (1 vsync reclaimed/frame) without burst-presenting. 30 FPS stays untouched.
        static const bool s_presentDrain = [] {
            const char* v = std::getenv("RE4_PRESENT_DRAIN");
            const bool on = v == nullptr || v[0] != '0';
            RT_LOGF(RT_TAG_VI, "present anchor drain: %s\n", on ? "on" : "off (RE4_PRESENT_DRAIN=0)");
            return on;
        }();
        const uint64_t rawAnchorNanos = baseNanos + retraceNanos;
        uint64_t anchorNanos = rawAnchorNanos;
        bool pushed = false;
        bool drained = false;
        if (s_presentDrain && aurora_frame_generation_active() && frameRetraces > 1u) {
            const bool producerLate = retracesElapsed > frameRetraces;
            pushed = s_lastPresentEndNanos != 0 && rawAnchorNanos + retraceNanos / 2u < s_lastPresentEndNanos;
            if (pushed) {
                anchorNanos = s_lastPresentEndNanos;
                drained = !producerLate;
                s_lastPresentEndNanos = anchorNanos + retraceNanos;
            } else {
                s_lastPresentEndNanos = anchorNanos + (producerLate ? retraceNanos : periodNanos);
            }
        } else {
            pushed = s_lastPresentAnchorNanos != 0 && anchorNanos <= s_lastPresentAnchorNanos;
            if (pushed) {
                anchorNanos = s_lastPresentAnchorNanos + periodNanos;
            }
            s_lastPresentEndNanos = anchorNanos + periodNanos;
        }
        s_lastPresentAnchorNanos = anchorNanos;
        aurora_set_present_drain(drained);
        aurora_set_present_schedule(anchorNanos, periodNanos);
        static const bool s_sixtyDiagVi = [] {
            const char* v = std::getenv("RE4_60FPS_DIAG");
            return v != nullptr && v[0] == '1';
        }();
        if (s_sixtyDiagVi) {
            static Clock::time_point s_dStart{};
            static uint32_t s_dFrames = 0, s_dLate = 0, s_dRetraces = 0, s_dDrained = 0;
            static uint64_t s_dLastLateSeal = 0, s_dLastUnsafe = 0, s_dLastSkip = 0;
            const auto dNow = Clock::now();
            if (s_dStart == Clock::time_point{}) s_dStart = dNow;
            ++s_dFrames;
            if (retracesElapsed > frameRetraces) ++s_dLate;
            s_dRetraces += retracesElapsed;
            if (drained) ++s_dDrained;
            const double span = std::chrono::duration<double>(dNow - s_dStart).count();
            if (span >= 1.0) {
                AuroraFrameInterpolationDiagnostics d{};
                aurora_get_frame_interpolation_diagnostics(&d);
                const uint64_t skipTot = aurora_skipped_frames_total();
                RT_LOGF(RT_TAG_VI,
                        "[60diag-vi] span=%.2fs game=%.1ffps late=%u/%u retrAvg=%.2f lateSeal=%llu unsafe=%llu "
                        "fskip=%llu drainProd=%u held(menu/rifle/adapt)=%d/%d/%d slots=%u/%u\n",
                        span, s_dFrames / span, s_dLate, s_dFrames,
                        s_dFrames ? static_cast<double>(s_dRetraces) / s_dFrames : 0.0,
                        static_cast<unsigned long long>(d.lateSealDrops >= s_dLastLateSeal ? d.lateSealDrops - s_dLastLateSeal : d.lateSealDrops),
                        static_cast<unsigned long long>(d.framesReplayUnsafe >= s_dLastUnsafe ? d.framesReplayUnsafe - s_dLastUnsafe : d.framesReplayUnsafe),
                        static_cast<unsigned long long>(skipTot - s_dLastSkip), s_dDrained,
                        GameTweaks::MenuScreen() ? 1 : 0, GameTweaks::RifleHold() ? 1 : 0,
                        DisplaySettings::SixtyHeldForPerformance() ? 1 : 0, d.activeSamples, d.targetSamples);
                s_dStart = dNow;
                s_dFrames = s_dLate = s_dRetraces = s_dDrained = 0;
                s_dLastLateSeal = d.lateSealDrops;
                s_dLastUnsafe = d.framesReplayUnsafe;
                s_dLastSkip = skipTot;
            }
        }
        {
            static Clock::time_point s_anchorLogStart{};
            static uint32_t s_anchorFrames = 0, s_anchorPushed = 0, s_anchorDrained = 0;
            static uint32_t s_anchorStreak = 0, s_anchorMaxStreak = 0;
            static double s_anchorLeadMaxMs = 0.0;
            const Clock::time_point logNow = Clock::now();
            if (s_anchorLogStart == Clock::time_point{}) s_anchorLogStart = logNow;
            ++s_anchorFrames;
            if (pushed) {
                ++s_anchorPushed;
                ++s_anchorStreak;
                if (s_anchorStreak > s_anchorMaxStreak) s_anchorMaxStreak = s_anchorStreak;
            } else {
                s_anchorStreak = 0;
            }
            if (drained) ++s_anchorDrained;
            const double leadMs = anchorNanos > rawAnchorNanos
                                      ? static_cast<double>(anchorNanos - rawAnchorNanos) / 1e6
                                      : 0.0;
            if (leadMs > s_anchorLeadMaxMs) s_anchorLeadMaxMs = leadMs;
            if (logNow - s_anchorLogStart >= std::chrono::seconds(5)) {
                // Only windows that pushed an anchor: a steady game stays out of console.log.
                if (s_anchorPushed != 0) RT_LOGF(RT_TAG_VI,
                        "present anchor: pushed %u/%u frames (drained %u), streak %u (max %u), lead %.1f ms (max %.1f ms)\n",
                        s_anchorPushed, s_anchorFrames, s_anchorDrained, s_anchorStreak, s_anchorMaxStreak, leadMs, s_anchorLeadMaxMs);
                s_anchorLogStart = logNow;
                s_anchorFrames = s_anchorPushed = s_anchorDrained = s_anchorMaxStreak = 0;
                s_anchorLeadMaxMs = 0.0;
            }
        }
    } else {
        // Retrace-context presents (VI black, boot) have no display period of
        // their own to subdivide; present as soon as the frame is ready. The
        // schedule grid is gone, so the anchor cursor must not constrain the
        // next paced frame.
        s_lastPresentAnchorNanos = 0;
        s_lastPresentEndNanos = 0;
        aurora_set_present_drain(false);
        aurora_set_present_schedule(0, 0);
    }

    const Clock::time_point endFrameStart = Clock::now();
    aurora_end_frame();
    const Clock::time_point paceStart = Clock::now();
    if (paceThisFrame) {
        PaceToRetraceBoundary(paceDeadline);
        std::lock_guard<std::mutex> lock(g_viMutex);
        s_lastPacedRetraceCount = g_vi.retraceCount;
    }
    // The work this frame took: from the previous frame's end to this present, minus the scheduler's
    // idle waits (the game waiting for the retrace or a sleep).
    if (presentedXfb) {
        static Clock::time_point s_boostLastEnd{};
        static uint64_t s_boostLastIdle = 0;
        const uint64_t idle = g_schedulerIdleNanos.load(std::memory_order_relaxed);
        if (s_boostLastEnd != Clock::time_point{}) {
            const int64_t span =
                std::chrono::duration_cast<std::chrono::nanoseconds>(paceStart - s_boostLastEnd).count();
            const int64_t work = span - static_cast<int64_t>(idle - s_boostLastIdle);
            CpuBoost::ReportFrameWork(work > 0 ? static_cast<uint64_t>(work) : 0);
        }
        s_boostLastEnd = Clock::now();
        s_boostLastIdle = idle;
    }
    // Always on: a frame that took over 20 ms (a dropped frame at 60) goes to the log with where the
    // time went, so a report of drops on someone's machine comes with its cause. At most 30 a minute.
    if (presentedXfb) {
        static Clock::time_point s_lastEnd{}, s_windowStart{};
        static int s_logged = 0;
        static uint64_t s_lastGx = 0, s_lastDvd = 0;
        static uint32_t s_lastDvdReads = 0;
        const uint64_t gxTotal = AuroraGxProcessNanosTotal();
        const double gxMs = (gxTotal - s_lastGx) / 1e6;
        s_lastGx = gxTotal;
        const uint64_t dvdTotal = DvdReadNanosTotal();
        const uint32_t dvdReads = DvdReadCount();
        const double dvdMs = (dvdTotal - s_lastDvd) / 1e6;
        const uint32_t frameReads = dvdReads - s_lastDvdReads;
        s_lastDvd = dvdTotal;
        s_lastDvdReads = dvdReads;
        // Page faults and this thread's own CPU time over the frame: a slow frame with the thread
        // mostly off the CPU and no faults was taken away by the system, not spent in the game.
        static unsigned s_lastFaults = 0;
        static double s_lastUser = 0, s_lastKernel = 0;
        const unsigned faults = GuestProfiler::ProcessPageFaults();
        double user = 0, kernel = 0;
        GuestProfiler::ThreadCpuMs(&user, &kernel);
        const unsigned frameFaults = faults - s_lastFaults;
        const double frameUser = user - s_lastUser, frameKernel = kernel - s_lastKernel;
        // Time the thread was ready but waited for a core (schedstat run_delay): off-CPU time that is
        // not in it was spent blocked (a lock, a wait on another thread). 1.1 reports: 14-17 ms of a
        // late 35-40 ms frame off the CPU on Redmi, OPPO CPH1933 and CPH2565, cause unknown.
        double frameRunQueue = -1.0;
#if defined(__linux__)
        {
            static double s_lastRunQueue = -1.0;
            double runQueue = -1.0;
            if (FILE* f = std::fopen("/proc/thread-self/schedstat", "r")) {
                unsigned long long run = 0, wait = 0;
                if (std::fscanf(f, "%llu %llu", &run, &wait) == 2) runQueue = wait / 1e6;
                std::fclose(f);
            }
            if (runQueue >= 0.0 && s_lastRunQueue >= 0.0) frameRunQueue = runQueue - s_lastRunQueue;
            s_lastRunQueue = runQueue;
        }
#endif
        s_lastFaults = faults;
        s_lastUser = user;
        s_lastKernel = kernel;
        const Clock::time_point now = Clock::now();
        if (s_lastEnd != Clock::time_point{}) {
            const double frame = ms(now - s_lastEnd);
            if (now - s_windowStart > std::chrono::minutes(1)) {
                s_windowStart = now;
                s_logged = 0;
            }
            // Always on, every 10 s: the 1.2 logs had only slow frames, so a player's report could not
            // say how fast the game ran. Shown pictures a second, frameskip skips, frame and thread-cpu
            // averages, frames over 20 ms.
            {
                static Clock::time_point s_sumStart{};
                static uint32_t s_sumFrames = 0, s_sumSlow = 0;
                static double s_sumMs = 0, s_sumCpu = 0;
                static uint64_t s_sumSkipBase = 0, s_sumStepBase = 0;
                if (s_sumStart == Clock::time_point{}) {
                    s_sumStart = now;
                }
                ++s_sumFrames;
                s_sumSlow += frame > 20.0 ? 1u : 0u;
                s_sumMs += std::min(frame, 2000.0);
                s_sumCpu += frameUser + frameKernel;
                const double span = std::chrono::duration<double>(now - s_sumStart).count();
                if (span >= 10.0) {
                    uint64_t steps = 0, skipped = aurora_skipped_frames_total();
                    RT_LOGF(RT_TAG_VI,
                            "summary %.0f s: %.1f fps shown, %.1f steps/s (%llu skipped), frame %.1f ms, "
                            "thread cpu %.1f ms, %u frames over 20 ms\n",
                            span, s_sumFrames / span, (steps - s_sumStepBase) / span,
                            static_cast<unsigned long long>(skipped - s_sumSkipBase), s_sumMs / s_sumFrames,
                            s_sumCpu / s_sumFrames, s_sumSlow);
                    if (TranslatedFunctionRegistry::RawDispatchMemoStatsEnabled()) {
                        uint64_t lookups = 0, misses = 0;
                        TranslatedFunctionRegistry::TakeRawDispatchMemoStats(lookups, misses);
                        const double missPct = lookups != 0 ? (100.0 * static_cast<double>(misses) / static_cast<double>(lookups)) : 0.0;
                        RT_LOGF(RT_TAG_VI,
                                "dispatch memo %.0f s: %llu lookups, %llu misses (%.2f%%)\n",
                                span,
                                static_cast<unsigned long long>(lookups),
                                static_cast<unsigned long long>(misses),
                                missPct);
                    }
                    // Frame interpolation (60 FPS switch): of the frames sealed since the last line, how
                    // many were too late for their slot, could not replay, or matched few draws.
                    if (aurora_get_frame_gen_lite()) {
                        static uint64_t s_w = 0, s_r = 0, s_c = 0;
                        uint64_t w = 0, r = 0, c = 0;
                        aurora_get_frame_gen_lite_stats(&w, &r, &c);
                        RT_LOGF(RT_TAG_VI, "60 fps lite: %.1f reprojected/s, %.1f repeated/s (%llu cuts)\n",
                                (w - s_w) / span, (r - s_r) / span, static_cast<unsigned long long>(c - s_c));
                        s_w = w, s_r = r, s_c = c;
                    }
                    if (aurora_get_frame_interpolation_fps() != 0) {
                        static AuroraFrameInterpolationDiagnostics s_lastDiag{};
                        AuroraFrameInterpolationDiagnostics d{};
                        aurora_get_frame_interpolation_diagnostics(&d);
                        if (d.framesSealed < s_lastDiag.framesSealed) {
                            s_lastDiag = {};
                        }
                        AuroraPresentTiming timing{};
                        aurora_get_present_timing(&timing);
                        static uint64_t s_lastMotion = 0;
                        const double motionFps = (timing.totalNewMotionCount - s_lastMotion) / span;
                        s_lastMotion = timing.totalNewMotionCount;
                        RT_LOGF(RT_TAG_VI,
                                "interpolation %u fps: %.1f new pictures/s, %llu frames sealed, %llu late, %llu replay unsafe, %llu low "
                                "match, slots %u/%u, last frame %u/%u draws matched, %llu blended (%llu jumps kept)\n",
                                d.targetFps, motionFps,
                                static_cast<unsigned long long>(d.framesSealed - s_lastDiag.framesSealed),
                                static_cast<unsigned long long>(d.lateSealDrops - s_lastDiag.lateSealDrops),
                                static_cast<unsigned long long>(d.framesReplayUnsafe - s_lastDiag.framesReplayUnsafe),
                                static_cast<unsigned long long>(d.framesLowMatch - s_lastDiag.framesLowMatch),
                                d.activeSamples, d.targetSamples, d.matches, d.candidates,
                                static_cast<unsigned long long>(d.blendDraws - s_lastDiag.blendDraws),
                                static_cast<unsigned long long>(d.blendJumps - s_lastDiag.blendJumps));
                        s_lastDiag = d;
                    }
                    s_sumStart = now;
                    s_sumFrames = s_sumSlow = 0;
                    s_sumMs = s_sumCpu = 0;
                    s_sumStepBase = steps;
                    s_sumSkipBase = skipped;
                }
            }
            if (frame > 20.0 && frame < 2000.0 && s_logged++ < 30) {
                RT_LOGF(RT_TAG_VI,
                        "slow frame %.1f ms: game %.2f (gx %.2f, disc %.2f in %u reads), present %.2f, "
                        "end_frame %.2f, pace %.2f; thread cpu %.1f user + %.1f kernel, waited for a core %.1f, "
                        "%u page faults\n",
                        frame, ms(presentStart - s_lastEnd), gxMs, dvdMs, frameReads,
                        ms(endFrameStart - presentStart),
                        ms(paceStart - endFrameStart), ms(now - paceStart), frameUser, frameKernel, frameRunQueue,
                        frameFaults);
            }
        }
        s_lastEnd = now;
    }
    if (presentedXfb) {
        static Clock::time_point s_lastAudioPoll{};
        const Clock::time_point pollNow = Clock::now();
        if (s_lastAudioPoll == Clock::time_point{} || ms(pollNow - s_lastAudioPoll) >= 1000.0) {
            s_lastAudioPoll = pollNow;
            AudioBackend::Instance().PollUnderruns();
        }
    }
    if (LogFpsEnabled() && presentedXfb) {
        const Clock::time_point now = Clock::now();
        if (times.lastPresentEnd != Clock::time_point{}) {
            const double game = ms(presentStart - times.lastPresentEnd) + ms(endFrameStart - presentStart);
            const double frame = ms(now - times.lastPresentEnd);
            times.gameMs += game;
            times.endFrameMs += ms(paceStart - endFrameStart);
            times.paceMs += ms(now - paceStart);
            times.worstMs = std::max(times.worstMs, frame);
            times.sumSq += frame * frame;
            times.slow += frame > 20.0 ? 1 : 0;
            ++times.frames;
        } else {
            times.windowStart = now;
        }
        times.lastPresentEnd = now;
        const double window = ms(now - times.windowStart);
        if (window >= 2000.0 && times.frames > 0) {
            const double n = times.frames;
            uint64_t gxNanos = 0, lockNanos = 0, draws = 0;
            AuroraTakeGxStats(&gxNanos, &lockNanos, &draws);
            uint64_t copies = 0, creates = 0;
            AuroraTakeCopyStats(&copies, &creates);
            RT_LOGF(RT_TAG_VI,
                    "fps %.1f: game %.2f ms (gx %.2f ms, lock wait %.2f ms, %.0f draws, %.1f copies, %.1f new copy "
                    "textures), end_frame %.2f ms, pace %.2f ms, worst frame %.1f ms, jitter %.2f ms, %d over 20 ms\n",
                    n * 1000.0 / window, times.gameMs / n, gxNanos / 1e6 / n, lockNanos / 1e6 / n, draws / n,
                    copies / n, creates / n, times.endFrameMs / n, times.paceMs / n, times.worstMs,
                    std::sqrt(std::max(0.0, times.sumSq / n - (window / n) * (window / n))), times.slow);
            {
                // The game's own steps (main loop passes), drawn or skipped: its speed, against 60.
                static uint64_t s_lastSteps = 0, s_lastSkipped = 0;
                uint64_t steps = 0, skipped = aurora_skipped_frames_total();
                const double windowSteps = static_cast<double>(steps - s_lastSteps);
                RT_LOGF(RT_TAG_VI, "game steps %.1f a second (speed %.0f%%), %llu skipped draws\n",
                        windowSteps * 1000.0 / window, windowSteps * 1000.0 / window / 60.0 * 100.0,
                        static_cast<unsigned long long>(skipped - s_lastSkipped));
                s_lastSteps = steps;
                s_lastSkipped = skipped;
            }
            const uint32_t waits = g_idleWaits.exchange(0, std::memory_order_relaxed);
            const uint32_t retraceEnds = g_idleRetraceEnds.exchange(0, std::memory_order_relaxed);
            static uint32_t s_windowRetraceCount = 0;
            uint32_t retraceCount = 0;
            {
                std::lock_guard<std::mutex> lock(g_viMutex);
                retraceCount = g_vi.retraceCount;
            }
            RT_LOGF(RT_TAG_VI,
                    "idle %.2f ms a frame in %.1f waits, %.0f%% of them ending at a retrace; %.2f retraces a frame\n",
                    g_idleNanos.exchange(0, std::memory_order_relaxed) / 1e6 / n, waits / n,
                    waits ? 100.0 * retraceEnds / waits : 0.0,
                    s_windowRetraceCount ? (retraceCount - s_windowRetraceCount) / n : 0.0);
            s_windowRetraceCount = retraceCount;
            static const char* const kEnders[] = {"sleep timer", "audio", "retrace", "fiber timer", "alarm",
                                                  "already runnable"};
            std::string enders;
            for (int i = 0; i < 6; ++i) {
                if (g_idleCountByEnder[i] == 0) continue;
                char part[96];
                std::snprintf(part, sizeof(part), " %s %.2f ms in %.1f;", kEnders[i], g_idleByEnder[i] / 1e6 / n,
                              g_idleCountByEnder[i] / n);
                enders += part;
            }
            std::vector<std::pair<uint32_t, uint64_t>> threads(g_idleByThread.begin(), g_idleByThread.end());
            std::sort(threads.begin(), threads.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            std::string waiters;
            for (size_t i = 0; i < threads.size() && i < 4; ++i) {
                char part[64];
                std::snprintf(part, sizeof(part), " %08X %.2f ms;", threads[i].first, threads[i].second / 1e6 / n);
                waiters += part;
            }
            RT_LOGF(RT_TAG_VI, "idle ended by (a frame):%s thread that waited:%s\n", enders.c_str(), waiters.c_str());
            std::vector<std::pair<uint64_t, MainWait>> mainWaits(g_mainWaits.begin(), g_mainWaits.end());
            std::sort(mainWaits.begin(), mainWaits.end(),
                      [](const auto& a, const auto& b) { return a.second.blocked > b.second.blocked; });
            for (size_t i = 0; i < mainWaits.size() && i < 5; ++i) {
                const MainWait& wait = mainWaits[i].second;
                const uint32_t lr = static_cast<uint32_t>(mainWaits[i].first);
                RT_LOGF(RT_TAG_VI, "main thread slept %.2f ms a frame (%.2f idle, %.1f times) on queue %08X from %08X\n",
                        wait.blocked / 1e6 / n, wait.idle / 1e6 / n, wait.count / n,
                        static_cast<uint32_t>(mainWaits[i].first >> 32), lr);
            }
            {
                uint64_t mixNanos = 0, mixWaitNanos = 0;
                uint32_t mixes = 0;
                int mixCpu = -1;
                AxDspHle::TakeMixStats(&mixNanos, &mixWaitNanos, &mixes, &mixCpu);
                RT_LOGF(RT_TAG_VI, "audio mix: %.2f ms a frame in %.1f mixes (%.3f ms each, last on cpu %d), guest waited %.2f ms\n",
                        mixNanos / 1e6 / n, mixes / n, mixes ? mixNanos / 1e6 / mixes : 0.0, mixCpu,
                        mixWaitNanos / 1e6 / n);
                uint64_t steps[7] = {};
                OS_HLE_TakeIdleSteps(steps);
                RT_LOGF(RT_TAG_VI, "retrace poll sleeps: %.2f ms a frame in %.1f (%.1f begun)\n",
                        g_retracePollSleepNanos.exchange(0) / 1e6 / n, g_retracePollSleeps.exchange(0) / n,
                        g_retracePollEntries.exchange(0) / n);
                RT_LOGF(RT_TAG_VI, "idle loop (ms a frame): sleep timers %.2f, audio %.2f, retrace %.2f, fiber timers %.2f, "
                        "alarms %.2f, wait %.2f; %.1f passes\n", steps[0] / 1e6 / n, steps[1] / 1e6 / n, steps[2] / 1e6 / n,
                        steps[3] / 1e6 / n, steps[4] / 1e6 / n, steps[5] / 1e6 / n, steps[6] / n);
                uint64_t pushNanos = 0, callbackNanos = 0;
                uint32_t blocks = 0;
                Audio_HLE_TakeTickStats(&pushNanos, &callbackNanos, &blocks);
                RT_LOGF(RT_TAG_VI, "audio blocks: %.1f a frame, speaker push %.2f ms, AI callback %.2f ms (%.3f ms each), %u mix overlaps\n",
                        blocks / n, pushNanos / 1e6 / n, callbackNanos / 1e6 / n,
                        blocks ? callbackNanos / 1e6 / blocks : 0.0, Audio_HLE_TakeMixDeferrals());
                // The speaker: audio pushed against the window's length (less means the game runs
                // slower than real time), and pushes that found the output already empty (crackle).
                const AudioBackend::Stats out = AudioBackend::Instance().TakeStats();
                if (out.stretching) {
                    // Stretched: played vs pushed is the tempo at work; gaps are silences (input ran
                    // out), skips jumps over a backlog too long to catch up on.
                    RT_LOGF(RT_TAG_VI, "audio out: %.0f ms pushed, %.0f ms played in %.0f ms, tempo %.2f-%.2f, "
                            "%u gaps, %u skips, lowest backlog %.1f ms, %u reopens, %u xruns\n", out.pushedMs,
                            out.playedMs, window, out.minTempo, out.maxTempo, out.empty, out.dropped,
                            out.minQueuedMs, out.reopens, out.xruns);
                } else {
                    RT_LOGF(RT_TAG_VI, "audio out: %.0f ms pushed in %.0f ms, %u pushes, %u found it empty, %u "
                            "dropped full, lowest queue %.1f ms\n", out.pushedMs, window, out.pushes, out.empty,
                            out.dropped, out.minQueuedMs);
                }
                // What the game mixed: its loudest sample, samples stuck at full scale, and the share
                // of energy near the top of the band (normal audio < 0.5; 2-4 is noise). Noisy voices
                // are AX voice frames that mixed to loud near-Nyquist noise, with the last one's kind.
                uint32_t peak = 0, clipped = 0;
                double hf = 0.0;
                Audio_HLE_TakeOutputStats(&peak, &clipped, &hf);
                uint32_t voiceFormat = 0, voiceRatio = 0, voiceRms = 0;
                const uint32_t noisyVoices = AxDspHle::TakeNoisyVoiceStats(&voiceFormat, &voiceRatio, &voiceRms);
                char last[96] = "";
                if (noisyVoices) {
                    std::snprintf(last, sizeof(last), " (last: format %#x, %.0f Hz, rms %u)", voiceFormat,
                                  voiceRatio * 32000.0 / 65536.0, voiceRms);
                }
                const uint32_t limited = AxDspHle::TakeLimitedFrames();
                RT_LOGF(RT_TAG_VI, "audio level: peak %u, %u clipped samples, %u limited frames, hf %.2f, "
                        "%u noisy voice frames%s\n",
                        peak, clipped, limited, hf, noisyVoices, last);
            }
            {
                // The renderer: the frame worker's time a cycle, of which preparing the next frame (where a
                // GPU that is behind holds it), and the game thread's wait for it.
                static AuroraFrameWorkerTotals s_lastWorker{};
                AuroraFrameWorkerTotals worker{};
                aurora_get_frame_worker_totals(&worker);
                const uint64_t cycles = worker.cycles - s_lastWorker.cycles;
                RT_LOGF(RT_TAG_VI, "render: worker %.2f ms a cycle (prepare %.2f) in %llu cycles, game waited %.2f ms "
                        "a frame, %u shaders queued\n",
                        cycles ? (worker.busyNanos - s_lastWorker.busyNanos) / 1e6 / cycles : 0.0,
                        cycles ? (worker.prepareNanos - s_lastWorker.prepareNanos) / 1e6 / cycles : 0.0,
                        static_cast<unsigned long long>(cycles),
                        (worker.producerWaitNanos - s_lastWorker.producerWaitNanos) / 1e6 / n,
                        aurora_get_queued_pipeline_count());
                s_lastWorker = worker;
                {
                    char texReport[256];
                    aurora_texture_memory_report(texReport, sizeof(texReport));
                    RT_LOGF(RT_TAG_VI, "textures: %s\n", texReport);
                }
                if (AuroraGxThreadEnabled()) {
                    // RE4_GX_THREAD=1: what the producer handed over a frame, why it waited for the GX
                    // thread (draw done, begin/end frame, queries, copies, settings, other) and for how long.
                    uint64_t chunks = 0, closures = 0, bytes = 0, waitNanos = 0, busyNanos = 0;
                    uint64_t syncs[7] = {};
                    AuroraTakeGxThreadStats(&chunks, &closures, &bytes, syncs, 7, &waitNanos, &busyNanos);
                    RT_LOGF(RT_TAG_VI, "gx thread: busy %.2f ms, game waited %.2f ms a frame; %.1f chunks (%.0f KB), "
                            "%.1f calls a frame; syncs a frame: drawdone %.1f, begin %.1f, end %.1f, query %.1f, "
                            "copy %.1f, settings %.1f, other %.1f\n",
                            busyNanos / 1e6 / n, waitNanos / 1e6 / n, chunks / double(n), bytes / 1024.0 / n,
                            closures / double(n), syncs[0] / double(n), syncs[1] / double(n), syncs[2] / double(n),
                            syncs[3] / double(n), syncs[4] / double(n), syncs[5] / double(n), syncs[6] / double(n));
                }
                const SystemStats sys = SampleSystemStats();
                std::string clusters;
                for (const int mhz : sys.clusterMHz) {
                    clusters += clusters.empty() ? "" : "/";
                    clusters += std::to_string(mhz);
                }
#if defined(__ANDROID__)
                const int cpu = sched_getcpu();
#else
                const int cpu = -1;
#endif
                RT_LOGF(RT_TAG_VI, "system: game thread on cpu %d, process cpu %.0f%% of %d cores, clusters %s MHz, "
                        "cpu %.0f C, gpu %d%% %d MHz %.0f C, ram free %.2f GB, battery %.0f C, "
                        "thermal headroom %.2f status %d%s\n",
                        cpu, sys.processCpuPercent, sys.cores, clusters.c_str(), sys.cpuTempC, sys.gpuBusyPercent,
                        sys.gpuMHz, sys.gpuTempC, sys.ramAvailableBytes / 1073741824.0, sys.batteryTempC,
                        Thermal::Headroom(), Thermal::Status(), Thermal::Hot() ? " (hot)" : "");
            }
            g_mainWaits.clear();
            g_idleByEnder.fill(0);
            g_idleCountByEnder.fill(0);
            g_idleByThread.clear();
            times = FrameTimes{};
            times.windowStart = now;
            times.lastPresentEnd = now;
        }
    }
    settings_overlay::AdvancePresentedFrame();
    g_auroraFrameActive.store(false, std::memory_order_release);
    g_auroraFrameHadWork.store(false, std::memory_order_release);
    if (presentedXfb) {
        std::lock_guard<std::mutex> lock(g_viMutex);
        g_vi.hasValidXfb = false;
        g_vi.readyXfb = 0;
    }
    // Pre-warm the next frame so subsequent GX work has a valid frame context.
    {
        UpdateAuroraAndProcessEvents();
        if (BeginAuroraFrame()) {
            g_auroraFrameActive.store(true, std::memory_order_release);
        }
    }
}

// -----------------------------------------------------------------------------
// VI_HLE_SetXfbReady - Called by GXCopyDisp to signal EFB->XFB copy completed.
// This marks that we now have valid framebuffer data to present.
// -----------------------------------------------------------------------------
void VI_HLE_SetXfbReady(uint32_t xfbAddr) {
    std::lock_guard<std::mutex> lock(g_viMutex);
    g_vi.hasValidXfb = true;
    g_vi.readyXfb = xfbAddr;
    if (g_vi.currentFrameBuffer == 0 && g_vi.nextFrameBuffer == 0) {
        g_vi.currentFrameBuffer = xfbAddr;
        g_vi.nextFrameBuffer = xfbAddr;
        g_vi.pendingNextFrameBuffer = xfbAddr;
        WriteGuestStateLocked();
    } else if (g_vi.nextFrameBuffer != xfbAddr) {
        g_vi.nextFrameBuffer = xfbAddr;
        g_vi.pendingNextFrameBuffer = xfbAddr;
    }
}

// VIInit (0x801BC7A0) and its lower-level helper __VIInit (0x801BC5A0) both
// program MMIO at 0xCC0020xx on hardware. We skip all hardware access and seed
// the same defaults instead, so the two entry points share one body.
static void SeedViStateForInit(CpuContext* ctx, const char* who)
{
    RT_LOG(RT_TAG_VI) << who << " called: seeding VI state (HLE)" << std::endl;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
    }
    ViSetR3(ctx, 0);
}

extern "C" void VIInit_HLE_801b94a4(CpuContext* ctx)
{
    SeedViStateForInit(ctx, "VIInit_801b94a4");
}
PPC_NATIVE_OVERRIDE_VOID(8018B734, VIInit_HLE_801b94a4, (CpuContext* ctx), (ctx));

extern "C" void __VIInit_HLE_801b9294(CpuContext* ctx)
{
    SeedViStateForInit(ctx, "__VIInit_801b9294");
}
PPC_NATIVE_OVERRIDE_VOID(8018B524, __VIInit_HLE_801b9294, (CpuContext* ctx), (ctx));

// -----------------------------------------------------------------------------
// Helper stubs referenced by VIInit switch cases (case D variants).
// These are hardware-specific; treat as no-ops to keep control flow intact.
// -----------------------------------------------------------------------------
extern "C" void VIInit_caseD_0_HLE_801b9934(CpuContext* ctx)
{
    (void)ctx;
    RT_LOG(RT_TAG_VI) << "VIInit_caseD_0_801b9934 stubbed" << std::endl;
}

extern "C" void VIInit_caseD_1_HLE_801b993c(CpuContext* ctx)
{
    (void)ctx;
    RT_LOG(RT_TAG_VI) << "VIInit_caseD_1_801b993c stubbed" << std::endl;
}

extern "C" void VIInit_caseD_2_HLE_801b9944(CpuContext* ctx)
{
    (void)ctx;
    RT_LOG(RT_TAG_VI) << "VIInit_caseD_2_801b9944 stubbed" << std::endl;
}

// -----------------------------------------------------------------------------
// VISetPreRetraceCallback (0x801BC3E0)
// -----------------------------------------------------------------------------
extern "C" void VISetPreRetraceCallback_HLE_801b90f4(CpuContext* ctx)
{
    const uint32_t newCb = ctx ? ctx->gpr[3] : 0;
    uint32_t prev = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        prev = g_vi.preRetraceCallback;
        g_vi.preRetraceCallback = newCb;
        WriteGuestStateLocked();
    }
    ViSetR3(ctx, prev);
}
PPC_NATIVE_OVERRIDE_VOID(8018B394, VISetPreRetraceCallback_HLE_801b90f4, (CpuContext* ctx), (ctx));

// -----------------------------------------------------------------------------
// VISetPostRetraceCallback (0x801BC430)
// -----------------------------------------------------------------------------
extern "C" void VISetPostRetraceCallback_HLE_801b9138(CpuContext* ctx)
{
    const uint32_t newCb = ctx ? ctx->gpr[3] : 0;
    uint32_t prev = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        prev = g_vi.postRetraceCallback;
        g_vi.postRetraceCallback = newCb;
        WriteGuestStateLocked();
    }
    ViSetR3(ctx, prev);
}
PPC_NATIVE_OVERRIDE_VOID(8018B3D8, VISetPostRetraceCallback_HLE_801b9138, (CpuContext* ctx), (ctx));

// -----------------------------------------------------------------------------
// VIGetDTVStatus (0x801BE070)
// Reads DTV status from VI hardware (MMIO 0xCC00206E). Stub to "not ready".
// -----------------------------------------------------------------------------
extern "C" void VIGetDTVStatus_HLE_801bad38(CpuContext* ctx)
{
    ViSetR3(ctx, 0); // return 0 -> not ready / disabled
}
PPC_NATIVE_OVERRIDE_VOID(8018CF94, VIGetDTVStatus_HLE_801bad38, (CpuContext* ctx), (ctx));

// -----------------------------------------------------------------------------
// VIConfigure & related helpers: translate GXRenderModeObj into guest globals.
// -----------------------------------------------------------------------------
extern "C" void VIConfigure_HLE_801b9f6c(CpuContext* ctx)
{
    // One read of the guest GXRenderModeObj serves both the VI pending state and
    // aurora, rather than unpacking the same 0x39 bytes twice.
    const uint32_t renderModePtr = ctx ? ctx->gpr[3] : 0;
    GXRenderModeObj renderMode{};
    if (!ReadGuestRenderModeObj(renderModePtr, renderMode)) {
        RT_LOG(RT_TAG_VI) << "VIConfigure: invalid GXRenderModeObj pointer 0x"
                  << std::hex << renderModePtr << std::dec << std::endl;
        ViSetR3(ctx, 0);
        return;
    }

    const uint32_t decodedTvFormat =
        ExtractTvFormat(static_cast<uint32_t>(renderMode.viTVmode));
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();

        // Write to PENDING state - will be committed on next retrace after VIFlush
        g_vi.pendingTvFormat = decodedTvFormat;
        g_vi.pendingRetraceInterval = IntervalForFormat(g_vi.pendingTvFormat);
        g_vi.pendingRenderWidth =
            renderMode.viWidth != 0 ? renderMode.viWidth : renderMode.fbWidth;
        g_vi.pendingRenderHeight =
            renderMode.viHeight != 0 ? renderMode.viHeight : renderMode.xfbHeight;
        g_vi.pendingViXOrigin = renderMode.viXOrigin;
        g_vi.pendingViYOrigin = renderMode.viYOrigin;
        g_vi.pendingXfbWidth = renderMode.fbWidth;
        g_vi.pendingXfbHeight =
            renderMode.xfbHeight != 0 ? renderMode.xfbHeight : renderMode.efbHeight;
    }

    ::VIConfigure(&renderMode);

    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(8018C118, VIConfigure_HLE_801b9f6c, (CpuContext* ctx), (ctx));

extern "C" void VIFlush_HLE_801ba9a4(CpuContext* ctx)
{
    uint32_t guestNextFb = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();

        if (g_vi.pendingNextFrameBuffer == 0) {
            try {
                guestNextFb = Memory::Read32(kViNextFrameBufferAddr);
            } catch (const Memory::AccessViolation&) {
                guestNextFb = 0;
            }
            if (guestNextFb == 0) {
                try {
                    guestNextFb = Memory::Read32(kViNextFrameBufferHwAddr);
                } catch (const Memory::AccessViolation&) {
                    guestNextFb = 0;
                }
            }
            if (guestNextFb != 0) {
                g_vi.pendingNextFrameBuffer = guestNextFb;
            }
        }
        
        // Arm only; the commit happens at the next retrace (see ViState).
        g_vi.flushArmed = true;
    }

    // NOTE: We do NOT set hasValidXfb here. Frame readiness is signaled ONLY by
    // GXCopyDisp (which sets hasValidXfb = true), as that's when the EFB->XFB
    // copy is complete and we have a valid frame to present.

    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(8018CC00, VIFlush_HLE_801ba9a4, (CpuContext* ctx), (ctx));

extern "C" void VISetNextFrameBuffer_HLE_801baab8(CpuContext* ctx)
{
    const uint32_t fbPtr = ctx ? ctx->gpr[3] : 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        // Write to PENDING state - will be committed on next retrace after VIFlush
        g_vi.pendingNextFrameBuffer = fbPtr;
        // Also update guest memory for SDK code that reads this directly
        WriteGuestStateLocked();
    }
    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(8018CD14, VISetNextFrameBuffer_HLE_801baab8, (CpuContext* ctx), (ctx));

extern "C" void VIGetNextFrameBuffer_HLE_801bab24(CpuContext* ctx)
{
    uint32_t fb = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        // Return PENDING value - what was set by VISetNextFrameBuffer
        fb = g_vi.pendingNextFrameBuffer;
    }
    ViSetR3(ctx, fb);
    VI_HLE_PollRetrace(ctx);
}

extern "C" void VISetBlack_HLE_801bab2c(CpuContext* ctx)
{
    const bool makeBlack = ctx ? (ctx->gpr[3] != 0) : false;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        // Write to PENDING state - will be committed on next retrace after VIFlush
        g_vi.pendingBlack = makeBlack;
    }
    ViSetR3(ctx, 0);
}
PPC_NATIVE_OVERRIDE_VOID(8018CD88, VISetBlack_HLE_801bab2c, (CpuContext* ctx), (ctx));

extern "C" void VIGetRetraceCount_HLE_801baba4(CpuContext* ctx)
{
    uint32_t count = 0;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        count = g_vi.retraceCount;
    }
    ViSetR3(ctx, count);
    VI_HLE_PollRetrace(ctx);
}
PPC_NATIVE_OVERRIDE_VOID(8018CE00, VIGetRetraceCount_HLE_801baba4, (CpuContext* ctx), (ctx));

extern "C" void VIGetNextField_HLE_801babac(CpuContext* ctx)
{
    bool fieldOdd = false;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        fieldOdd = g_vi.fieldOdd;
    }
    ViSetR3(ctx, fieldOdd ? 1 : 0);
    VI_HLE_PollRetrace(ctx);
}

extern "C" void VIGetCurrentLine_HLE_801bac48(CpuContext* ctx)
{
    uint32_t height = 480;
    std::chrono::nanoseconds interval{16666us};
    Clock::time_point last;
    {
        std::lock_guard<std::mutex> lock(g_viMutex);
        EnsureInitializedLocked();
        height = g_vi.xfbHeight;
        interval = ActiveIntervalLocked();
        last = g_vi.lastRetrace;
    }
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - last);
    if (DetClock::Enabled()) {
        uint64_t lastTicks = 0;
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            lastTicks = g_vi.detLastRetraceTicks;
        }
        const uint64_t now = DetClock::Now();
        elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            TimeBaseContract::TicksToDuration(now > lastTicks ? now - lastTicks : 0));
    }
    uint32_t line = 0;
    if (interval.count() > 0 && height > 0) {
        const uint64_t scaled = static_cast<uint64_t>(elapsed.count()) * height;
        const uint64_t intervalUs = static_cast<uint64_t>(std::max<int64_t>(1, interval.count() / 1000));
        line = static_cast<uint32_t>(std::min<uint64_t>(height - 1, scaled / intervalUs));
    }
    ViSetR3(ctx, line);
}
PPC_NATIVE_OVERRIDE_VOID(8018CEA4, VIGetCurrentLine_HLE_801bac48, (CpuContext* ctx), (ctx));

extern "C" void VIWaitForRetrace_HLE_801b99ec(CpuContext* ctx)
{
    CpuContext* cpu = ctx ? ctx : &GetPersistentCpuContext();
    
    if (Fiber::GuestFiberManager::IsInitialized()) {
        const int32_t irqState = OS__DisableInterrupts_801a65ac();
        uint32_t retraceCount = 0;
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            EnsureInitializedLocked();
            retraceCount = g_vi.retraceCount;
        }

        do {
            cpu->gpr[3] = kViRetraceQueueAddr;
            OSSleepThread_HLE_801aa9b8(cpu);

            {
                std::lock_guard<std::mutex> lock(g_viMutex);
                EnsureInitializedLocked();
                if (g_vi.retraceCount != retraceCount) {
                    break;
                }
            }
        } while (true);

        OS__RestoreInterrupts_801a65d4(irqState);
    } else {
        std::chrono::nanoseconds interval{16666us};
        Clock::time_point target;
        {
            std::lock_guard<std::mutex> lock(g_viMutex);
            EnsureInitializedLocked();
            interval = ActiveIntervalLocked();
            target = g_vi.lastRetrace + interval;
        }

        const auto now = Clock::now();
        if (now < target) {
            SleepPreciselyUntil(target, true);
        }
        AdvanceRetrace(cpu, target, true);
    }
    ViSetR3(cpu, 0);
}
PPC_NATIVE_OVERRIDE_VOID(8018BC7C, VIWaitForRetrace_HLE_801b99ec, (CpuContext* ctx), (ctx));

