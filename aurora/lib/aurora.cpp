#include "gfx/frame_gen_lite.hpp"
#include <aurora/aurora.h>

#ifdef AURORA_ENABLE_GX
#include "gfx/common.hpp"
#include "gfx/efb_ram_copy.hpp"
#include "gx/fifo.hpp"
#include "gx/shader_info.hpp"
#include "imgui.hpp"
#include "webgpu/fsr.hpp"
#include "webgpu/gpu.hpp"
#include "webgpu/metalfx.hpp"
#include "webgpu/sgsr.hpp"
#include <webgpu/webgpu_cpp.h>
#endif

#include "input.hpp"
#include "internal.hpp"
#include "gx/gx_thread.hpp"
#include "window.hpp"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_thread.h>
#include <magic_enum.hpp>

#include "system_info.hpp"
#include "tracy/Tracy.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <atomic>
#if defined(__linux__)
#include <pthread.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef AURORA_ENABLE_GX
namespace aurora::gx {
// Producer pacing feedback for the adaptive slot count, defined in lib/gx/shader_info.cpp;
// declared here so the C entry point at the bottom of this file can forward to it.
void report_producer_paced(bool paced) noexcept;
void skip_interpolation_at_seal() noexcept;
} // namespace aurora::gx
#endif

#if defined(__ANDROID__) && defined(AURORA_VULKAN_BACKEND)
extern "C" bool aurora_wgpu_vk;  // lib/vulkan/wgpu_dispatch.cpp
extern "C" void aurora_vk_lite_mark(WGPUCommandEncoder encoder, bool end);  // lib/vulkan/vk_webgpu.cpp
#endif

extern "C" std::atomic<uint64_t> g_dispCopySrcPacked;  // dolphin/gx/GXFrameBuffer.cpp (extern "C" block)

namespace aurora {
AuroraConfig g_config;
uint32_t g_sdlCustomEventsStart;
char g_gameName[4];
std::atomic<AuroraFrameWorkerWaitCallback> g_frameWorkerWaitCallback{nullptr};
// Presentation schedule for the frame being sealed, set by the producer. Jobs carry absolute
// deadlines derived from it, so the presenter cannot drift. Zero means present when ready.
std::atomic<uint64_t> g_presentScheduleBaseNanos{0};
std::atomic<uint64_t> g_presentScheduleIntervalNanos{0};
std::atomic<bool> g_metalfxRequested{false};
std::atomic<bool> g_metalfxSupported{false};
std::atomic<AuroraMetalFXStatus> g_metalfxStatus{AURORA_METALFX_DISABLED};
// GPU time of the presented frames, added by the Vulkan backend (lib/vulkan/vk_webgpu.cpp).
std::atomic<uint64_t> g_gpuNanos{0};
std::atomic<uint64_t> g_gpuFrames{0};
// The last presented frame's GPU time (0: no usable timestamps) and whether it had a 60 FPS Lite
// in-between picture. Frameskip Auto with Lite.
std::atomic<uint64_t> g_lastFrameGpuNanos{0};
std::atomic<bool> g_lastFrameHadLite{false};

namespace {
Module Log("aurora");

// 60 FPS Lite: GPU timestamps around the in-between picture ("gpu lite:" log line), Vulkan backend only.
void lite_gpu_mark(const wgpu::CommandEncoder& encoder, bool end) {
#if defined(__ANDROID__) && defined(AURORA_VULKAN_BACKEND)
  if (aurora_wgpu_vk) aurora_vk_lite_mark(encoder.Get(), end);
#else
  (void)encoder;
  (void)end;
#endif
}

std::atomic<uint32_t> g_captureFrame{UINT32_MAX};
std::string g_captureOutputPath;

using PresentClock = std::chrono::steady_clock;

// The display's vsync as the platform reports it (Android: the Choreographer, runtime hle/vi.cpp):
// the time of a recent one and the period, steady_clock nanoseconds. 0 while unknown.
std::atomic<int64_t> g_displayVsyncNs{0};
std::atomic<int64_t> g_displayPeriodNs{0};
// aurora_set_picture_hold (Settings > Performance > Even Frame Pacing). Off by default: the hold adds
// up to one vsync of latency to the pictures it holds, and 1.1 testers felt the game heavier.
// -1: not set via API yet (lazily reads AURORA_PICTURE_HOLD after main.cpp applies env.txt).
std::atomic<int> g_pictureHold{-1};
bool picture_hold_enabled() noexcept {
  const int state = g_pictureHold.load(std::memory_order_relaxed);
  if (state >= 0) return state != 0;
  static const bool envOn = [] {
    const char* v = std::getenv("AURORA_PICTURE_HOLD");
    return v != nullptr && v[0] == '1';
  }();
  return envOn;
}
// aurora_set_present_every_refresh (Settings > Display > Present Every Refresh): re-presents the last
// finished frame on refreshes with no new picture so screen recorders / live streams receive a steady
// swapchain stream. Off by default (adds one fullscreen blit per duplicate refresh).
// -1: not set via API yet (lazily reads AURORA_PRESENT_EVERY_REFRESH after main.cpp applies env.txt).
std::atomic<int> g_presentEveryRefresh{-1};
bool present_every_refresh_enabled() noexcept {
  const int state = g_presentEveryRefresh.load(std::memory_order_relaxed);
  if (state >= 0) return state != 0;
  static const bool envOn = [] {
    const char* v = std::getenv("AURORA_PRESENT_EVERY_REFRESH");
    return v != nullptr && v[0] == '1';
  }();
  return envOn;
}
void record_refresh_present_telemetry(bool duplicate) noexcept {
  static PresentClock::time_point lastPresent{};
  static PresentClock::time_point windowStart{};
  static uint32_t totalPresents = 0;
  static uint32_t dupPresents = 0;
  static uint32_t over25ms = 0;
  static double maxGapMs = 0.0;
  static double sumGapMs = 0.0;
  static const bool envLog = [] {
    const char* v = std::getenv("AURORA_PRESENT_LOG");
    return v != nullptr && v[0] != '\0' && v[0] != '0';
  }();
  const auto now = PresentClock::now();
  if (windowStart == PresentClock::time_point{}) {
    windowStart = now;
    lastPresent = now;
    return;
  }
  const double gapMs = std::chrono::duration<double, std::milli>(now - lastPresent).count();
  lastPresent = now;
  ++totalPresents;
  if (duplicate) ++dupPresents;
  sumGapMs += gapMs;
  if (gapMs > maxGapMs) maxGapMs = gapMs;
  if (gapMs > 25.0) ++over25ms;
  if (now - windowStart >= std::chrono::seconds(10)) {
    if (envLog || present_every_refresh_enabled()) {
      const double secs = std::chrono::duration<double>(now - windowStart).count();
      const double avgMs = totalPresents > 0 ? (sumGapMs / totalPresents) : 0.0;
      Log.info("present stream 10 s: {} presents ({:.1f}/s, {} dup), gap avg {:.2f} ms, max {:.2f} ms, >25ms: {}",
               totalPresents, secs > 0.0 ? totalPresents / secs : 0.0, dupPresents, avgMs, maxGapMs, over25ms);
    }
    windowStart = now;
    totalPresents = 0;
    dupPresents = 0;
    over25ms = 0;
    maxGapMs = 0.0;
    sumGapMs = 0.0;
  }
}
// 30 FPS picture slack (AURORA_PICTURE_SLACK: 1 = on, 0 = off, default on in 30 FPS mode).
// When explicitly set to 0, still runs measure-only pacing telemetry for phone/Windows A/B.
// Read lazily on first use: runtime/src/main.cpp applies env.txt with setenv() in SDL_main,
// after C++ static initialization has already run.
enum class PictureSlackMode { DefaultOn, ForcedOn, ForcedOff };
PictureSlackMode picture_slack_mode() noexcept {
  static const PictureSlackMode mode = [] {
    const char* v = std::getenv("AURORA_PICTURE_SLACK");
    if (v == nullptr || v[0] == '\0') return PictureSlackMode::DefaultOn;
    return v[0] == '0' ? PictureSlackMode::ForcedOff : PictureSlackMode::ForcedOn;
  }();
  return mode;
}

void wait_until_precise(PresentClock::time_point deadline) noexcept;

// The pictures' rhythm on the screen, after CubeEvil4 1.0's PictureCadence / PictureHold
// (picture_cadence.h, GPL-3.0-or-later). With V-Sync a present shows at the first vsync after it, so a
// 30 fps picture done a little late shows after 3 vsyncs and the next, on time, after 1: the average
// stays 30 but the motion stutters (CubeEvil4: a Helio G85 at 1 and 3 vsyncs in turn, 46 % at 2). A
// picture ready one vsync early against the steady rhythm (2 vsyncs at 60 Hz or 3 at 90 Hz for 30 fps,
// 2 at 120 Hz for 60 fps) waits that vsync, so after a late one the rhythm goes on instead of making
// up at once. Never more than one vsync, never a late picture. Every 10 s one "picture pacing" line:
// the intervals between new pictures as the screen shows them. Presenter thread only.
struct PictureRhythm {
  int64_t lastShown = 0;    // the vsync of the last picture
  int64_t lastArrival = 0;  // the vsync the last picture was ready for, before any hold
  uint8_t recent[16] = {};  // vsyncs between arrivals
  int recentCount = 0;
  int recentNext = 0;
  bool slackPrimed = false; // 30 fps slack: one vsync of initial slack already established
  int64_t windowStart = 0;
  std::vector<double> intervalsMs;
  int vsyncs[6] = {};  // [1..4] vsyncs apart, [5] 5 or more
  uint32_t held = 0;
};
PictureRhythm g_pictureRhythm;
constexpr int64_t kRhythmGapNs = 1'000'000'000;    // a gap this long (pause, load) starts over
constexpr int64_t kRhythmWindowNs = 10'000'000'000;  // a log line every 10 s

// The steady rhythm in vsyncs, 0 when there is none to hold: the median of the last 16 intervals,
// 2..4 vsyncs, and those vsyncs make 30 or 60 pictures a second (within 8 %). A device that only
// manages 20 fps is not held to a slower beat.
int picture_rhythm_target(int64_t period) {
  const PictureRhythm& r = g_pictureRhythm;
  if (r.recentCount < 8) return 0;
  uint8_t sorted[16];
  std::copy(r.recent, r.recent + r.recentCount, sorted);
  std::nth_element(sorted, sorted + r.recentCount / 2, sorted + r.recentCount);
  const int target = sorted[r.recentCount / 2];
  if (target < 2 || target > 4) return 0;
  const double beatMs = static_cast<double>(period) * target / 1e6;
  const bool thirty = std::abs(beatMs - 1000.0 / 30.0) < 1000.0 / 30.0 * 0.08;
  const bool sixty = std::abs(beatMs - 1000.0 / 60.0) < 1000.0 / 60.0 * 0.08;
  return thirty || sixty ? target : 0;
}

// 30 FPS picture slack beat in vsyncs (2 at 60 Hz, 3 at 90 Hz, 4 at 120 Hz), or 0 when the display
// is not a 2..4x multiple of 30 Hz or the producer is not running near 30 fps (e.g. 60 fps menus or
// a slow device). Uses the mean of recent arrival gaps so alternating 1/3 vsync jitter still detects
// 30 fps cleanly.
int picture_rhythm_slack_beat(int64_t period) {
  const PictureRhythm& r = g_pictureRhythm;
  if (r.recentCount < 8) return 0;
  const double periodMs = static_cast<double>(period) / 1e6;
  const int beat = static_cast<int>(std::lround((1000.0 / 30.0) / periodMs));
  if (beat < 2 || beat > 4) return 0;
  const double beatMs = periodMs * beat;
  if (std::abs(beatMs - 1000.0 / 30.0) >= 1000.0 / 30.0 * 0.08) return 0;
  int sum = 0;
  for (int i = 0; i < r.recentCount; ++i) sum += r.recent[i];
  const double meanMs = (static_cast<double>(sum) / static_cast<double>(r.recentCount)) * periodMs;
  return std::abs(meanMs - 1000.0 / 30.0) < 1000.0 / 30.0 * 0.08 ? beat : 0;
}

// Right before a present: the vsync it will show at (0: not known), after holding it when slack or
// picture hold asks to wait for the beat.
int64_t picture_rhythm_before_present(bool vsync, bool hold, bool slack,
                                      PresentClock::time_point readyAt) {
  const int64_t period = g_displayPeriodNs.load(std::memory_order_acquire);
  const int64_t at = g_displayVsyncNs.load(std::memory_order_acquire);
  if (!vsync || at == 0 || period < 4'000'000 || period > 50'000'000) return 0;
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          PresentClock::now().time_since_epoch()).count();
  if (now - at > kRhythmGapNs) return 0;  // no vsync lately (paused)
  const auto next_vsync = [at, period](int64_t t) -> int64_t {
    return t <= at ? at : at + ((t - at + period - 1) / period) * period;
  };
  int64_t v = next_vsync(now);
  const int64_t arrivalNow =
      readyAt != PresentClock::time_point{}
          ? std::chrono::duration_cast<std::chrono::nanoseconds>(readyAt.time_since_epoch()).count()
          : now;
  const int64_t arrivalV = next_vsync(arrivalNow);
  PictureRhythm& r = g_pictureRhythm;
  // The rhythm is the one pictures arrive in, before any hold. Taken from the vsyncs they are shown
  // at, it locked itself: the title's 30 FPS made 2 vsyncs the beat, so every 60 FPS Full picture
  // was held onto the next one's vsync and the screen showed 30.
  if (r.lastArrival == 0 || arrivalV - r.lastArrival >= kRhythmGapNs ||
      r.lastArrival - arrivalV >= kRhythmGapNs) {
    r.lastArrival = arrivalV;
    r.recentCount = 0;
    r.recentNext = 0;
    r.slackPrimed = false;
  } else if (arrivalV - r.lastArrival >= period / 2) {
    const int n = static_cast<int>(std::clamp<int64_t>((arrivalV - r.lastArrival + period / 2) / period, 1, 8));
    r.lastArrival = arrivalV;
    r.recent[r.recentNext] = static_cast<uint8_t>(n);
    r.recentNext = (r.recentNext + 1) % 16;
    r.recentCount = std::min(r.recentCount + 1, 16);
  }
  if (slack) {
    const int beat = picture_rhythm_slack_beat(period);
    if (beat != 0) {
      const bool hasLastShown =
          r.lastShown > 0 && v - r.lastShown < kRhythmGapNs && r.lastShown - v < kRhythmGapNs;
      const int64_t n = hasLastShown
                            ? std::llround(static_cast<double>(v - r.lastShown) / static_cast<double>(period))
                            : beat;
      int64_t holdVsyncs = 0;
      if (!r.slackPrimed) {
        holdVsyncs = 1;
        r.slackPrimed = true;
      } else if (hasLastShown && n < beat) {
        holdVsyncs = beat - n;
      }
      // Never hold more than one vsync past ready: keeps slack bounded to 1 vsync (~16.7 ms at
      // 60 Hz) and prevents a transition or hitch from trapping the queue at 2 vsyncs of latency.
      holdVsyncs = std::clamp<int64_t>(holdVsyncs, 0, 1);
      if (holdVsyncs > 0) {
        const int64_t targetVsync = v + holdVsyncs * period;
        // Present just after (targetVsync - period), so V-Sync shows the picture at targetVsync.
        const int64_t until = (targetVsync - period) + std::min<int64_t>(1'000'000, period / 8);
        const auto deadline = PresentClock::time_point{std::chrono::nanoseconds{until}};
#if defined(_WIN32)
        wait_until_precise(deadline);
#else
        std::this_thread::sleep_until(deadline);
#endif
        const int64_t after = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  PresentClock::now().time_since_epoch()).count();
        v = std::max(targetVsync, next_vsync(after));
        ++r.held;
      }
    } else {
      r.slackPrimed = false;
    }
    return v;
  }
  r.slackPrimed = false;
  const int target = picture_rhythm_target(period);
  if (hold && target != 0 && r.lastShown > 0 && v > r.lastShown && v - r.lastShown < kRhythmGapNs) {
    const int64_t n = (v - r.lastShown + period / 2) / period;
    if (n == target - 1) {
      // Present just after vsync v, so the picture shows at the one after.
      const int64_t until = v + std::min<int64_t>(1'000'000, period / 8);
      const auto deadline = PresentClock::time_point{std::chrono::nanoseconds{until}};
#if defined(_WIN32)
      wait_until_precise(deadline);
#else
      std::this_thread::sleep_until(deadline);
#endif
      v += period;
      ++r.held;
    }
  }
  return v;
}

void picture_rhythm_shown(int64_t v) {
  PictureRhythm& r = g_pictureRhythm;
  const int64_t period = g_displayPeriodNs.load(std::memory_order_acquire);
  if (v == 0 || period <= 0) return;
  // The Choreographer's vsync times sit a little off the grid now and then, so a second present in the
  // same vsync can map a fraction of a period before the last one. Only a real gap starts over (at
  // 60 FPS Full every late picture did, and no pacing line was ever logged).
  if (r.lastShown == 0 || v - r.lastShown >= kRhythmGapNs || r.lastShown - v >= kRhythmGapNs) {
    r.lastShown = v;
    r.windowStart = v;
    r.intervalsMs.clear();
    std::fill(std::begin(r.vsyncs), std::end(r.vsyncs), 0);
    r.held = 0;
    return;
  }
  const int64_t d = v - r.lastShown;
  if (d < period / 2) return;  // two presents for one vsync: the screen shows the second
  r.lastShown = v;
  const int n = static_cast<int>(std::clamp<int64_t>((d + period / 2) / period, 1, 5));
  r.intervalsMs.push_back(static_cast<double>(d) / 1e6);
  r.vsyncs[n]++;
  if (v - r.windowStart < kRhythmWindowNs || r.intervalsMs.size() < 2) return;
  std::vector<double> sorted = r.intervalsMs;
  std::sort(sorted.begin(), sorted.end());
  const double median = sorted[sorted.size() / 2];
  size_t off = 0;
  for (const double ms : r.intervalsMs) off += std::abs(ms - median) > 2.0 ? 1 : 0;
  Log.info("picture pacing: {} new pictures in {:.0f} s, interval median {:.1f} ms, {:.0f} % more than 2 ms off "
           "it, longest {:.1f} ms; in vsyncs of the display ({:.1f} Hz) 1: {}, 2: {}, 3: {}, 4: {}, 5+: {}; "
           "held one vsync: {}",
           r.intervalsMs.size() + 1, static_cast<double>(v - r.windowStart) / 1e9, median,
           100.0 * static_cast<double>(off) / static_cast<double>(r.intervalsMs.size()), sorted.back(),
           1e9 / static_cast<double>(period), r.vsyncs[1], r.vsyncs[2], r.vsyncs[3], r.vsyncs[4], r.vsyncs[5],
           r.held);
  r.windowStart = v;
  r.intervalsMs.clear();
  std::fill(std::begin(r.vsyncs), std::end(r.vsyncs), 0);
  r.held = 0;
}

struct PresentTimingSample {
  PresentClock::time_point presentedAt{};
  std::chrono::nanoseconds interval{};
  // Slot carried a copy of the native image instead of replayed interpolation, so the present
  // counts toward the rate but shows no new motion.
  bool duplicated = false;
  // Time since the previous present that carried new motion (0 for a duplicated slot).
  std::chrono::nanoseconds newMotionInterval{};
};

std::mutex g_presentTimingMutex;
std::array<PresentTimingSample, 512> g_presentTimingSamples{};
size_t g_presentTimingWriteIndex = 0;
size_t g_presentTimingSampleCount = 0;
std::optional<PresentClock::time_point> g_lastSuccessfulPresent;
std::optional<PresentClock::time_point> g_lastNewMotionPresent;
uint64_t g_totalPresentCount = 0;
uint64_t g_totalNewMotionCount = 0;

void wait_until_precise(PresentClock::time_point deadline) noexcept {
  // Busy-spin tail covering the waitable timer's wakeup jitter. 150 us was not enough in
  // practice; 400 us absorbs the observed overshoot, about 1.6 ms of one core at 240 Hz.
  constexpr auto kSpinWindow = std::chrono::microseconds(400);
  auto now = PresentClock::now();
  if (now >= deadline) {
    return;
  }

  const auto timerDeadline = deadline - now > kSpinWindow ? deadline - kSpinWindow : deadline;
#if defined(_WIN32)
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
  struct HighResolutionTimer {
    HANDLE handle = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_MODIFY_STATE | SYNCHRONIZE);
    ~HighResolutionTimer() {
      if (handle != nullptr) {
        ::CloseHandle(handle);
      }
    }
  };
  static thread_local HighResolutionTimer timer;
  if (timer.handle != nullptr && timerDeadline > now) {
    const auto remaining100ns =
        std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 10000000>>>(
            timerDeadline - now);
    LARGE_INTEGER due{};
    due.QuadPart = -std::max<int64_t>(remaining100ns.count(), 1);
    if (::SetWaitableTimerEx(timer.handle, &due, 0, nullptr, nullptr, nullptr, 0) != FALSE) {
      ::WaitForSingleObject(timer.handle, INFINITE);
    }
  } else
#endif
  {
    std::this_thread::sleep_until(timerDeadline);
  }

  while (PresentClock::now() < deadline) {
#if defined(_WIN32)
    YieldProcessor();
#else
    std::this_thread::yield();
#endif
  }
}

void record_successful_present(bool, uint32_t,
                               std::chrono::nanoseconds,
                               std::chrono::nanoseconds,
                               std::chrono::nanoseconds,
                               std::chrono::nanoseconds,
                               std::chrono::nanoseconds,
                               std::chrono::nanoseconds, bool duplicated,
                               uint32_t, std::chrono::nanoseconds) noexcept {
  const auto now = PresentClock::now();
  std::chrono::nanoseconds interval{};
  {
    std::lock_guard lock(g_presentTimingMutex);
    if (g_lastSuccessfulPresent) {
      interval = std::chrono::duration_cast<std::chrono::nanoseconds>(now - *g_lastSuccessfulPresent);
    }
    g_lastSuccessfulPresent = now;
    std::chrono::nanoseconds newMotionInterval{};
    if (!duplicated) {
      if (g_lastNewMotionPresent) {
        newMotionInterval = std::chrono::duration_cast<std::chrono::nanoseconds>(now - *g_lastNewMotionPresent);
      }
      g_lastNewMotionPresent = now;
      ++g_totalNewMotionCount;
    }
    g_presentTimingSamples[g_presentTimingWriteIndex] = {
        .presentedAt = now,
        .interval = interval,
        .duplicated = duplicated,
        .newMotionInterval = newMotionInterval,
    };
    g_presentTimingWriteIndex = (g_presentTimingWriteIndex + 1) % g_presentTimingSamples.size();
    g_presentTimingSampleCount = std::min(g_presentTimingSampleCount + 1, g_presentTimingSamples.size());
    ++g_totalPresentCount;
  }
}

AuroraPresentTiming snapshot_present_timing() noexcept {
  constexpr auto kWindow = std::chrono::seconds(1);
  const auto cutoff = PresentClock::now() - kWindow;
  std::vector<double> milliseconds;
  uint64_t totalPresentCount = 0;
  uint64_t totalNewMotionCount = 0;
  size_t newMotionSamples = 0;
  double worstNewMotionMs = 0.0;
  {
    std::lock_guard lock(g_presentTimingMutex);
    totalPresentCount = g_totalPresentCount;
    totalNewMotionCount = g_totalNewMotionCount;
    milliseconds.reserve(g_presentTimingSampleCount);
    for (size_t i = 0; i < g_presentTimingSampleCount; ++i) {
      const auto& sample = g_presentTimingSamples[i];
      if (sample.presentedAt >= cutoff && sample.interval.count() > 0) {
        milliseconds.push_back(
            std::chrono::duration<double, std::milli>(sample.interval).count());
        if (!sample.duplicated) {
          ++newMotionSamples;
          worstNewMotionMs = std::max(
              worstNewMotionMs, std::chrono::duration<double, std::milli>(sample.newMotionInterval).count());
        }
      }
    }
  }

  AuroraPresentTiming result{
      .totalPresentCount = totalPresentCount,
      .sampleCount = static_cast<uint32_t>(milliseconds.size()),
      .totalNewMotionCount = totalNewMotionCount,
  };
  if (milliseconds.empty()) {
    return result;
  }

  double totalMilliseconds = 0.0;
  for (const double value : milliseconds) {
    totalMilliseconds += value;
  }
  result.averageFrameTimeMs = totalMilliseconds / static_cast<double>(milliseconds.size());
  result.framesPerSecond = result.averageFrameTimeMs > 0.0 ? 1000.0 / result.averageFrameTimeMs : 0.0;
  // Frames with new motion that reached the screen in the last second, counted, not derived from
  // the average interval: duplicated slots and frames the presenter dropped are not in it.
  result.effectiveFramesPerSecond = static_cast<double>(newMotionSamples);
  result.worstFrameTimeMs = worstNewMotionMs;
  for (const double value : milliseconds) {
    const double difference = value - result.averageFrameTimeMs;
    result.jitterMs += difference * difference;
  }
  result.jitterMs = std::sqrt(result.jitterMs / static_cast<double>(milliseconds.size()));
  std::sort(milliseconds.begin(), milliseconds.end());
  result.p95FrameTimeMs =
      milliseconds[static_cast<size_t>(std::floor(static_cast<double>(milliseconds.size() - 1) * 0.95))];
  return result;
}

// ImGui draw data lives in the shared context, so starting the next ImGui frame destroys draw
// lists the sealed slots still replay. That is why ImGui callers wait for DONE, not SEALED.
enum class ImGuiFramePolicy {
  // Start ImGui's next frame as part of renderer preparation, as the
  // synchronous path always has.
  Immediate,
  // Leave it unstarted; the caller owes an imgui::new_frame() once it has
  // finished replaying this frame's draw data.
  Deferred,
};

bool begin_frame_impl(bool pumpEvents, ImGuiFramePolicy imguiPolicy = ImGuiFramePolicy::Immediate,
                      bool* imguiNewFrameOwed = nullptr) noexcept;
bool begin_frame_render_state_impl(ImGuiFramePolicy imguiPolicy, bool* imguiNewFrameOwed) noexcept;
void end_frame_impl(bool pumpEvents, bool drainFifo);

// The two publication points of a frame-worker cycle, cleared together under `mutex`. Sealed:
// producer-shared renderer state is free again. Done: slots encoded, presented, ImGui restarted.
enum class FrameWorkerPhase {
  Sealed,
  Done,
};

struct FrameWorkerState {
  std::mutex mutex;
  std::condition_variable cv;
  std::thread thread;
  std::thread::id threadId{};
  bool started = false;
  bool stop = false;
  bool jobPending = false;
  // Readiness is polled thousands of times per frame, so these flags double as a publication
  // barrier. `sealed` is released before `ready`, and both are cleared under `mutex`.
  std::atomic_bool sealed{true};
  std::atomic_bool ready{true};
  bool framePrepared = false;
  bool prepareAllowed = false;
};

FrameWorkerState g_frameWorker;

// For the stall watchdog (AuroraRenderDebugState, runtime vi.cpp): the frame worker's and the
// presenter's thread ids and the step each one is in, so a hang names where they wait (moto g57,
// Adreno 710, 1.1: the game waited in settings_overlay::Draw for a frame worker that never finished).
std::atomic<int> g_workerTid{0};
std::atomic<int> g_presenterTid{0};
std::atomic<int> g_workerStep{0};
std::atomic<int> g_presenterStep{0};
enum WorkerStep : int { kWorkerIdle, kWorkerGpuLock, kWorkerSeal, kWorkerEncode, kWorkerPublish,
                        kWorkerWaitPrepare, kWorkerPrepare, kWorkerOverlap };
enum PresenterStep : int { kPresenterIdle, kPresenterAcquire, kPresenterEncode, kPresenterScheduleWait,
                           kPresenterHold, kPresenterPresent };
int current_tid() noexcept {
#if defined(__linux__)
  return static_cast<int>(gettid());
#else
  return 0;
#endif
}

// aurora_get_frame_worker_totals (the performance overlay).
std::atomic<uint64_t> g_workerCycles{0};
std::atomic<uint64_t> g_workerBusyNanos{0};
std::atomic<uint64_t> g_workerPrepareNanos{0};
std::atomic<uint64_t> g_droppedPresents{0};
std::atomic<uint64_t> g_producerWaitNanos{0};

bool frame_worker_requested() noexcept {
#ifdef AURORA_ENABLE_GX
  // Dawn's GL backend has one EGL context, current on one thread at a time; encode, submit and
  // present from worker threads fail with EGL_BAD_ACCESS (Adreno 512, Android 10). Keep it on one.
  if (webgpu::g_backendType == wgpu::BackendType::OpenGLES ||
      webgpu::g_backendType == wgpu::BackendType::OpenGL) {
    return false;
  }
  static const bool enabled = [] {
#if defined(__APPLE__)
    // ImGui's SDL backend may raise an SDL window from ImGui::NewFrame(). On
    // macOS that reaches AppKit, whose window operations are main-thread-only;
    // doing it on the frame worker terminates the process with EXC_BREAKPOINT.
    // Keep all SDL/ImGui work on the calling thread until the worker no longer
    // owns frame preparation on Apple platforms.
    return false;
#endif
#if defined(_WIN32)
    // RenderDoc's D3D12 layer is injected before Aurora starts and needs device and command
    // ownership on one thread, so keep frame submission synchronous there.
    if (::GetModuleHandleW(L"renderdoc.dll") != nullptr) {
      return false;
    }
#endif
    return true;
  }();
#if defined(_WIN32)
  static const bool renderDocLoaded = ::GetModuleHandleW(L"renderdoc.dll") != nullptr;
  if (renderDocLoaded) {
    static const bool logged = [] {
      Log.info("Disabled asynchronous frame submission worker for RenderDoc capture");
      return true;
    }();
    (void)logged;
  }
#endif
  return enabled;
#else
  return false;
#endif
}

#ifdef AURORA_ENABLE_GX
// Returns false when a stop request was observed mid-cycle.
bool run_frame_worker_cycle(gfx::SealedFrame& sealedFrame) noexcept;
#endif

void frame_worker_main() noexcept {
  {
    std::lock_guard lock(g_frameWorker.mutex);
    g_frameWorker.threadId = std::this_thread::get_id();
  }
  g_workerTid.store(current_tid(), std::memory_order_relaxed);
#if defined(__linux__)
  // Named for profilers and /proc (RE4_PROFILE_THREAD=FrameWorker samples this thread).
  pthread_setname_np(pthread_self(), "FrameWorker");
#endif

#ifdef AURORA_ENABLE_GX
  // Owned by the worker for its whole lifetime so the sealed pass vector and
  // its pooled command lists keep their capacity across frames.
  gfx::SealedFrame sealedFrame;
#endif

  for (;;) {
    {
      std::unique_lock lock(g_frameWorker.mutex);
      g_frameWorker.cv.wait(lock, [] { return g_frameWorker.stop || g_frameWorker.jobPending; });
      if (g_frameWorker.stop) {
        break;
      }
      g_frameWorker.jobPending = false;
    }

    // The CPU already decoded the sealed frame at its GX boundary; the worker only owns
    // encode/submit/present, so it never touches the producer's next FIFO buffer.
#ifdef AURORA_ENABLE_GX
    const bool keepRunning = run_frame_worker_cycle(sealedFrame);
    g_workerStep.store(kWorkerIdle, std::memory_order_relaxed);
    if (!keepRunning) {
      break;
    }
#endif
  }

  // A stop request can unblock either wait above mid-cycle, so release both phases before
  // stop_frame_worker() joins.
  {
    std::lock_guard lock(g_frameWorker.mutex);
    g_frameWorker.sealed.store(true, std::memory_order_release);
    g_frameWorker.ready.store(true, std::memory_order_release);
  }
  g_frameWorker.cv.notify_all();
}

void ensure_frame_worker_started() noexcept {
  if (!frame_worker_requested()) {
    return;
  }
  std::lock_guard lock(g_frameWorker.mutex);
  if (g_frameWorker.started) {
    return;
  }
  g_frameWorker.stop = false;
  g_frameWorker.jobPending = false;
  g_frameWorker.sealed.store(true, std::memory_order_release);
  g_frameWorker.ready.store(true, std::memory_order_release);
  g_frameWorker.prepareAllowed = false;
  g_frameWorker.started = true;
  g_frameWorker.thread = std::thread(frame_worker_main);
  Log.info("Enabled bounded asynchronous frame submission worker");
}

bool frame_worker_phase_reached(FrameWorkerPhase phase) noexcept {
  return phase == FrameWorkerPhase::Sealed ? g_frameWorker.sealed.load(std::memory_order_acquire)
                                           : g_frameWorker.ready.load(std::memory_order_acquire);
}

bool wait_for_frame_worker_private_for(FrameWorkerPhase phase, std::chrono::microseconds timeout) noexcept;

void wait_for_frame_worker_private(FrameWorkerPhase phase) noexcept {
  constexpr auto kWaitServiceInterval = std::chrono::milliseconds(1);
  if (frame_worker_phase_reached(phase)) {
    return;
  }
  const auto started = std::chrono::steady_clock::now();
  while (!wait_for_frame_worker_private_for(phase, kWaitServiceInterval)) {
  }
  g_producerWaitNanos.fetch_add(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count(),
      std::memory_order_relaxed);
}

bool wait_for_frame_worker_private_for(FrameWorkerPhase phase, std::chrono::microseconds timeout) noexcept {
  // Each phase's state is published before its flag is set, which keeps the common
  // display-list path out of the worker control mutex.
  if (frame_worker_phase_reached(phase)) {
    return true;
  }

  std::unique_lock lock(g_frameWorker.mutex);
  if (!g_frameWorker.started || g_frameWorker.threadId == std::this_thread::get_id()) {
    return true;
  }
  if (timeout <= std::chrono::microseconds::zero()) {
    return frame_worker_phase_reached(phase);
  }

  const bool reached =
      g_frameWorker.cv.wait_for(lock, timeout, [phase] { return frame_worker_phase_reached(phase); });
  if (reached) {
    return true;
  }

  lock.unlock();
  // Both phases service the guest's alarm/retrace pump identically; the
  // producer must keep its own timing alive however long it waits.
  if (gx::thread::on_gx_thread()) {
    return false;
  }
  if (const auto callback = g_frameWorkerWaitCallback.load(std::memory_order_acquire)) {
    callback();
  }
  return false;
}

void stop_frame_worker() noexcept {
  {
    std::lock_guard lock(g_frameWorker.mutex);
    if (!g_frameWorker.started) {
      return;
    }
    g_frameWorker.stop = true;
    g_frameWorker.prepareAllowed = true;
  }
  g_frameWorker.cv.notify_all();
  if (g_frameWorker.thread.joinable()) {
    g_frameWorker.thread.join();
  }
  std::lock_guard lock(g_frameWorker.mutex);
  g_frameWorker.started = false;
  g_frameWorker.threadId = {};
  g_frameWorker.framePrepared = false;
}

uint32_t align_to(uint32_t value, uint32_t alignment) noexcept {
  return (value + alignment - 1) & ~(alignment - 1);
}

void append_u16(std::ofstream& out, uint16_t value) {
  const char bytes[] = {static_cast<char>(value), static_cast<char>(value >> 8)};
  out.write(bytes, sizeof(bytes));
}

void append_u32(std::ofstream& out, uint32_t value) {
  const char bytes[] = {static_cast<char>(value), static_cast<char>(value >> 8),
                        static_cast<char>(value >> 16), static_cast<char>(value >> 24)};
  out.write(bytes, sizeof(bytes));
}

bool write_bmp(const char* path, const uint8_t* pixels, uint32_t width, uint32_t height,
               uint32_t bytesPerRow, bool bgra) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  constexpr uint32_t pixelOffset = 14 + 40;
  const uint32_t imageSize = width * height * 4;
  out.write("BM", 2);
  append_u32(out, pixelOffset + imageSize);
  append_u16(out, 0);
  append_u16(out, 0);
  append_u32(out, pixelOffset);
  append_u32(out, 40);
  append_u32(out, width);
  append_u32(out, height);
  append_u16(out, 1);
  append_u16(out, 32);
  append_u32(out, 0);
  append_u32(out, imageSize);
  append_u32(out, 2835);
  append_u32(out, 2835);
  append_u32(out, 0);
  append_u32(out, 0);
  std::vector<uint8_t> row(width * 4);
  for (uint32_t y = height; y-- > 0;) {
    const auto* source = pixels + static_cast<size_t>(y) * bytesPerRow;
    if (bgra) {
      out.write(reinterpret_cast<const char*>(source), row.size());
    } else {
      for (uint32_t x = 0; x < width; ++x) {
        row[x * 4 + 0] = source[x * 4 + 2];
        row[x * 4 + 1] = source[x * 4 + 1];
        row[x * 4 + 2] = source[x * 4 + 0];
        row[x * 4 + 3] = source[x * 4 + 3];
      }
      out.write(reinterpret_cast<const char*>(row.data()), row.size());
    }
  }
  return out.good();
}

#ifdef AURORA_ENABLE_GX
// GPU
using webgpu::g_device;
using webgpu::g_instance;
using webgpu::g_queue;
using webgpu::g_surface;
std::recursive_mutex g_rendererGpuMutex;
std::mutex g_queueSubmitMutex;
// Surface ownership, held apart from the renderer mutex: a presentation slot touches the surface,
// its image and the queue, nothing recorded. Lock order is surface then renderer.
std::mutex g_surfaceMutex;
std::atomic<bool> g_surfaceReconfigurePending{false};
std::atomic<bool> g_surfaceRecreatePending{false};
std::atomic<uint64_t> g_appliedSurfaceGeneration{0};

bool surface_generation_changed() noexcept {
  return window::surface_generation() != g_appliedSurfaceGeneration.load(std::memory_order_acquire);
}

void request_surface_reconfigure() noexcept {
  g_surfaceReconfigurePending.store(true, std::memory_order_release);
}

void request_surface_recreate() noexcept {
  g_surfaceRecreatePending.store(true, std::memory_order_release);
  g_surfaceReconfigurePending.store(true, std::memory_order_release);
}

struct PendingFrameCapture {
  wgpu::Buffer buffer;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t bytesPerRow = 0;
  uint64_t bufferSize = 0;
  bool bgra = false;
  std::string path;
};

std::optional<PendingFrameCapture> encode_texture_capture(const wgpu::CommandEncoder& encoder,
                                                          const webgpu::PresentSource& source, uint32_t currentFrame,
                                                          std::string path);

std::optional<PendingFrameCapture> encode_frame_capture(const wgpu::CommandEncoder& encoder,
                                                        const webgpu::PresentSource& source) {
  uint32_t requestedFrame = g_captureFrame.load(std::memory_order_acquire);
  const uint32_t currentFrame = gfx::current_frame();
  if (requestedFrame == 0) requestedFrame = currentFrame;  // 0: the next frame
  if (requestedFrame == UINT32_MAX || currentFrame < requestedFrame) return std::nullopt;
  g_captureFrame.store(UINT32_MAX, std::memory_order_release);
  if (currentFrame != requestedFrame) {
    Log.error("Missed requested frame capture {} (current frame {})", requestedFrame, currentFrame);
    return std::nullopt;
  }
  return encode_texture_capture(encoder, source, currentFrame, g_captureOutputPath);
}

std::optional<PendingFrameCapture> encode_texture_capture(const wgpu::CommandEncoder& encoder,
                                                          const webgpu::PresentSource& source, uint32_t currentFrame,
                                                          std::string path) {
  if (!source.texture || source.size.width == 0 || source.size.height == 0) {
    Log.error("Frame {} capture has no present-source texture", currentFrame);
    return std::nullopt;
  }
  const bool bgra = source.format == wgpu::TextureFormat::BGRA8Unorm ||
                    source.format == wgpu::TextureFormat::BGRA8UnormSrgb;
  const bool rgba = source.format == wgpu::TextureFormat::RGBA8Unorm ||
                    source.format == wgpu::TextureFormat::RGBA8UnormSrgb;
  if (!bgra && !rgba) {
    Log.error("Frame {} capture does not support texture format {}", currentFrame,
              magic_enum::enum_name(source.format));
    return std::nullopt;
  }
  const uint32_t bytesPerRow = align_to(source.size.width * 4, 256);
  const uint64_t bufferSize = static_cast<uint64_t>(bytesPerRow) * source.size.height;
  const wgpu::BufferDescriptor descriptor{
      .label = "Visual validation frame capture",
      .usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead,
      .size = bufferSize,
  };
  auto buffer = g_device.CreateBuffer(&descriptor);
  const wgpu::TexelCopyTextureInfo sourceInfo{
      .texture = source.texture,
      .mipLevel = 0,
      .origin = {0, 0, 0},
      .aspect = wgpu::TextureAspect::All,
  };
  const wgpu::TexelCopyBufferInfo destinationInfo{
      .layout = {.offset = 0, .bytesPerRow = bytesPerRow, .rowsPerImage = source.size.height},
      .buffer = buffer,
  };
  encoder.CopyTextureToBuffer(&sourceInfo, &destinationInfo, &source.size);
  return PendingFrameCapture{
      .buffer = std::move(buffer),
      .width = source.size.width,
      .height = source.size.height,
      .bytesPerRow = bytesPerRow,
      .bufferSize = bufferSize,
      .bgra = bgra,
      .path = std::move(path),
  };
}

void complete_frame_capture(PendingFrameCapture& capture) {
  wgpu::MapAsyncStatus mapStatus = wgpu::MapAsyncStatus::CallbackCancelled;
  wgpu::StringView mapMessage{};
  const auto future = capture.buffer.MapAsync(
      wgpu::MapMode::Read, 0, capture.bufferSize, wgpu::CallbackMode::WaitAnyOnly,
      [&mapStatus, &mapMessage](wgpu::MapAsyncStatus status, wgpu::StringView message) {
        mapStatus = status;
        mapMessage = message;
      });
  const auto waitStatus = g_instance.WaitAny(future, 5000000000);
  if (waitStatus != wgpu::WaitStatus::Success || mapStatus != wgpu::MapAsyncStatus::Success) {
    Log.error("Frame capture readback failed wait={} map={} message={}", magic_enum::enum_name(waitStatus),
              magic_enum::enum_name(mapStatus), mapMessage);
    return;
  }
  const auto* pixels = static_cast<const uint8_t*>(capture.buffer.GetConstMappedRange(0, capture.bufferSize));
  if (write_bmp(capture.path.c_str(), pixels, capture.width, capture.height, capture.bytesPerRow, capture.bgra)) {
    Log.info("Captured rendered frame to '{}' ({}x{})", capture.path, capture.width, capture.height);
  } else {
    Log.error("Failed to write rendered frame capture to '{}'", capture.path);
  }
  capture.buffer.Unmap();
}
#endif

// AuroraBackend is an anonymous C typedef enum, which magic_enum cannot
// reflect under this toolchain -- name it by hand for diagnostics.
constexpr const char* backend_name(AuroraBackend backend) noexcept {
  switch (backend) {
  case BACKEND_AUTO:
    return "Auto";
  case BACKEND_D3D11:
    return "D3D11";
  case BACKEND_D3D12:
    return "D3D12";
  case BACKEND_METAL:
    return "Metal";
  case BACKEND_VULKAN:
    return "Vulkan";
  case BACKEND_OPENGL:
    return "OpenGL";
  case BACKEND_OPENGLES:
    return "OpenGLES";
  case BACKEND_WEBGPU:
    return "WebGPU";
  case BACKEND_NULL:
    return "Null";
  }
  return "Unknown";
}

#ifdef AURORA_ENABLE_GX
constexpr std::array PreferredBackendOrder{
#ifdef ENABLE_BACKEND_WEBGPU
    BACKEND_WEBGPU,
#endif
#ifdef DAWN_ENABLE_BACKEND_D3D12
    BACKEND_D3D12,
#endif
#if defined(_WIN32) && defined(DAWN_ENABLE_BACKEND_D3D11)
    BACKEND_D3D11,
#endif
#ifdef DAWN_ENABLE_BACKEND_METAL
    BACKEND_METAL,
#endif
#ifdef DAWN_ENABLE_BACKEND_VULKAN
    BACKEND_VULKAN,
#endif
#if !defined(_WIN32) && defined(DAWN_ENABLE_BACKEND_D3D11)
    BACKEND_D3D11,
#endif
// #ifdef DAWN_ENABLE_BACKEND_DESKTOP_GL
//     BACKEND_OPENGL,
// #endif
// #ifdef DAWN_ENABLE_BACKEND_OPENGLES
//     BACKEND_OPENGLES,
// #endif
// Not on Android: a Null device has no surface to present to, so the game would stop at the first
// frame ("Surface is not configured"); failing here shows the graphics error instead.
#if defined(DAWN_ENABLE_BACKEND_NULL) && !defined(__ANDROID__)
    BACKEND_NULL,
#endif
};
#else
constexpr std::array<AuroraBackend, 0> PreferredBackendOrder{};
#endif

bool g_initialFrame = false;


AuroraInfo initialize(int argc, char* argv[], const AuroraConfig& config) noexcept {
  g_config = config;
  Log.info("Aurora initializing");
  log_system_information();
  if (g_config.appName == nullptr) {
    g_config.appName = "Aurora";
  } else {
    g_config.appName = strdup(g_config.appName);
  }
  if (g_config.userPath == nullptr) {
    g_config.userPath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.userPath = strdup(g_config.userPath);
  }
  if (g_config.cachePath == nullptr) {
    g_config.cachePath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.cachePath = strdup(g_config.cachePath);
  }
  if (g_config.resourcesPath == nullptr) {
    g_config.resourcesPath = SDL_GetBasePath();
  } else {
    g_config.resourcesPath = strdup(g_config.resourcesPath);
  }
  if (g_config.pipelineCachePath == nullptr) {
    g_config.pipelineCachePath = g_config.cachePath;
  } else {
    g_config.pipelineCachePath = strdup(g_config.pipelineCachePath);
  }
  if (g_config.msaa == 0) {
    g_config.msaa = 1;
  }
  if (g_config.maxTextureAnisotropy == 0) {
    g_config.maxTextureAnisotropy = 16;
  }
  ASSERT(window::initialize(), "Error initializing window");

  g_sdlCustomEventsStart = SDL_RegisterEvents(2);
  ASSERT(g_sdlCustomEventsStart, "Failed to allocate user events: {}", SDL_GetError());
  ASSERT(window::initialize_event_watch(), "Error initializing SDL event watch");

#ifdef AURORA_ENABLE_GX
  /* Attempt to create a window using the calling application's desired backend */
  const AuroraBackend requestedBackend = config.desiredBackend;
  AuroraBackend selectedBackend = requestedBackend;
  bool windowCreated = false;
  std::string firstGraphicsError;
  const auto rememberGraphicsError = [&] {
    if (firstGraphicsError.empty() && SDL_GetError()[0] != '\0') {
      firstGraphicsError = SDL_GetError();
    }
  };
  if (selectedBackend != BACKEND_AUTO) {
    Log.info("Requested graphics backend: {}", backend_name(selectedBackend));
    if (window::create_window(selectedBackend)) {
      if (webgpu::initialize(selectedBackend)) {
        windowCreated = true;
      } else {
        rememberGraphicsError();
        window::destroy_window();
      }
    } else {
      rememberGraphicsError();
      Log.error("Failed to create a window for backend {}: {}", backend_name(selectedBackend),
                SDL_GetError());
    }
    if (!windowCreated) {
      /* An explicitly requested backend that cannot be brought up falls back to the BACKEND_AUTO
       * search instead of aborting, and the substitution is always reported. */
      Log.error("Requested graphics backend {} is unavailable on this system; "
                "falling back to automatic selection",
                backend_name(requestedBackend));
    }
  }

  if (!windowCreated) {
    for (const auto backendType : PreferredBackendOrder) {
      selectedBackend = backendType;
      if (!window::create_window(selectedBackend)) {
        rememberGraphicsError();
        continue;
      }
      if (webgpu::initialize(selectedBackend)) {
        windowCreated = true;
        break;
      } else {
        rememberGraphicsError();
        window::destroy_window();
      }
    }
  }

  if (!windowCreated) {
    if (firstGraphicsError.empty()) firstGraphicsError = "No supported graphics backend is available";
    SDL_SetError("%s", firstGraphicsError.c_str());
    Log.error("Graphics initialization failed: {}", firstGraphicsError);
    return {
        .initializationStatus = AURORA_INITIALIZATION_GRAPHICS_UNAVAILABLE,
        .initializationError = SDL_GetError(),
    };
  }
  if (requestedBackend != BACKEND_AUTO && selectedBackend != requestedBackend) {
    Log.error("Graphics backend fallback in effect: video.graphics_api requested {}, "
              "running on {}",
              backend_name(requestedBackend), backend_name(selectedBackend));
  }
  g_appliedSurfaceGeneration.store(window::surface_generation(), std::memory_order_release);

  // Initialize SDL_Renderer for ImGui when we can't use a Dawn backend
  if (webgpu::g_backendType == wgpu::BackendType::Null) {
    ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
  }
#else
  AuroraBackend selectedBackend = BACKEND_NULL;
  ASSERT(window::create_window(BACKEND_NULL), "Error creating window: {}", SDL_GetError());
  ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
#endif

  window::show_window();

#ifdef AURORA_ENABLE_GX
  gfx::initialize();

  g_metalfxSupported.store(webgpu::metalfx::supported(g_device, webgpu::g_backendType));
  g_metalfxStatus.store(AURORA_METALFX_DISABLED);

  imgui::create_context();
#endif
  const auto size = window::get_window_size();
  Log.info("Using framebuffer size {}x{} scale {}", size.fb_width, size.fb_height, size.scale);
#ifdef AURORA_ENABLE_GX
  if (g_config.imGuiInitCallback != nullptr) {
    g_config.imGuiInitCallback(&size);
  }
  imgui::initialize();
#endif

  g_initialFrame = true;
  g_config.desiredBackend = selectedBackend;
  return {
      .backend = selectedBackend,
      .userPath = g_config.userPath,
      .cachePath = g_config.cachePath,
      .window = window::get_sdl_window(),
      .windowSize = size,
#ifdef AURORA_ENABLE_GX
      .gpuName = webgpu::adapter_name(),
      .gpuCompatActive = webgpu::g_safeVertexFetch,
#endif
  };
}

#ifdef AURORA_ENABLE_GX
struct AcquiredSurfaceTexture {
  wgpu::Texture texture;
  wgpu::TextureView view;
};

std::optional<AcquiredSurfaceTexture> acquire_surface_texture() noexcept {
  if (!window::is_presentable()) {
    request_surface_reconfigure();
    return std::nullopt;
  }
  if (!g_surface) {
    request_surface_reconfigure();
    return std::nullopt;
  }

  wgpu::SurfaceTexture surfaceTexture;
  static const uint32_t s_testSurfaceLostAt = [] {
    const char* env = std::getenv("RE4_TEST_SURFACE_LOST");
    if (env == nullptr || *env == '\0') {
      return 0u;
    }
    const long v = std::strtol(env, nullptr, 10);
    return v > 0 ? static_cast<uint32_t>(v) : 0u;
  }();
  static const uint32_t s_testVsyncToggleAt = [] {
    const char* env = std::getenv("RE4_TEST_VSYNC_TOGGLE");
    if (env == nullptr || *env == '\0') {
      return 0u;
    }
    const long v = std::strtol(env, nullptr, 10);
    return v > 0 ? static_cast<uint32_t>(v) : 0u;
  }();
  static std::atomic<uint32_t> s_testAcquireCount{0};
  const uint32_t testAcquire =
      (s_testSurfaceLostAt != 0 || s_testVsyncToggleAt != 0)
          ? s_testAcquireCount.fetch_add(1, std::memory_order_relaxed) + 1
          : 0u;
  if (s_testVsyncToggleAt != 0 &&
      (testAcquire == s_testVsyncToggleAt || testAcquire == s_testVsyncToggleAt + 60)) {
    const bool nextVsync = !webgpu::vsync_enabled();
    Log.warn("RE4_TEST_VSYNC_TOGGLE: toggling V-Sync {} on acquire #{}", nextVsync ? "on" : "off", testAcquire);
    webgpu::request_vsync(nextVsync);
  }
  if (s_testSurfaceLostAt != 0 && testAcquire == s_testSurfaceLostAt) {
    Log.warn("RE4_TEST_SURFACE_LOST: forcing surface Lost on acquire #{}", s_testSurfaceLostAt);
    surfaceTexture.status = wgpu::SurfaceGetCurrentTextureStatus::Lost;
  } else {
    g_surface.GetCurrentTexture(&surfaceTexture);
  }
  // Timeouts in a row (each waits up to 1 s) mean the swapchain has no free image left, or the
  // driver stopped returning them: rebuild it instead of timing out on every frame after.
  static int s_timeoutsInRow = 0;
  s_timeoutsInRow = surfaceTexture.status == wgpu::SurfaceGetCurrentTextureStatus::Timeout ? s_timeoutsInRow + 1 : 0;
  switch (surfaceTexture.status) {
  case wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal:
    return AcquiredSurfaceTexture{
        .texture = surfaceTexture.texture,
        .view = surfaceTexture.texture.CreateView(),
    };
  case wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal:
    Log.info("Surface texture is suboptimal, deferring swapchain reconfiguration");
    request_surface_reconfigure();
    return AcquiredSurfaceTexture{
        .texture = surfaceTexture.texture,
        .view = surfaceTexture.texture.CreateView(),
    };
  case wgpu::SurfaceGetCurrentTextureStatus::Timeout:
    Log.warn("Surface texture acquisition timed out");
    if (s_timeoutsInRow >= 2) {
      Log.warn("Surface timed out {} times in a row, rebuilding the swapchain", s_timeoutsInRow);
      s_timeoutsInRow = 0;
      request_surface_reconfigure();
    }
    return std::nullopt;
  case wgpu::SurfaceGetCurrentTextureStatus::Outdated:
    Log.info("Surface texture is {}, reconfiguring swapchain", magic_enum::enum_name(surfaceTexture.status));
    request_surface_reconfigure();
    return std::nullopt;
  case wgpu::SurfaceGetCurrentTextureStatus::Lost:
    Log.warn("Surface texture is {}, requesting surface recreation", magic_enum::enum_name(surfaceTexture.status));
    request_surface_recreate();
    return std::nullopt;
  case wgpu::SurfaceGetCurrentTextureStatus::Error:
    Log.warn("Surface texture is {}, deferring surface recovery", magic_enum::enum_name(surfaceTexture.status));
    request_surface_reconfigure();
    return std::nullopt;
  default:
    Log.error("Failed to get surface texture: {}", magic_enum::enum_name(surfaceTexture.status));
    return std::nullopt;
  }
}

struct PresentationImage {
  webgpu::TextureWithSampler texture;
  wgpu::BindGroup bindGroup;
};

struct PresentationJob {
  std::shared_ptr<PresentationImage> image;
  uint32_t logicalFrame = 0;
  // Absolute deadline on PresentClock stamped by the producer's schedule.
  // Default (epoch) means "present as soon as ready" (no software pacing).
  PresentClock::time_point presentAt{};
  bool interpolated = false;
  // Slot carries a copy of the native image rather than a replayed interpolation. It counts as a
  // present but not toward effectiveFramesPerSecond.
  bool duplicated = false;
  // Whole display periods the group slid forward at encode time (late group).
  uint32_t slidPeriods = 0;
  std::chrono::nanoseconds slidShift{};
  // Interpolated groups only: the presenter calls Present() this much before presentAt. The schedule
  // anchors a group on the retrace after the frame sealed, so without it the in-between slot went out
  // on that vsync and the game's own picture one vsync later: about 10 ms more input delay at 60 FPS
  // than at 30, where a frame presents at its retrace + 6.5 ms. presentAt itself stays the deadline
  // the slide and the backlog drop measure against.
  std::chrono::nanoseconds presentLead{};
  // Time the job was handed to the presenter, so arrival cadence stays independent of presenter holds.
  PresentClock::time_point readyAt{};
  // When the game frame this picture shows (the newer one for an in-between picture) read its input.
  PresentClock::time_point inputSampleAt{};
};

// aurora_note_input_sample: the game's latest controller read, and the input age of each present.
std::atomic<int64_t> g_inputSampleNanos{0};
std::atomic<uint64_t> g_diagDroppedBacklog{0};
std::atomic<uint64_t> g_diagDrainProducer{0};
std::atomic<uint64_t> g_diagDrainEncode{0};
std::atomic<uint64_t> g_diagSkipDraw{0};
bool sixty_diag_enabled() noexcept {
  static const bool on = [] {
    const char* v = std::getenv("RE4_60FPS_DIAG");
    return v != nullptr && v[0] == '1';
  }();
  return on;
}
void record_sixty_diag_present(const PresentationJob& job) noexcept {
  if (!sixty_diag_enabled()) return;
  static PresentClock::time_point s_winStart{};
  static PresentClock::time_point s_lastNew{};
  static std::vector<double> s_dtMs;
  static uint32_t s_new = 0, s_dup = 0, s_tot = 0, s_slid = 0;
  static uint32_t s_lastSlidFrame = UINT32_MAX;
  static double s_natAgeSum = 0.0, s_natAgeMax = 0.0;
  static double s_intAgeSum = 0.0, s_intAgeMax = 0.0;
  static uint32_t s_natAgeN = 0, s_intAgeN = 0;
  static uint64_t s_baseBacklog = 0, s_baseDrainP = 0, s_baseDrainE = 0, s_baseSkip = 0;
  const auto now = PresentClock::now();
  if (s_winStart == PresentClock::time_point{}) s_winStart = now;
  ++s_tot;
  if (job.duplicated) {
    ++s_dup;
  } else {
    ++s_new;
    if (s_lastNew != PresentClock::time_point{}) {
      const double dt = std::chrono::duration<double, std::milli>(now - s_lastNew).count();
      if (dt > 0.0 && dt < 2000.0) s_dtMs.push_back(dt);
    }
    s_lastNew = now;
  }
  if (job.slidPeriods != 0 && job.logicalFrame != s_lastSlidFrame) {
    s_lastSlidFrame = job.logicalFrame;
    ++s_slid;
  }
  if (job.inputSampleAt != PresentClock::time_point{}) {
    const double age = std::chrono::duration<double, std::milli>(now - job.inputSampleAt).count();
    if (age >= 0.0 && age < 1000.0) {
      if (job.interpolated) {
        s_intAgeSum += age;
        s_intAgeMax = (std::max)(s_intAgeMax, age);
        ++s_intAgeN;
      } else {
        s_natAgeSum += age;
        s_natAgeMax = (std::max)(s_natAgeMax, age);
        ++s_natAgeN;
      }
    }
  }
  const double span = std::chrono::duration<double>(now - s_winStart).count();
  if (span >= 1.0) {
    double dtMin = 0.0, dtP50 = 0.0, dtP95 = 0.0, dtMax = 0.0;
    if (!s_dtMs.empty()) {
      std::sort(s_dtMs.begin(), s_dtMs.end());
      dtMin = s_dtMs.front();
      dtP50 = s_dtMs[s_dtMs.size() / 2];
      dtP95 = s_dtMs[static_cast<size_t>((s_dtMs.size() - 1) * 0.95)];
      dtMax = s_dtMs.back();
    }
    const uint64_t b = g_diagDroppedBacklog.load(std::memory_order_relaxed);
    const uint64_t dp = g_diagDrainProducer.load(std::memory_order_relaxed);
    const uint64_t de = g_diagDrainEncode.load(std::memory_order_relaxed);
    const uint64_t fs = g_diagSkipDraw.load(std::memory_order_relaxed);
    Log.info("[60diag-present] span={:.2f}s new={:.1f}/s ({}) dup={} tot={} drop(b/dp/de/fs)={}/{}/{}/{} "
             "dt_ms(min/p50/p95/max)={:.1f}/{:.1f}/{:.1f}/{:.1f} | in_age nat={:.1f}/{:.1f} int={:.1f}/{:.1f} slid={}",
             span, s_new / span, s_new, s_dup, s_tot,
             b - s_baseBacklog, dp - s_baseDrainP, de - s_baseDrainE, fs - s_baseSkip,
             dtMin, dtP50, dtP95, dtMax,
             s_natAgeN ? s_natAgeSum / s_natAgeN : 0.0, s_natAgeMax,
             s_intAgeN ? s_intAgeSum / s_intAgeN : 0.0, s_intAgeMax, s_slid);
    s_winStart = now;
    s_dtMs.clear();
    s_new = s_dup = s_tot = s_slid = 0;
    s_natAgeSum = s_natAgeMax = s_intAgeSum = s_intAgeMax = 0.0;
    s_natAgeN = s_intAgeN = 0;
    s_baseBacklog = b;
    s_baseDrainP = dp;
    s_baseDrainE = de;
    s_baseSkip = fs;
  }
}
void record_input_age(const PresentationJob& job) noexcept {
  if (job.inputSampleAt == PresentClock::time_point{}) return;
  static PresentClock::time_point s_windowStart{};
  static double s_sumMs = 0.0, s_maxMs = 0.0;
  static double s_nativeSumMs = 0.0, s_nativeMaxMs = 0.0;
  static double s_interpSumMs = 0.0, s_interpMaxMs = 0.0;
  static double s_slidTotalMs = 0.0;
  static double s_nativeDeltaSumMs = 0.0, s_interpDeltaSumMs = 0.0;
  static uint32_t s_count = 0, s_nativeCount = 0, s_interpolated = 0;
  static uint32_t s_nativeDeltaCount = 0, s_interpDeltaCount = 0;
  static uint32_t s_slidGroups = 0;
  static uint32_t s_lastSlidFrame = UINT32_MAX;
  const auto now = PresentClock::now();
  const double ageMs = std::chrono::duration<double, std::milli>(now - job.inputSampleAt).count();
  if (ageMs < 0.0 || ageMs > 1000.0) return;
  if (s_windowStart == PresentClock::time_point{}) s_windowStart = now;
  s_sumMs += ageMs;
  s_maxMs = (std::max)(s_maxMs, ageMs);
  ++s_count;
  if (job.interpolated) {
    ++s_interpolated;
    s_interpSumMs += ageMs;
    s_interpMaxMs = (std::max)(s_interpMaxMs, ageMs);
  } else {
    ++s_nativeCount;
    s_nativeSumMs += ageMs;
    s_nativeMaxMs = (std::max)(s_nativeMaxMs, ageMs);
  }
  if (job.slidPeriods != 0 && job.logicalFrame != s_lastSlidFrame) {
    s_lastSlidFrame = job.logicalFrame;
    ++s_slidGroups;
    s_slidTotalMs += std::chrono::duration<double, std::milli>(job.slidShift).count();
  }
  if (job.presentAt != PresentClock::time_point{}) {
    const double deltaMs = std::chrono::duration<double, std::milli>(now - job.presentAt).count();
    if (job.interpolated) {
      s_interpDeltaSumMs += deltaMs;
      ++s_interpDeltaCount;
    } else {
      s_nativeDeltaSumMs += deltaMs;
      ++s_nativeDeltaCount;
    }
  }
  if (now - s_windowStart >= std::chrono::seconds(5)) {
    const auto fmtAge = [](uint32_t n, double sum, double mx) -> std::string {
      if (n == 0) return "none";
      return fmt::format("avg {:.1f} max {:.1f} ({})", sum / n, mx, n);
    };
    const auto fmtDelta = [](uint32_t n, double sum) -> std::string {
      if (n == 0) return "none";
      return fmt::format("{:+.1f} ms", sum / n);
    };
    Log.info("input age: avg {:.1f} ms, max {:.1f} ms over {} presents ({} in-between); "
             "native {}, in-between {}; slid {} groups ({:.1f} ms); "
             "present-presentAt native {}, in-between {}",
             s_sumMs / s_count, s_maxMs, s_count, s_interpolated,
             fmtAge(s_nativeCount, s_nativeSumMs, s_nativeMaxMs),
             fmtAge(s_interpolated, s_interpSumMs, s_interpMaxMs),
             s_slidGroups, s_slidTotalMs,
             fmtDelta(s_nativeDeltaCount, s_nativeDeltaSumMs),
             fmtDelta(s_interpDeltaCount, s_interpDeltaSumMs));
    s_windowStart = now;
    s_sumMs = s_maxMs = 0.0;
    s_nativeSumMs = s_nativeMaxMs = 0.0;
    s_interpSumMs = s_interpMaxMs = 0.0;
    s_slidTotalMs = 0.0;
    s_nativeDeltaSumMs = s_interpDeltaSumMs = 0.0;
    s_count = s_nativeCount = s_interpolated = 0;
    s_nativeDeltaCount = s_interpDeltaCount = 0;
    s_slidGroups = 0;
    s_lastSlidFrame = UINT32_MAX;
  }
}

std::array<std::vector<std::shared_ptr<PresentationImage>>, gx::MaxInterpolatedFrames + 1>
    g_presentationImagePools;

std::shared_ptr<PresentationImage> acquire_presentation_image(size_t slot, uint32_t width,
                                                              uint32_t height) {
  auto& pool = g_presentationImagePools.at(slot);
  // A use count of one means only the pool holds the image, so no job can be reading it. Idle
  // images from an older surface size are dropped here instead of leaking for the run.
  for (auto it = pool.begin(); it != pool.end();) {
    const auto& image = *it;
    if (image->texture.size.width == width && image->texture.size.height == height) {
      if (image.use_count() == 1) {
        return image;
      }
      ++it;
      continue;
    }
    if (image.use_count() == 1) {
      it = pool.erase(it);
    } else {
      ++it;
    }
  }

  auto image = std::make_shared<PresentationImage>();
  image->texture = webgpu::create_render_texture(width, height, false);
  image->bindGroup = webgpu::create_copy_bind_group(image->texture);
  pool.emplace_back(image);
  return image;
}

// V-Sync: how long the last presentation waited to acquire a swapchain image. A long wait
// means the flip queue is backed up (frames queued while V-Sync was switched on); with the game's
// clock locked to the display that backlog never drains by itself, so the presenter drops a frame.
std::atomic<int64_t> g_lastAcquireNanos{0};

bool present_presentation_job(const PresentationJob& job) {
  ZoneScoped;
  const auto submissionStarted = PresentClock::now();
  // Keep the threshold far above compositor and scheduling jitter. The timings below separate a
  // real surface stall from a bad deadline, and only the former needs a rebuild.
  constexpr auto kSurfaceStallThreshold = std::chrono::milliseconds(250);
  std::chrono::nanoseconds surfaceLockDuration{};
  std::chrono::nanoseconds acquireDuration{};
  std::chrono::nanoseconds encodeDuration{};
  std::chrono::nanoseconds finishDuration{};
  std::chrono::nanoseconds submitDuration{};
  std::chrono::nanoseconds scheduleWaitDuration{};
  std::chrono::nanoseconds holdWaitDuration{};
  std::chrono::nanoseconds presentDuration{};
  bool presented = false;
  if (g_surfaceReconfigurePending.load(std::memory_order_acquire) ||
      window::native_resize_pending() || !window::is_presentable()) {
    return false;
  }
  std::chrono::nanoseconds lateBy{};
  if (job.presentAt != PresentClock::time_point{}) {
    // How expired the deadline already is at dequeue. Positive values mean the
    // slot cannot be paced and fires immediately, which is a burst symptom.
    lateBy = std::chrono::duration_cast<std::chrono::nanoseconds>(PresentClock::now() -
                                                                  job.presentAt);
  }
  {
    window::SurfaceLock surfaceLock;
    // Acquire, encode, submit and present are one unit against a configured swapchain, so the
    // surface lock covers all of them. The renderer mutex is deliberately not taken.
    const auto surfaceLockStarted = PresentClock::now();
    std::unique_lock surfaceOwnership(g_surfaceMutex);
    surfaceLockDuration = std::chrono::duration_cast<std::chrono::nanoseconds>(
        PresentClock::now() - surfaceLockStarted);
    // Surface contention is waiting, not encoding, so keep it out of the encode timing where a
    // reconfigure would look like GPU command recording.
    const auto workStarted = PresentClock::now();
    bool surfaceSizeChanged = window::native_resize_pending();
    if (!surfaceSizeChanged &&
        !g_surfaceReconfigurePending.load(std::memory_order_acquire) &&
        window::is_presentable() && g_surface) {
      // native_window_size_matches compares the OS client size with the configured swapchain, which is
      // what native_fb_* reports. One window query instead of SDL's per-call ones.
      surfaceSizeChanged = !window::native_window_size_matches(
          webgpu::g_graphicsConfig.surfaceConfiguration.width,
          webgpu::g_graphicsConfig.surfaceConfiguration.height);
    }
    if (!surfaceSizeChanged && window::is_presentable()) {
      // The previous frame's present may still be on the Vulkan submit thread; its wait is present
      // time, kept out of the acquire that measures backlog.
      const auto presentWaitStarted = PresentClock::now();
      webgpu::vulkan_wait_submit_idle();
      const auto presentWaitDuration =
          std::chrono::duration_cast<std::chrono::nanoseconds>(PresentClock::now() - presentWaitStarted);
      const auto acquireStarted = PresentClock::now();
      g_presenterStep.store(kPresenterAcquire, std::memory_order_relaxed);
      auto acquired = acquire_surface_texture();
      g_presenterStep.store(kPresenterEncode, std::memory_order_relaxed);
      acquireDuration =
          std::chrono::duration_cast<std::chrono::nanoseconds>(PresentClock::now() - acquireStarted);
      g_lastAcquireNanos.store(acquireDuration.count(), std::memory_order_relaxed);
      if (acquired) {
        const wgpu::CommandEncoderDescriptor encoderDescriptor{
            .label = "Presentation encoder",
        };
        const auto encoder = g_device.CreateCommandEncoder(&encoderDescriptor);
        const std::array attachments{
            wgpu::RenderPassColorAttachment{
                .view = acquired->view,
                .loadOp = wgpu::LoadOp::Clear,
                .storeOp = wgpu::StoreOp::Store,
            },
        };
        const wgpu::RenderPassDescriptor renderPassDescriptor{
            .label = "Presentation copy pass",
            .colorAttachmentCount = attachments.size(),
            .colorAttachments = attachments.data(),
        };
        const auto pass = encoder.BeginRenderPass(&renderPassDescriptor);
        // A pre-rotated swapchain is in the panel's orientation: width and height swap at 90/270.
        const int rotation = webgpu::surface_rotation();
        const bool swapAxes = rotation == 90 || rotation == 270;
        const auto& surfaceConfig = webgpu::g_graphicsConfig.surfaceConfiguration;
        pass.SetPipeline(webgpu::surface_copy_pipeline(rotation));
        pass.SetBindGroup(0, job.image->bindGroup, 0, nullptr);
        // The swapchain image's own size: on PowerVR it is narrower than the surface (width rounded
        // down to 32, webgpu/gpu.cpp), and a viewport wider than the attachment is invalid.
        const uint32_t imageWidth = acquired->texture ? acquired->texture.GetWidth()
                                                      : (swapAxes ? surfaceConfig.height : surfaceConfig.width);
        const uint32_t imageHeight = acquired->texture ? acquired->texture.GetHeight()
                                                       : (swapAxes ? surfaceConfig.width : surfaceConfig.height);
        pass.SetViewport(0.f, 0.f, static_cast<float>(imageWidth), static_cast<float>(imageHeight), 0.f, 1.f);
        pass.Draw(3);
        pass.End();
        const auto encodeFinished = PresentClock::now();
        encodeDuration = std::chrono::duration_cast<std::chrono::nanoseconds>(
            encodeFinished - workStarted - acquireDuration);
        const wgpu::CommandBufferDescriptor cmdBufDescriptor{
            .label = "Presentation command buffer",
        };
        const auto finishStarted = PresentClock::now();
        const auto buffer = encoder.Finish(&cmdBufDescriptor);
        finishDuration = std::chrono::duration_cast<std::chrono::nanoseconds>(
            PresentClock::now() - finishStarted);
        const auto submitStarted = PresentClock::now();
        {
          std::lock_guard submitLock(g_queueSubmitMutex);
          g_queue.Submit(1, &buffer);
        }
        submitDuration = std::chrono::duration_cast<std::chrono::nanoseconds>(
            PresentClock::now() - submitStarted);
        // Pace the Present() call itself, not the whole unit, so acquire/encode/submit variance stays out
        // of the cadence. Holding the image across the wait is safe while the surface lock is held.
        if (job.presentAt != PresentClock::time_point{}) {
          const auto scheduleWaitStarted = PresentClock::now();
          g_presenterStep.store(kPresenterScheduleWait, std::memory_order_relaxed);
          wait_until_precise(job.presentAt - job.presentLead);
          scheduleWaitDuration = std::chrono::duration_cast<std::chrono::nanoseconds>(
              PresentClock::now() - scheduleWaitStarted);
        }
        // A native resize can arrive after acquisition, so drop the obsolete image and let the render
        // worker reconfigure at its ordered frame boundary.
        if (!g_surfaceReconfigurePending.load(std::memory_order_acquire) &&
            !window::native_resize_pending() && window::is_presentable() &&
            window::native_window_size_matches(
                webgpu::g_graphicsConfig.surfaceConfiguration.width,
                webgpu::g_graphicsConfig.surfaceConfiguration.height)) {
          // 30 FPS picture slack (default on in 30 FPS mode with V-Sync) or Even Frame Pacing hold.
          // Duplicate refresh re-presents skip the 30 FPS beat hold so they present on the odd refresh.
          g_presenterStep.store(kPresenterHold, std::memory_order_relaxed);
          const bool vsync = webgpu::vsync_enabled();
          const bool mode30 = !job.interpolated && !job.duplicated && !aurora_frame_generation_active();
          const PictureSlackMode slackMode = picture_slack_mode();
          const bool slack = vsync && mode30 && slackMode != PictureSlackMode::ForcedOff;
          const bool hold = !job.duplicated && picture_hold_enabled();
          const bool measureOnly = vsync && mode30 && slackMode == PictureSlackMode::ForcedOff;
          const auto holdStarted = PresentClock::now();
          const int64_t shownVsync =
              (slack || hold || measureOnly) ? picture_rhythm_before_present(vsync, hold, slack, job.readyAt) : 0;
          holdWaitDuration = std::chrono::duration_cast<std::chrono::nanoseconds>(PresentClock::now() - holdStarted);
          g_presenterStep.store(kPresenterPresent, std::memory_order_relaxed);
          const auto presentStarted = PresentClock::now();
          wgpu::Status presentStatus;
          {
            std::lock_guard submitLock(g_queueSubmitMutex);
            presentStatus = g_surface.Present();
          }
          presentDuration = presentWaitDuration + std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                      PresentClock::now() - presentStarted);
          // Only the acquire counts as backlog (as in 1.0). Counting a slow Present() too dropped
          // every other frame on GPU-bound phones (Mali-G57 MP1, gpu ~20 ms): the GPU still drew the
          // dropped frames, so the picture judders at half rate while the game never slows down.
          if (presentStatus == wgpu::Status::Success) {
            presented = true;
            record_refresh_present_telemetry(job.duplicated);
            if (!job.duplicated) {
              picture_rhythm_shown(shownVsync);
              record_input_age(job);
              record_sixty_diag_present(job);
            }
            record_successful_present(
                job.interpolated, job.logicalFrame, acquireDuration, encodeDuration,
                finishDuration, submitDuration, presentDuration,
                std::chrono::duration_cast<std::chrono::nanoseconds>(PresentClock::now() -
                                                                     submissionStarted),
                job.duplicated, job.slidPeriods, lateBy);
          } else {
            Log.warn("Surface present failed: {}", static_cast<int>(presentStatus));
            request_surface_reconfigure();
          }
        } else {
          // The image stays acquired until the swapchain is rebuilt: a few skipped presents use up
          // every image and each later acquire times out (frozen screen, Adreno 616 with Turnip).
          request_surface_reconfigure();
        }
        acquired.reset();
      }
    }
  }
  const auto totalDuration =
      std::chrono::duration_cast<std::chrono::nanoseconds>(PresentClock::now() - submissionStarted);
  constexpr int kStallRebuildThreshold = 3;
  constexpr auto kStallRebuildCooldown = std::chrono::seconds(5);
  static int s_consecutiveStalledPresents = 0;
  static PresentClock::time_point s_lastStallRebuild{};
  if (totalDuration >= kSurfaceStallThreshold) {
    const auto surfaceWorkDuration =
        acquireDuration + encodeDuration + finishDuration + submitDuration + presentDuration;
    const bool surfaceStalled = surfaceWorkDuration >= kSurfaceStallThreshold;
    bool rebuildRequested = false;
    if (surfaceStalled) {
      ++s_consecutiveStalledPresents;
      const auto now = PresentClock::now();
      if (s_consecutiveStalledPresents >= kStallRebuildThreshold &&
          (s_lastStallRebuild == PresentClock::time_point{} ||
           now - s_lastStallRebuild >= kStallRebuildCooldown)) {
        s_lastStallRebuild = now;
        s_consecutiveStalledPresents = 0;
        rebuildRequested = true;
      }
    } else {
      s_consecutiveStalledPresents = 0;
    }
    Log.warn("Presentation job took {:.1f} ms (surface lock {:.1f}, acquire {:.1f}, encode {:.1f}, "
             "finish {:.1f}, submit {:.1f}, schedule wait {:.1f}, present {:.1f}){}",
             std::chrono::duration<double, std::milli>(totalDuration).count(),
             std::chrono::duration<double, std::milli>(surfaceLockDuration).count(),
             std::chrono::duration<double, std::milli>(acquireDuration).count(),
             std::chrono::duration<double, std::milli>(encodeDuration).count(),
             std::chrono::duration<double, std::milli>(finishDuration).count(),
             std::chrono::duration<double, std::milli>(submitDuration).count(),
             std::chrono::duration<double, std::milli>(scheduleWaitDuration).count(),
             std::chrono::duration<double, std::milli>(presentDuration).count(),
             rebuildRequested ? "; rebuilding the surface" : "");
    if (rebuildRequested) {
      // itel A666LN (Mali-G57 MP1, Vulkan 1.3.225, 2026-11-08): with V-Sync on, vkQueuePresentKHR
      // blocked 250-700 ms again and again and the game looked frozen; rebuilding the swapchain did
      // not help. If a second stall rebuild is needed while V-Sync is on, drop to the non-blocking
      // present mode for the rest of the session.
      static int s_vsyncStallRebuilds = 0;
      if (webgpu::vsync_enabled() && ++s_vsyncStallRebuilds >= 2) {
        s_vsyncStallRebuilds = 0;
        Log.warn("V-Sync present keeps stalling on this device; turning V-Sync off for this session");
        webgpu::request_vsync(false);
      }
      request_surface_reconfigure();
    }
  } else {
    s_consecutiveStalledPresents = 0;
    // Shorter hitches than the stall warning, which still cost a 60 Hz frame: logged (at most 30 a
    // minute) so dropped frames on a player's machine show where the presenter lost the time.
    static PresentClock::time_point s_hitchWindow{};
    static int s_hitchesLogged = 0;
    const auto hitchNow = PresentClock::now();
    if (hitchNow - s_hitchWindow > std::chrono::minutes(1)) {
      s_hitchWindow = hitchNow;
      s_hitchesLogged = 0;
    }
    // The schedule wait and picture slack/hold are the pacing itself, not lost time.
    const auto workDuration = totalDuration - scheduleWaitDuration - holdWaitDuration;
    if ((workDuration >= std::chrono::milliseconds(12) || lateBy >= std::chrono::milliseconds(8) || !presented) &&
        s_hitchesLogged++ < 30) {
      Log.info("Presentation hitch: {:.1f} ms{} (late at dequeue {:.1f}, acquire {:.1f}, encode {:.1f}, submit "
               "{:.1f}, schedule wait {:.1f}, present {:.1f})",
               std::chrono::duration<double, std::milli>(totalDuration).count(), presented ? "" : ", not presented",
               std::chrono::duration<double, std::milli>(lateBy).count(),
               std::chrono::duration<double, std::milli>(acquireDuration).count(),
               std::chrono::duration<double, std::milli>(encodeDuration).count(),
               std::chrono::duration<double, std::milli>(submitDuration).count(),
               std::chrono::duration<double, std::milli>(scheduleWaitDuration).count(),
               std::chrono::duration<double, std::milli>(presentDuration).count());
    }
  }
  return presented;
}

struct PresenterState {
  std::mutex mutex;
  std::condition_variable cv;
  std::thread thread;
  std::deque<PresentationJob> jobs;
  bool started = false;
  bool stop = false;
  bool presenting = false;
};

PresenterState g_presenter;
std::atomic<bool> g_presenterStarted{false};

void presenter_main() noexcept {
  g_presenterTid.store(current_tid(), std::memory_order_relaxed);
  if (!SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH)) {
    Log.warn("Could not raise the asynchronous presenter thread priority: {}", SDL_GetError());
  }
  PresentationJob lastJob;
  PresentClock::time_point lastPresentAt{};
  for (;;) {
    PresentationJob job;
    bool isDupRefresh = false;
    {
      std::unique_lock lock(g_presenter.mutex);
      const bool repeatRefresh = present_every_refresh_enabled() && lastJob.image != nullptr &&
                                 !aurora_frame_generation_active() &&
                                 !g_surfaceReconfigurePending.load(std::memory_order_acquire) &&
                                 window::is_presentable();
      if (repeatRefresh && g_presenter.jobs.empty() && !g_presenter.stop) {
        // Target steady 60 Hz refresh cadence (or display period if slower than 60 Hz).
        const int64_t dispNs = g_displayPeriodNs.load(std::memory_order_relaxed);
        constexpr int64_t kSixtyHzNs = 16'666'667ll;
        const auto period = std::chrono::nanoseconds(dispNs > kSixtyHzNs ? dispNs : kSixtyHzNs);
        const auto nextAt = lastPresentAt != PresentClock::time_point{} ? (lastPresentAt + period) : PresentClock::now() + period;
        g_presenter.cv.wait_until(lock, nextAt, [] { return g_presenter.stop || !g_presenter.jobs.empty(); });
      } else {
        g_presenter.cv.wait(lock, [] { return g_presenter.stop || !g_presenter.jobs.empty(); });
      }
      if (g_presenter.stop && g_presenter.jobs.empty()) {
        lastJob = {};
        break;
      }
      if (g_presenter.jobs.empty()) {
        if (!present_every_refresh_enabled() || lastJob.image == nullptr ||
            g_surfaceReconfigurePending.load(std::memory_order_acquire) || !window::is_presentable()) {
          lastJob = {};
          continue;
        }
        job = lastJob;
        job.duplicated = true;
        job.interpolated = false;
        job.presentAt = {};
        job.readyAt = PresentClock::now();
        isDupRefresh = true;
      } else {
        job = std::move(g_presenter.jobs.front());
        g_presenter.jobs.pop_front();
        // V-Sync only, never for an inserted (interpolated) slot: drop this frame when the swapchain
        // is backed up, or when it is already late and a newer one waits. A slow scene with no
        // backlog presents every frame, late or not.
        if (webgpu::vsync_enabled() && !job.interpolated && job.presentAt != PresentClock::time_point{}) {
          constexpr auto kBacklog = std::chrono::milliseconds(8);
          const bool backedUp = g_lastAcquireNanos.exchange(0, std::memory_order_relaxed) >
                                std::chrono::duration_cast<std::chrono::nanoseconds>(kBacklog).count();
          const bool lateWithNewer = !g_presenter.jobs.empty() && PresentClock::now() - job.presentAt > kBacklog;
          if (backedUp || lateWithNewer) {
            g_diagDroppedBacklog.fetch_add(1, std::memory_order_relaxed);
            lock.unlock();
            g_presenter.cv.notify_all();  // wait_for_presenter_idle may be waiting for the queue to empty
            continue;
          }
        }
      }
      g_presenter.presenting = true;
    }
    g_presenter.cv.notify_all();

    const bool ok = present_presentation_job(job);
    lastPresentAt = PresentClock::now();
    if (!isDupRefresh) {
      if (ok && present_every_refresh_enabled() && job.image != nullptr) {
        lastJob = job;
      } else if (!present_every_refresh_enabled() || g_surfaceReconfigurePending.load(std::memory_order_acquire)) {
        lastJob = {};
      }
    } else if (!ok || g_surfaceReconfigurePending.load(std::memory_order_acquire)) {
      lastJob = {};
    }
    g_presenterStep.store(kPresenterIdle, std::memory_order_relaxed);
    // The job above holds SDL's activity mutex (window::SurfaceLock) from acquire to Present, and
    // SDLActivity's input callbacks (onNativeMouse/Touch/Key) take the same mutex on the Java UI
    // thread. With jobs back to back the presenter took it again within microseconds, so the UI
    // thread lost every race: F10 open with a screen recorder slowing dequeueBuffer left a mouse
    // move waiting over 10 s, an ANR (tester trace, Xiaomi 22101320G, 2026-11-26). A short gap lets
    // a waiting thread in; the next job's own schedule wait absorbs it. Android only: elsewhere
    // SurfaceLock takes nothing, and a 1 ms sleep can last a whole timer tick on Windows.
#if defined(__ANDROID__)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif

    {
      std::lock_guard lock(g_presenter.mutex);
      g_presenter.presenting = false;
    }
    g_presenter.cv.notify_all();
  }
}

void ensure_presenter_started() {
  std::lock_guard lock(g_presenter.mutex);
  if (g_presenter.started) {
    return;
  }
  g_presenter.stop = false;
  g_presenter.presenting = false;
  g_presenter.thread = std::thread(presenter_main);
  g_presenter.started = true;
  g_presenterStarted.store(true, std::memory_order_release);
  Log.info("Enabled bounded asynchronous presentation worker");
}

void wait_for_presenter_idle() noexcept {
  if (!g_presenterStarted.load(std::memory_order_acquire)) {
    return;
  }
  std::unique_lock lock(g_presenter.mutex);
  g_presenter.cv.wait(
      lock, [] { return g_presenter.jobs.empty() && !g_presenter.presenting; });
}

void enqueue_presentations(std::vector<PresentationJob>&& jobs) {
  ensure_presenter_started();
  // Scale the bound with the group being handed over: a 240 Hz frame enqueues four jobs at once,
  // and a bound sized for two groups blocked the frame worker on a draining one.
  const size_t maximumQueuedJobs =
      (std::max)(static_cast<size_t>(2 * (gx::MaxInterpolatedFrames + 1)), 3 * jobs.size());
  std::unique_lock lock(g_presenter.mutex);
  if (g_presenter.stop) {
    return;
  }
  if (g_presenter.jobs.size() + jobs.size() > maximumQueuedJobs) {
    // Presentation is a real-time stream, not a lossless queue: waiting for room couples the guest
    // and audio clocks to a blocked Present(). Keep the newest group and drop obsolete images.
    const size_t dropped = g_presenter.jobs.size();
    g_presenter.jobs.clear();
    if (dropped != 0) {
      g_droppedPresents.fetch_add(dropped, std::memory_order_relaxed);
      // A stuck Present can keep replacement mode active for a while.  Aggregate
      // the warning instead of turning a driver stall into a log flood.
      static size_t droppedSinceWarning = 0;
      static PresentClock::time_point lastWarning{};
      droppedSinceWarning += dropped;
      const auto now = PresentClock::now();
      if (lastWarning == PresentClock::time_point{} || now - lastWarning >= std::chrono::seconds(1)) {
        Log.warn("Presenter fell behind; dropped {} stale presentation jobs", droppedSinceWarning);
        droppedSinceWarning = 0;
        lastWarning = now;
      }
    }
  }
  const auto readyAt = PresentClock::now();
  for (auto& job : jobs) {
    if (job.readyAt == PresentClock::time_point{}) {
      job.readyAt = readyAt;
    }
    g_presenter.jobs.emplace_back(std::move(job));
  }
  lock.unlock();
  g_presenter.cv.notify_all();
}

void stop_presenter() noexcept {
  if (!g_presenterStarted.load(std::memory_order_acquire)) {
    return;
  }
  {
    std::lock_guard lock(g_presenter.mutex);
    g_presenter.stop = true;
  }
  g_presenter.cv.notify_all();
  if (g_presenter.thread.joinable()) {
    g_presenter.thread.join();
  }
  {
    std::lock_guard lock(g_presenter.mutex);
    g_presenter.jobs.clear();
    g_presenter.started = false;
    g_presenter.presenting = false;
  }
  g_presenterStarted.store(false, std::memory_order_release);
}

struct MetalFXSlot {
  webgpu::metalfx::Size size{};
  std::unique_ptr<webgpu::metalfx::SpatialScaler> scaler;
  wgpu::BindGroup bindGroup;
};
std::array<MetalFXSlot, gx::MaxInterpolatedFrames + 1> g_metalfxSlots;
size_t g_metalfxNextSlot = 0;
webgpu::metalfx::SpatialScaler* g_metalfxPendingOutput = nullptr;
bool g_metalfxFailed = false;

void metalfx_failed(const std::string& reason) {
  Log.warn("MetalFX spatial upscaling disabled: {}; using normal presentation", reason);
  g_metalfxFailed = true;
  g_metalfxStatus.store(AURORA_METALFX_ERROR);
  g_metalfxPendingOutput = nullptr;
  g_metalfxSlots = {};
}

wgpu::BindGroup upscale_presentation(wgpu::CommandEncoder& encoder,
                                     const webgpu::PresentSource& source,
                                     const webgpu::Viewport& viewport, bool enabled) {
  if (!enabled) {
    g_metalfxSlots = {};
    g_metalfxFailed = false;
    g_metalfxStatus.store(AURORA_METALFX_DISABLED);
    return {};
  }
  if (!g_metalfxSupported.load()) {
    g_metalfxStatus.store(AURORA_METALFX_UNSUPPORTED);
    return {};
  }
  if (g_metalfxFailed) return {};
  const webgpu::metalfx::Size size{
      source.size.width, source.size.height,
      static_cast<uint32_t>(viewport.width), static_cast<uint32_t>(viewport.height),
      webgpu::g_graphicsConfig.surfaceConfiguration.format,
  };
  // The existing copy path samples perceptual values from unorm game images.
  // Do not introduce implicit sRGB decoding or downscaling into MetalFX.
  if (!size.inputWidth || !size.inputHeight || size.inputWidth >= size.outputWidth ||
      size.inputHeight >= size.outputHeight ||
      (source.format != wgpu::TextureFormat::RGBA8Unorm && source.format != wgpu::TextureFormat::BGRA8Unorm)) {
    g_metalfxStatus.store(AURORA_METALFX_NOT_UPSCALING);
    return {};
  }
  auto& slot = g_metalfxSlots[g_metalfxNextSlot++ % g_metalfxSlots.size()];
  if (!slot.scaler || !(slot.size == size)) {
    slot = {};
    std::string error;
    slot.scaler = webgpu::metalfx::create(g_instance, g_device, size, error);
    if (!slot.scaler) {
      if (error.empty()) g_metalfxStatus.store(AURORA_METALFX_NOT_UPSCALING);
      else metalfx_failed(error);
      return {};
    }
    slot.size = size;
    wgpu::SamplerDescriptor samplerDescriptor{};
    samplerDescriptor.magFilter = wgpu::FilterMode::Linear;
    samplerDescriptor.minFilter = wgpu::FilterMode::Linear;
    slot.bindGroup = webgpu::create_copy_bind_group(slot.scaler->output_view(),
                                                   g_device.CreateSampler(&samplerDescriptor));
    Log.info("MetalFX spatial slot: {}x{} -> {}x{}", size.inputWidth, size.inputHeight,
             size.outputWidth, size.outputHeight);
  }
  if (!slot.scaler->begin_input()) {
    metalfx_failed(slot.scaler->error());
    return {};
  }
  const wgpu::RenderPassColorAttachment attachment{
      .view = slot.scaler->input_view(),
      .loadOp = wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
  };
  const wgpu::RenderPassDescriptor descriptor{
      .label = "MetalFX input copy",
      .colorAttachmentCount = 1,
      .colorAttachments = &attachment,
  };
  auto pass = encoder.BeginRenderPass(&descriptor);
  pass.SetPipeline(webgpu::g_CopyPipeline);
  pass.SetBindGroup(0, source.bindGroup);
  pass.SetViewport(0, 0, static_cast<float>(size.inputWidth), static_cast<float>(size.inputHeight), 0, 1);
  pass.Draw(3);
  pass.End();
  // Submit the sealed scene and input copy before crossing to the native queue.
  // The replacement encoder composites the upscaled image and ImGui normally.
  auto buffer = encoder.Finish();
  {
    std::lock_guard submitLock(g_queueSubmitMutex);
    g_queue.Submit(1, &buffer);
  }
  encoder = g_device.CreateCommandEncoder();
  if (!slot.scaler->upscale()) {
    metalfx_failed(slot.scaler->error());
    return {};
  }
  g_metalfxPendingOutput = slot.scaler.get();
  g_metalfxStatus.store(AURORA_METALFX_ACTIVE);
  return slot.bindGroup;
}

// Where the last picture went on the surface (left, top, width, height) and the surface's size, for
// aurora_get_picture_map.
std::atomic<float> g_pictureViewport[6]{};

// `presentSource` is latched in the seal prologue: by the time this encodes, the producer's next
// gfx::begin_frame() may already have cleared the display-copy override.
wgpu::BindGroup encode_presentation_snapshot(wgpu::CommandEncoder& encoder,
                                              const webgpu::PresentSource& presentSource,
                                              const PresentationImage& image,
                                              bool includeImGui, bool metalfxEnabled,
                                              const wgpu::BindGroup* cachedMetalFXOutput = nullptr) {
  ZoneScoped;
  auto viewport = webgpu::calculate_present_viewport(
      image.texture.size.width, image.texture.size.height, presentSource.size.width,
      presentSource.size.height);
  float presentAspect = 0.f;
  if (window::get_present_aspect_ratio(presentAspect)) {
    viewport = webgpu::calculate_present_viewport_for_aspect(
        image.texture.size.width, image.texture.size.height, presentAspect);
  }
  g_pictureViewport[0].store(viewport.left, std::memory_order_relaxed);
  g_pictureViewport[1].store(viewport.top, std::memory_order_relaxed);
  g_pictureViewport[2].store(viewport.width, std::memory_order_relaxed);
  g_pictureViewport[3].store(viewport.height, std::memory_order_relaxed);
  g_pictureViewport[4].store(static_cast<float>(image.texture.size.width), std::memory_order_relaxed);
  g_pictureViewport[5].store(static_cast<float>(image.texture.size.height), std::memory_order_relaxed);
  wgpu::BindGroup presentBindGroup = presentSource.bindGroup;
  wgpu::BindGroup newMetalFXOutput;
  bool fsrUpscaled = false;
  bool sgsrUpscaled = false;
  if (cachedMetalFXOutput && *cachedMetalFXOutput) {
    presentBindGroup = *cachedMetalFXOutput;
  } else if (auto upscaled = upscale_presentation(encoder, presentSource, viewport, metalfxEnabled)) {
    presentBindGroup = std::move(upscaled);
    newMetalFXOutput = presentBindGroup;
  } else if (webgpu::fsr::mode() == 3) {
    sgsrUpscaled = webgpu::sgsr::encode_upscale(encoder, presentSource, viewport);
  } else {
    fsrUpscaled = webgpu::fsr::encode_upscale(encoder, presentSource.bindGroup, presentSource.size, viewport);
  }
  {
    const std::array attachments{
        wgpu::RenderPassColorAttachment{
            .view = image.texture.view,
            .loadOp = wgpu::LoadOp::Clear,
            .storeOp = wgpu::StoreOp::Store,
        },
    };
    const wgpu::RenderPassDescriptor renderPassDescriptor{
        .label = "Interpolation snapshot pass",
        .colorAttachmentCount = attachments.size(),
        .colorAttachments = attachments.data(),
    };
    const auto pass = encoder.BeginRenderPass(&renderPassDescriptor);
    pass.SetViewport(viewport.left, viewport.top, viewport.width, viewport.height,
                     viewport.znear, viewport.zfar);
    if (sgsrUpscaled) {
      webgpu::sgsr::draw(pass);
    } else if (fsrUpscaled) {
      webgpu::fsr::draw_sharpened(pass);
    } else {
      pass.SetPipeline(webgpu::g_CopyPipeline);
      pass.SetBindGroup(0, presentBindGroup, 0, nullptr);
      pass.Draw(3);
    }
    // ImGui goes into the same pass: a pass of its own loaded and stored the whole display-sized
    // image once more (about 1-2 ms of GPU a frame on an Adreno 618).
    if (includeImGui) {
      pass.SetViewport(0.f, 0.f, static_cast<float>(image.texture.size.width),
                       static_cast<float>(image.texture.size.height), 0.f, 1.f);
      imgui::render(pass);
    }
    pass.End();
  }
  return newMetalFXOutput;
}
#endif

void shutdown() noexcept {
  stop_frame_worker();
#ifdef AURORA_ENABLE_GX
  stop_presenter();
  g_presentationImagePools = {};
  g_metalfxSlots = {};
  g_metalfxPendingOutput = nullptr;
  g_metalfxNextSlot = 0;
  g_metalfxFailed = false;
  g_metalfxRequested.store(false);
  g_metalfxSupported.store(false);
  g_metalfxStatus.store(AURORA_METALFX_DISABLED);
  imgui::shutdown();
  gfx::shutdown();
  webgpu::shutdown();
#endif
  input::shutdown();
  window::shutdown();
}

const AuroraEvent* update() noexcept {
  ZoneScoped;
  if (g_initialFrame) {
    g_initialFrame = false;
    input::initialize();
  }
  return window::poll_events();
}

bool begin_frame_impl(bool pumpEvents, ImGuiFramePolicy imguiPolicy, bool* imguiNewFrameOwed) noexcept {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  webgpu::fail_if_device_lost();
  if (pumpEvents) {
    window::pump_events();
  }
  const bool surfaceReconfigurePending =
      g_surfaceReconfigurePending.load(std::memory_order_acquire) || surface_generation_changed();
  const bool surfaceMutationRequired =
      surfaceReconfigurePending || webgpu::vsync_change_pending() || !window::is_presentable() || !g_surface ||
      window::native_resize_pending() ||
      !window::native_window_size_matches(
          webgpu::g_graphicsConfig.surfaceConfiguration.width,
          webgpu::g_graphicsConfig.surfaceConfiguration.height);
  if (surfaceMutationRequired) {
    wait_for_presenter_idle();
    window::SurfaceLock surfaceLock;
    // Reconfiguring invalidates any image the presenter holds, so take the surface exclusively; a
    // drained queue does not stop a later job. Order is surface before renderer everywhere.
    std::lock_guard surfaceOwnership(g_surfaceMutex);
    std::lock_guard gpuLock(g_rendererGpuMutex);
    // Surface configuration belongs to the render thread; the SDL thread must not reconfigure Dawn
    // while this worker is acquiring or presenting.
    if (!window::is_presentable()) {
      webgpu::release_surface();
      return false;
    }
    if (window::is_paused()) {
      return false;
    }
    const bool generationChanged = surface_generation_changed();
    const bool consumeSurfaceReconfigure =
        g_surfaceReconfigurePending.exchange(false, std::memory_order_acq_rel);
    const bool consumeSurfaceRecreate =
        g_surfaceRecreatePending.exchange(false, std::memory_order_acq_rel) || generationChanged;
    // Apply any pending V-Sync mode before recreating/reconfiguring so we only build one swapchain.
    const bool vsyncChanged = webgpu::take_vsync_change();
    if (!g_surface || consumeSurfaceReconfigure || consumeSurfaceRecreate) {
      const uint64_t targetGen = window::surface_generation();
      // Reconfigure in place unless the surface was actually lost or destroyed. See
      // g_surfaceRecreatePending for why destroying a live surface here is fatal
      // while a capture overlay is attached.
      if (!webgpu::refresh_surface(consumeSurfaceRecreate) || !g_surface) {
        request_surface_recreate();
        return false;
      }
      g_appliedSurfaceGeneration.store(targetGen, std::memory_order_release);
    } else if (vsyncChanged) {
      const auto size = window::get_window_size();
      webgpu::resize_swapchain(size.fb_width, size.fb_height, size.native_fb_width, size.native_fb_height, true);
    }
    if (window::native_resize_pending() ||
        !window::native_window_size_matches(webgpu::g_graphicsConfig.surfaceConfiguration.width,
                                            webgpu::g_graphicsConfig.surfaceConfiguration.height)) {
      window::sync_frame_buffer_size();
    }
  } else if (window::is_paused()) {
    return false;
  }

  return begin_frame_render_state_impl(imguiPolicy, imguiNewFrameOwed);
#else
  (void)imguiPolicy;
  (void)imguiNewFrameOwed;
  return true;
#endif
}

bool begin_frame_render_state_impl(ImGuiFramePolicy imguiPolicy, bool* imguiNewFrameOwed) noexcept {
#ifdef AURORA_ENABLE_GX
  std::lock_guard gpuLock(g_rendererGpuMutex);
  if (window::frame_buffer_resize_pending()) {
    window::sync_frame_buffer_size();
  }
  // Note the debt before gfx::begin_frame() can fail: the synchronous path always started the
  // ImGui frame here, and the runtime's retry loop depends on that pairing.
  if (imguiPolicy == ImGuiFramePolicy::Immediate) {
    imgui::new_frame(window::get_window_size());
  } else if (imguiNewFrameOwed != nullptr) {
    *imguiNewFrameOwed = true;
  }
  if (!gfx::begin_frame()) {
    return false;
  }
#else
  (void)imguiPolicy;
  (void)imguiNewFrameOwed;
#endif
  return true;
}

#ifdef AURORA_ENABLE_GX
// Everything the mutex-free encode phase needs, latched while the renderer GPU mutex is held.
// None of it may be re-read from a global later; the producer has already begun the next frame.
struct SealedFrameContext {
  wgpu::CommandEncoder encoder; // slot 0's encoder; already holds the staging copies
  webgpu::PresentSource presentSource{};
  uint64_t scheduleBaseNanos = 0;
  uint64_t scheduleIntervalNanos = 0;
  uint32_t interpolatedFrameCount = 0;
  uint32_t drainOriginalJobCount = 1;
  uint32_t snapshotWidth = 1;
  uint32_t snapshotHeight = 1;
  uint32_t logicalFrame = 0;
  PresentClock::time_point inputSampleAt{};
  bool interpolationActive = false;
  bool replayInterpolatedFrames = false;
  bool drainSlot = false; // drop in-between slot once to drain an ahead-of-real-time schedule
  bool metalfxEnabled = false;
  bool skipDraw = false;  // frameskip: encode only the texture bakes, present nothing
  bool lite = false;      // 60 FPS Lite: one reprojected picture before this frame's own
};

std::atomic<bool> g_presentDrainRequested{false};
bool present_drain_enabled() noexcept {
  static const bool enabled = [] {
    const char* v = std::getenv("RE4_PRESENT_DRAIN");
    return v == nullptr || v[0] != '0';
  }();
  return enabled;
}

// Frameskip (aurora_set_frameskip). The copy destinations of the frame being recorded and of the one
// before: a frame that copies somewhere new (or makes a new copy texture) is always drawn, since a
// one-off copy (a menu's backdrop) would otherwise stay unrendered for as long as it is shown.
std::atomic<int> g_frameskipMode{0};
std::atomic<bool> g_frameLate{false};
std::atomic<uint64_t> g_skippedFrames{0};
std::mutex g_copyDestMutex;
std::vector<const void*> g_copyDestsFrame, g_copyDestsPrev;
bool g_copyDestNew = false;

bool take_frame_copy_novelty() noexcept {
  std::lock_guard lock(g_copyDestMutex);
  const bool novel = g_copyDestNew;
  g_copyDestsPrev.swap(g_copyDestsFrame);
  g_copyDestsFrame.clear();
  g_copyDestNew = false;
  return novel;
}

bool decide_frameskip(bool copyNovelty, bool interpolationActive) noexcept {
  static bool s_lastSkipped = false;
  const int mode = g_frameskipMode.load(std::memory_order_relaxed);
  const bool late = g_frameLate.exchange(false, std::memory_order_relaxed);
  // Always acts as Auto here (60 FPS off): drawing every other frame of a 30 fps game left 15 fps on
  // screen (itel P661N, Mali-G57: 10-20 fps shown at the 30 cap, 35-50 with 60 FPS Lite). Always
  // keeps its every-other meaning only for Lite's inserted pictures (aurora_report_producer_paced).
  bool skip = !s_lastSkipped && mode >= 1 && late;
  // 60 FPS on: never skip. A late frame is sealed without its in-between slots (interpolationActive
  // false), so Auto used to skip exactly those and leave a gap of three pictures (Redmi: 8-12 skips a
  // second, 22-28 game fps, heavy stutter). 60 FPS has its own drop back to 30 under load.
  if (copyNovelty || interpolationActive || aurora_get_frame_interpolation_fps() != 0) {
    skip = false;
  }
  s_lastSkipped = skip;
  if (skip) {
    g_skippedFrames.fetch_add(1, std::memory_order_relaxed);
  }
  return skip;
}

// Phase 1: everything that touches producer-shared renderer state. Needs g_rendererGpuMutex and
// a FIFO already drained into the recorded pass list.
void seal_frame_locked(gfx::SealedFrame& sealedFrame, SealedFrameContext& ctx) {
  ZoneScopedN("Seal frame");
  const auto encoderDescriptor = wgpu::CommandEncoderDescriptor{
      .label = "Redraw encoder",
  };
  ctx.encoder = g_device.CreateCommandEncoder(&encoderDescriptor);
  // Probe-sized CPU-consumed copies read back asynchronously. Their downscale blits push uniforms,
  // so prepare them while the producer's staging buffers are still mapped.
  gfx::efb_ram::seal_async_downloads();
  gfx::end_frame(ctx.encoder);
  gfx::g_stats.presentedFrameCount = 0;
  gfx::g_stats.interpolatedFrameCount = 0;
  // Latched before the producer's next gfx::begin_frame() calls
  // gx::begin_frame_interpolation(), which resets both of these.
  const bool drainRequested = g_presentDrainRequested.exchange(false, std::memory_order_acq_rel);
  ctx.interpolatedFrameCount = gx::interpolated_frame_count();
  ctx.interpolationActive = ctx.interpolatedFrameCount != 0;
  ctx.drainOriginalJobCount = ctx.interpolatedFrameCount + 1;
  ctx.drainSlot = present_drain_enabled() && drainRequested && ctx.interpolationActive;
  if (ctx.drainSlot) {
    // Producer-side drain: render only the native frame on this vsync so the schedule reclaims
    // one display refresh without burst-presenting.
    g_diagDrainProducer.fetch_add(1, std::memory_order_relaxed);
    ctx.interpolatedFrameCount = 0;
    ctx.replayInterpolatedFrames = false;
    ctx.lite = false;
  } else {
    ctx.replayInterpolatedFrames = ctx.interpolationActive && gx::frame_interpolation_replay_safe();
    // 60 FPS Lite runs on the interpolation's bookkeeping (one in-between slot with half-way
    // uniforms per draw) but builds that slot from the warped picture plus a redraw of the draws that
    // moved by themselves, instead of replaying every draw. A frame without a replayable slot (late,
    // or split by a CPU readback) goes out alone, the interpolation's own back-off.
    ctx.lite = gfx::frame_gen_lite::enabled() && !gfx::frame_gen_lite::held() && ctx.interpolatedFrameCount == 1 &&
               ctx.replayInterpolatedFrames;
    if (ctx.lite) {
      ctx.replayInterpolatedFrames = false;
    }
  }
  ctx.skipDraw = decide_frameskip(take_frame_copy_novelty(), ctx.interpolationActive);
  ctx.scheduleBaseNanos = g_presentScheduleBaseNanos.load(std::memory_order_acquire);
  ctx.scheduleIntervalNanos = g_presentScheduleIntervalNanos.load(std::memory_order_acquire);
  const auto windowSize = window::get_window_size();
  ctx.snapshotWidth = (std::max)(windowSize.native_fb_width, 1u);
  ctx.snapshotHeight = (std::max)(windowSize.native_fb_height, 1u);
  ctx.logicalFrame = gfx::current_frame();
  if (const int64_t ns = g_inputSampleNanos.load(std::memory_order_acquire); ns != 0) {
    ctx.inputSampleAt = PresentClock::time_point{std::chrono::nanoseconds{ns}};
  }
  ctx.metalfxEnabled = g_metalfxRequested.load();
  // Latched before webgpu::clear_present_source_override() in the producer's
  // next gfx::begin_frame().
  ctx.presentSource = webgpu::current_present_source();
  // ImGui draw lists are built once per frame and replayed by each slot's ImGui pass, which is why
  // the next ImGui frame cannot start until the encode phase is done.
  imgui::render_frame_data();
  // Drop the sealed frame's lazy RAM-readback requests while the producer is still excluded; it
  // starts registering the next frame's as soon as SEALED is published.
  gfx::efb_ram::cancel();
  // Detach the recorded passes. From here the producer's list is empty and the
  // encode phase reads only worker-private state.
  gfx::seal_frame(sealedFrame);
  gfx::expire_bind_group_cache();
}

// Phase 2: encode every presentation slot. Reads only `ctx` and the sealed passes, so it runs
// without the renderer GPU mutex while the producer records the next frame.
std::vector<PresentationJob> encode_sealed_frame(gfx::SealedFrame& sealedFrame, SealedFrameContext& ctx) {
  ZoneScopedN("Encode sealed frame");
  auto encoder = std::move(ctx.encoder);
  if (ctx.skipDraw) {
    g_diagSkipDraw.fetch_add(1, std::memory_order_relaxed);
    // Frameskip: the staging copies already in the encoder and the cached texture bakes still go to
    // the GPU; the passes and the presentation do not, so the screen keeps the last picture.
    gfx::render_texture_bakes(sealedFrame, encoder);
    gfx::efb_ram::encode_async_downloads(encoder);
    const wgpu::CommandBufferDescriptor skipDescriptor{
        .label = "Skipped frame command buffer",
    };
    const auto buffer = encoder.Finish(&skipDescriptor);
    {
      std::lock_guard submitLock(g_queueSubmitMutex);
      g_queue.Submit(1, &buffer);
    }
    gfx::after_submit();
    gfx::g_stats.presentedFrameCount = 0;
    gfx::g_stats.interpolatedFrameCount = 0;
    return {};
  }
  const auto encoderDescriptor = wgpu::CommandEncoderDescriptor{
      .label = "Redraw encoder",
  };
  // Absolute slot deadlines: slot k of jobCount presents at base + k * interval / jobCount. With
  // interpolation off, pace to the boundary that just passed plus 6.5 ms; late frames free-run.
  constexpr uint64_t kNativePresentOffsetNanos = 6'500'000;
  const uint32_t presentationJobCount = ctx.interpolatedFrameCount + 1;
  const auto slotPresentDeadline = [&](uint32_t slot) -> PresentClock::time_point {
    if (ctx.scheduleBaseNanos == 0 || ctx.scheduleIntervalNanos == 0) {
      return {};
    }
    if (!ctx.interpolationActive) {
      return PresentClock::time_point{std::chrono::nanoseconds{
          ctx.scheduleBaseNanos - ctx.scheduleIntervalNanos + kNativePresentOffsetNanos}};
    }
    const uint64_t offsetNanos =
        (ctx.scheduleIntervalNanos * static_cast<uint64_t>(slot)) / presentationJobCount;
    return PresentClock::time_point{std::chrono::nanoseconds{ctx.scheduleBaseNanos + offsetNanos}};
  };
  std::vector<PresentationJob> presentationJobs;
  presentationJobs.reserve(presentationJobCount);

  // Each slot is submitted as soon as it is encoded, so the GPU starts slot 0 while slot 1 is still
  // recording. Queue order preserves the ordering the single batched buffer gave.
  const wgpu::CommandBufferDescriptor cmdBufDescriptor{
      .label = "Presentation slot command buffer",
  };
  const auto submitEncodedSlot = [&](wgpu::CommandEncoder& target, bool releaseMetalFXOutput = true) {
    const auto buffer = target.Finish(&cmdBufDescriptor);
    std::lock_guard submitLock(g_queueSubmitMutex);
    g_queue.Submit(1, &buffer);
    if (releaseMetalFXOutput && g_metalfxPendingOutput) {
      if (!g_metalfxPendingOutput->end_output()) metalfx_failed(g_metalfxPendingOutput->error());
      g_metalfxPendingOutput = nullptr;
    }
  };

  // AURORA_CAPTURE_SLOT=1 (research): a requested frame capture takes the first in-between picture
  // instead of the game's own, to check what interpolation drew.
  static const int s_captureSlot = [] {
    const char* v = std::getenv("AURORA_CAPTURE_SLOT");
    return v != nullptr ? v[0] - '0' : 0;
  }();
  std::optional<PendingFrameCapture> pendingFrameCapture;
  std::optional<PendingFrameCapture> extraFrameCapture;
  if (ctx.replayInterpolatedFrames) {
    for (uint32_t interpolatedFrame = 0; interpolatedFrame < ctx.interpolatedFrameCount;
         ++interpolatedFrame) {
      gfx::render(sealedFrame, encoder, static_cast<int32_t>(interpolatedFrame), false);
      if (s_captureSlot != 0 && interpolatedFrame == 0) {
        if (s_captureSlot == 3) {
          if (auto slotCap = encode_frame_capture(encoder, ctx.presentSource); slotCap.has_value()) {
            const std::string basePath = slotCap->path;
            slotCap->path = basePath + ".slot.bmp";
            extraFrameCapture = std::move(slotCap);
            // Re-arm for the native frame in this exact same group so both real + inserted save.
            aurora_request_frame_capture(0, basePath.c_str());
          }
        } else {
          pendingFrameCapture = encode_frame_capture(encoder, ctx.presentSource);
        }
      }
      auto image =
          acquire_presentation_image(interpolatedFrame, ctx.snapshotWidth, ctx.snapshotHeight);
      encode_presentation_snapshot(encoder, ctx.presentSource, *image, true, ctx.metalfxEnabled);
      presentationJobs.push_back({
          .image = std::move(image),
          .logicalFrame = ctx.logicalFrame,
          .presentAt = slotPresentDeadline(interpolatedFrame),
          .interpolated = true,
      });
      submitEncodedSlot(encoder);
      encoder = g_device.CreateCommandEncoder(&encoderDescriptor);
    }
  }

  if (ctx.lite) {
    // 60 FPS Lite: the frame's own picture first (keeping its 3D), then the in-between picture made
    // from it, which rewrites the EFB and the present source, so the own one is copied out before.
    gfx::render_capturing_scene(sealedFrame, encoder);
    gfx::efb_ram::encode_async_downloads(encoder);
    auto ownImage = acquire_presentation_image(1, ctx.snapshotWidth, ctx.snapshotHeight);
    encode_presentation_snapshot(encoder, ctx.presentSource, *ownImage, true, ctx.metalfxEnabled);
    // AURORA_CAPTURE_SLOT=1 captures the in-between picture, =2 alternates own / in-between.
    static bool s_liteCaptureAlt = false;
    const bool captureSlot = s_captureSlot == 1 || (s_captureSlot == 2 && s_liteCaptureAlt);
    if (!captureSlot) pendingFrameCapture = encode_frame_capture(encoder, ctx.presentSource);
    auto slotImage = acquire_presentation_image(0, ctx.snapshotWidth, ctx.snapshotHeight);
    lite_gpu_mark(encoder, false);
    const bool warped = gfx::render_lite_slot(sealedFrame, encoder);
    gfx::release_frame(sealedFrame);
    if (captureSlot) pendingFrameCapture = encode_frame_capture(encoder, ctx.presentSource);
    // =3: both, the in-between picture beside the own one as "<path>.slot.bmp".
    if (s_captureSlot == 3 && pendingFrameCapture) {
      extraFrameCapture = encode_texture_capture(encoder, ctx.presentSource, gfx::current_frame(),
                                                 pendingFrameCapture->path + ".slot.bmp");
    }
    if (pendingFrameCapture) {
      Log.info("Lite capture: {} picture (warped {})", captureSlot ? "in-between" : "own", warped);
      s_liteCaptureAlt = !s_liteCaptureAlt;
    }
    encode_presentation_snapshot(encoder, ctx.presentSource, *slotImage, true, ctx.metalfxEnabled);
    lite_gpu_mark(encoder, true);
    presentationJobs.push_back({
        .image = std::move(slotImage),
        .logicalFrame = ctx.logicalFrame,
        .presentAt = slotPresentDeadline(0),
        .interpolated = true,
        .duplicated = !warped,
    });
    presentationJobs.push_back({
        .image = std::move(ownImage),
        .logicalFrame = ctx.logicalFrame,
        .presentAt = slotPresentDeadline(1),
        .interpolated = false,
    });
    submitEncodedSlot(encoder);
  } else {
  // A demanded CPU-visible EFB readback submits a prefix of the frame, so replaying the resumed
  // stream would mutate an already-rendered EFB. Render once, then duplicate into the slots.
  gfx::render(sealedFrame, encoder, -1, true);
  // The copy targets now hold this frame's resolves, so queue their readbacks on the same encoder;
  // completion is harvested in gfx::after_submit, never waited on here.
  gfx::efb_ram::encode_async_downloads(encoder);
  wgpu::BindGroup duplicatedMetalFXOutput;
  if (!ctx.replayInterpolatedFrames) {
    for (uint32_t interpolatedFrame = 0; interpolatedFrame < ctx.interpolatedFrameCount;
         ++interpolatedFrame) {
      auto image =
          acquire_presentation_image(interpolatedFrame, ctx.snapshotWidth, ctx.snapshotHeight);
      const auto newMetalFXOutput = encode_presentation_snapshot(
          encoder, ctx.presentSource, *image, true, ctx.metalfxEnabled,
          duplicatedMetalFXOutput ? &duplicatedMetalFXOutput : nullptr);
      if (!duplicatedMetalFXOutput && newMetalFXOutput) {
        duplicatedMetalFXOutput = newMetalFXOutput;
      }
      presentationJobs.push_back({
          .image = std::move(image),
          .logicalFrame = ctx.logicalFrame,
          .presentAt = slotPresentDeadline(interpolatedFrame),
          .interpolated = true,
          .duplicated = true,
      });
      submitEncodedSlot(encoder, false);
      encoder = g_device.CreateCommandEncoder(&encoderDescriptor);
    }
  }
  auto finalImage =
      acquire_presentation_image(ctx.interpolatedFrameCount, ctx.snapshotWidth, ctx.snapshotHeight);
  encode_presentation_snapshot(encoder, ctx.presentSource, *finalImage, true, ctx.metalfxEnabled,
                               duplicatedMetalFXOutput ? &duplicatedMetalFXOutput : nullptr);
  if (!pendingFrameCapture) {
    pendingFrameCapture = encode_frame_capture(encoder, ctx.presentSource);
  }
  presentationJobs.push_back({
      .image = std::move(finalImage),
      .logicalFrame = ctx.logicalFrame,
      .presentAt = slotPresentDeadline(ctx.interpolatedFrameCount),
      .interpolated = false,
  });
  submitEncodedSlot(encoder);
  }

  // A group that finished encoding past its anchor slides forward without burst-presenting.
  // With RE4_PRESENT_DRAIN=1 (default), track the previous group's end (next free vsync), slide in
  // single-slot steps, and drop one in-between slot on a slid group so the queue drains back to
  // normal depth within 1-2 frames instead of latching +period behind.
  static PresentClock::time_point s_lastGroupAnchor{};
  static PresentClock::time_point s_lastGroupEnd{};
  if (ctx.interpolationActive && ctx.scheduleIntervalNanos != 0 && !presentationJobs.empty() &&
      presentationJobs.front().presentAt != PresentClock::time_point{}) {
    const uint32_t nominalJobCount = ctx.drainSlot ? ctx.drainOriginalJobCount : presentationJobCount;
    const uint64_t spacingNanos = ctx.scheduleIntervalNanos / nominalJobCount;
    const std::chrono::nanoseconds spacing{static_cast<int64_t>(spacingNanos)};
    const std::chrono::nanoseconds interval{static_cast<int64_t>(ctx.scheduleIntervalNanos)};
    const auto rawAnchor = presentationJobs.front().presentAt;
    auto anchor = rawAnchor;
    const auto now = PresentClock::now();
    // RE4_PRESENT_DRAIN_SLIDE=0 disables draining a latched +1 slot slide when encoding has
    // already caught up (now <= rawAnchor) and disables adaptive presentLead pacing.
    static const bool s_drainSlide = [] {
      const char* v = std::getenv("RE4_PRESENT_DRAIN_SLIDE");
      return v == nullptr || v[0] != '0';
    }();
    if (present_drain_enabled()) {
      static uint32_t s_caughtUpSlidStreak = 0;
      const bool encodeCaughtUp = now <= rawAnchor;
      if (now > anchor) {
        const auto behind = std::chrono::duration_cast<std::chrono::nanoseconds>(now - anchor);
        const uint64_t steps = static_cast<uint64_t>(behind.count()) / spacingNanos + 1u;
        anchor += std::chrono::nanoseconds{static_cast<int64_t>(steps * spacingNanos)};
      }
      if (s_lastGroupEnd != PresentClock::time_point{} && anchor + spacing / 2 < s_lastGroupEnd) {
        anchor = s_lastGroupEnd;
      }
      const auto shift = std::chrono::duration_cast<std::chrono::nanoseconds>(anchor - rawAnchor);
      if (shift.count() > 0 && encodeCaughtUp) {
        ++s_caughtUpSlidStreak;
      } else {
        s_caughtUpSlidStreak = 0;
      }
      // A group one slot late because the GPU genuinely overran (now > rawAnchor, e.g. Adreno 618)
      // keeps both pictures so it does not collapse to 30 fps. When encoding is caught up
      // (now <= rawAnchor) for 2 consecutive frames yet s_lastGroupEnd keeps every group latched
      // +1 slot (+16.7 ms input lag) behind from an earlier load spike, drop one in-between slot
      // once to reclaim the grid and drop input age back to normal.
      const bool drainLatchedSlide = s_drainSlide && encodeCaughtUp && s_caughtUpSlidStreak >= 2u;
      if ((shift > spacing + spacing / 2 || drainLatchedSlide) && presentationJobs.size() > 1) {
        // Drop one in-between slot so this group takes one fewer vsync and drains the lead.
        g_diagDrainEncode.fetch_add(1, std::memory_order_relaxed);
        s_caughtUpSlidStreak = 0;
        presentationJobs.erase(presentationJobs.begin());
        for (size_t i = 0; i < presentationJobs.size(); ++i) {
          presentationJobs[i].presentAt = anchor + spacing * static_cast<int64_t>(i);
        }
      } else if (shift.count() > 0) {
        for (auto& job : presentationJobs) {
          job.presentAt += shift;
        }
      }
      if (shift.count() > 0) {
        const uint32_t slidPeriods = static_cast<uint32_t>(
            (static_cast<uint64_t>(shift.count()) + spacingNanos - 1u) / spacingNanos);
        for (auto& job : presentationJobs) {
          job.slidPeriods = slidPeriods;
          job.slidShift = shift;
        }
      }
      s_lastGroupEnd = anchor + spacing * static_cast<int64_t>(presentationJobs.size());
      s_lastGroupAnchor = anchor;
    } else {
      if (now > anchor) {
        const auto behind = std::chrono::duration_cast<std::chrono::nanoseconds>(now - anchor);
        const uint64_t periods =
            static_cast<uint64_t>(behind.count()) / ctx.scheduleIntervalNanos + 1u;
        anchor += std::chrono::nanoseconds{static_cast<int64_t>(periods * ctx.scheduleIntervalNanos)};
      }
      if (s_lastGroupAnchor != PresentClock::time_point{} && anchor <= s_lastGroupAnchor) {
        anchor = s_lastGroupAnchor + interval;
      }
      const auto shift =
          std::chrono::duration_cast<std::chrono::nanoseconds>(anchor - rawAnchor);
      if (shift.count() > 0) {
        const uint32_t slidPeriods = static_cast<uint32_t>(
            (static_cast<uint64_t>(shift.count()) + ctx.scheduleIntervalNanos - 1u) /
            ctx.scheduleIntervalNanos);
        for (auto& job : presentationJobs) {
          job.presentAt += shift;
          job.slidPeriods = slidPeriods;
          job.slidShift = shift;
        }
      }
      s_lastGroupAnchor = anchor;
      s_lastGroupEnd = anchor + interval;
    }
    // Each slot presents at the same point of its retrace as a native frame (retrace + 6.5 ms), not on
    // the retrace itself. AURORA_INTERP_PRESENT_LEAD=0 keeps the old timing (A/B).
    static const bool s_presentLead = [] {
      const char* v = std::getenv("AURORA_INTERP_PRESENT_LEAD");
      const bool on = v == nullptr || v[0] != '0';
      Log.info("interpolation present lead: {}", on ? "on (slot at retrace + 6.5 ms)" : "off");
      return on;
    }();
    if (s_presentLead) {
      const uint64_t offset = (std::min)(kNativePresentOffsetNanos, spacingNanos / 2);
      const int64_t nominalLeadNs = static_cast<int64_t>(spacingNanos - offset);
      int64_t leadNs = nominalLeadNs;
      if (s_drainSlide) {
        // Keep Slot 0's effective deadline (anchor - lead) at or after encode completion (now)
        // so heavy scenes where encoding finishes past retrace + 6.5 ms do not present Slot 0
        // late and Native on time (12 ms / 21 ms alternating judder). Smooth recovery avoids
        // frame-to-frame deadline wiggle while keeping input latency minimal.
        static int64_t s_adaptiveLeadNs = -1;
        if (s_adaptiveLeadNs < 0 || s_adaptiveLeadNs > nominalLeadNs) {
          s_adaptiveLeadNs = nominalLeadNs;
        }
        const int64_t roomNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(anchor - now).count();
        const int64_t feasibleLeadNs = std::clamp<int64_t>(roomNs - 1'000'000, 0, nominalLeadNs);
        if (feasibleLeadNs < s_adaptiveLeadNs) {
          s_adaptiveLeadNs = feasibleLeadNs;
        } else {
          s_adaptiveLeadNs = (std::min)(nominalLeadNs, s_adaptiveLeadNs + 250'000);
        }
        leadNs = s_adaptiveLeadNs;
      }
      const std::chrono::nanoseconds lead{leadNs};
      for (auto& job : presentationJobs) {
        job.presentLead = lead;
      }
    }
  } else {
    // No schedule (interpolation off, boot/black presents): the grid is gone,
    // so the cursor must not constrain the next scheduled group.
    s_lastGroupAnchor = {};
    s_lastGroupEnd = {};
  }
  for (auto& job : presentationJobs) {
    job.inputSampleAt = ctx.inputSampleAt;
  }

  if (pendingFrameCapture.has_value()) {
    complete_frame_capture(*pendingFrameCapture);
  }
  if (extraFrameCapture.has_value()) {
    complete_frame_capture(*extraFrameCapture);
  }
  gfx::after_submit();
  gfx::g_stats.presentedFrameCount = static_cast<uint32_t>(presentationJobs.size());
  gfx::g_stats.interpolatedFrameCount = ctx.interpolatedFrameCount;
  return presentationJobs;
}

// Phase 3: hand the encoded group to whoever owns presentation.
void publish_presentations(std::vector<PresentationJob>&& presentationJobs, bool interpolationActive) {
#if defined(__APPLE__)
  (void)interpolationActive;
  // Presenting reaches SDL/AppKit, whose window operations must stay on the
  // main thread. Interpolation normally starts the presenter worker, so keep
  // its jobs synchronous on Apple platforms.
  for (const auto& job : presentationJobs) {
    present_presentation_job(job);
  }
#else
  // Keep presentation on the presenter whenever the async frame worker runs, even with
  // interpolation off, so every mode shares one surface/resize path. RenderDoc keeps the sync path.
  // OpenGL ES: always here, on this thread (frame_worker_requested, frame_generation_blocked_on_gl).
  const bool glBackend = webgpu::g_backendType == wgpu::BackendType::OpenGLES ||
                         webgpu::g_backendType == wgpu::BackendType::OpenGL;
  if (!glBackend && (frame_worker_requested() || interpolationActive ||
                     g_presenterStarted.load(std::memory_order_acquire))) {
    enqueue_presentations(std::move(presentationJobs));
  } else {
    for (const auto& job : presentationJobs) {
      present_presentation_job(job);
    }
  }
#endif
}

void record_frame_telemetry() {
  TracyPlotConfig("aurora: lastVertSize", tracy::PlotFormatType::Memory, false, true, 0);
  TracyPlotConfig("aurora: lastUniformSize", tracy::PlotFormatType::Memory, false, true, 0);
  TracyPlotConfig("aurora: lastIndexSize", tracy::PlotFormatType::Memory, false, true, 0);
  TracyPlotConfig("aurora: lastStorageSize", tracy::PlotFormatType::Memory, false, true, 0);
  TracyPlotConfig("aurora: lastTextureUploadSize", tracy::PlotFormatType::Memory, false, true, 0);

  TracyPlot("aurora: queuedPipelines", static_cast<int64_t>(gfx::g_stats.queuedPipelines));
  TracyPlot("aurora: createdPipelines", static_cast<int64_t>(gfx::g_stats.createdPipelines));
  TracyPlot("aurora: drawCallCount", static_cast<int64_t>(gfx::g_stats.drawCallCount));
  TracyPlot("aurora: mergedDrawCallCount", static_cast<int64_t>(gfx::g_stats.mergedDrawCallCount));
  TracyPlot("aurora: lastVertSize", static_cast<int64_t>(gfx::g_stats.lastVertSize));
  TracyPlot("aurora: lastUniformSize", static_cast<int64_t>(gfx::g_stats.lastUniformSize));
  TracyPlot("aurora: lastIndexSize", static_cast<int64_t>(gfx::g_stats.lastIndexSize));
  TracyPlot("aurora: lastStorageSize", static_cast<int64_t>(gfx::g_stats.lastStorageSize));
  TracyPlot("aurora: lastTextureUploadSize", static_cast<int64_t>(gfx::g_stats.lastTextureUploadSize));
  TracyPlot("aurora: frameIndex", static_cast<int64_t>(gfx::current_frame()));
#if defined(TRACY_ENABLE) && defined(_WIN32)
  const auto fileTimeValue = [](const FILETIME& value) noexcept {
    ULARGE_INTEGER result{};
    result.LowPart = value.dwLowDateTime;
    result.HighPart = value.dwHighDateTime;
    return result.QuadPart;
  };
  FILETIME creation{}, exit{}, processKernel{}, processUser{}, threadKernel{}, threadUser{};
  const bool processTimesAvailable =
      GetProcessTimes(GetCurrentProcess(), &creation, &exit, &processKernel, &processUser) != FALSE;
  const bool threadTimesAvailable =
      GetThreadTimes(GetCurrentThread(), &creation, &exit, &threadKernel, &threadUser) != FALSE;
  const uint64_t processCpu100ns =
      processTimesAvailable ? fileTimeValue(processKernel) + fileTimeValue(processUser) : 0;
  const uint64_t threadCpu100ns =
      threadTimesAvailable ? fileTimeValue(threadKernel) + fileTimeValue(threadUser) : 0;
  static uint64_t previousProcessCpu100ns = processCpu100ns;
  static uint64_t previousThreadCpu100ns = threadCpu100ns;
  TracyPlot("aurora: processCpuUsPerFrame",
            static_cast<int64_t>((processCpu100ns - previousProcessCpu100ns) / 10));
  TracyPlot("aurora: mainThreadCpuUsPerFrame",
            static_cast<int64_t>((threadCpu100ns - previousThreadCpu100ns) / 10));
  previousProcessCpu100ns = processCpu100ns;
  previousThreadCpu100ns = threadCpu100ns;
#endif
  FrameMarkNamed("Aurora frame");
}

// One complete frame-worker cycle. The scene encode only leaves the renderer mutex when
// interpolation actually inserts slots; otherwise both phases publish together.
bool run_frame_worker_cycle(gfx::SealedFrame& sealedFrame) noexcept {
  ZoneScopedN("Frame worker cycle");
  webgpu::fail_if_device_lost();
  SealedFrameContext ctx;
  std::vector<PresentationJob> presentationJobs;
  bool overlapEncode = false;
  // Stage times of a cycle, logged when it runs long (the producer waits on it in GXDrawDone).
  using WorkerClock = std::chrono::steady_clock;
  const auto cycleStart = WorkerClock::now();
  WorkerClock::time_point locked{}, sealed{}, encoded{};
  {
    g_workerStep.store(kWorkerGpuLock, std::memory_order_relaxed);
    std::lock_guard gpuLock(g_rendererGpuMutex);
    locked = WorkerClock::now();
    g_workerStep.store(kWorkerSeal, std::memory_order_relaxed);
    seal_frame_locked(sealedFrame, ctx);
    sealed = WorkerClock::now();
    g_workerStep.store(kWorkerEncode, std::memory_order_relaxed);
    // Overlap the encode with the producer's next frame without interpolation too. Encoding
    // and submitting in the SEALED phase made the producer's first drain of every frame (EGG's
    // GXDrawDone) wait out the whole encode: a quarter of the game thread's time on a Pixel 3 XL.
    // Android only: desktop GPUs encode well inside a frame, and there the serial order (0.1.1's)
    // stays, since players felt 0.2.x's presentation as stutterier. RE4_SERIAL_ENCODE=1 or
    // RE4_OVERLAP_ENCODE=1 picks one either way.
#ifdef __ANDROID__
    static const bool serialEncode = std::getenv("RE4_SERIAL_ENCODE") != nullptr;
#else
    static const bool serialEncode = std::getenv("RE4_OVERLAP_ENCODE") == nullptr;
#endif
    overlapEncode = ctx.interpolationActive || !serialEncode;
    if (!overlapEncode) {
      presentationJobs = encode_sealed_frame(sealedFrame, ctx);
    }
    encoded = WorkerClock::now();
  }
  if (!overlapEncode) {
    g_workerStep.store(kWorkerPublish, std::memory_order_relaxed);
    publish_presentations(std::move(presentationJobs), ctx.interpolationActive);
  }
  const auto published = WorkerClock::now();

  {
    g_workerStep.store(kWorkerWaitPrepare, std::memory_order_relaxed);
    std::unique_lock lock(g_frameWorker.mutex);
    g_frameWorker.cv.wait(lock, [] { return g_frameWorker.stop || g_frameWorker.prepareAllowed; });
    if (g_frameWorker.stop) {
      return false;
    }
    g_frameWorker.prepareAllowed = false;
  }

  // Preparing the next frame belongs to the SEALED phase: without a fresh pass 0 and mapped
  // staging buffers the producer's drain has nowhere to put its commands.
  bool imguiNewFrameOwed = false;
  const auto prepareStart = WorkerClock::now();
  g_workerStep.store(kWorkerPrepare, std::memory_order_relaxed);
  const bool prepared = begin_frame_impl(
      false, overlapEncode ? ImGuiFramePolicy::Deferred : ImGuiFramePolicy::Immediate,
      &imguiNewFrameOwed);
  const auto prepareEnd = WorkerClock::now();
  const auto msOf = [](WorkerClock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
  const double sealPrepareBusy = msOf(published - cycleStart) + msOf(prepareEnd - prepareStart);
  g_workerBusyNanos.fetch_add(static_cast<uint64_t>(sealPrepareBusy * 1e6), std::memory_order_relaxed);
  g_workerPrepareNanos.fetch_add(
      std::chrono::duration_cast<std::chrono::nanoseconds>(prepareEnd - prepareStart).count(),
      std::memory_order_relaxed);

  {
    std::lock_guard lock(g_frameWorker.mutex);
    g_frameWorker.framePrepared = prepared;
    g_frameWorker.sealed.store(true, std::memory_order_release);
    if (!overlapEncode) {
      g_frameWorker.ready.store(true, std::memory_order_release);
    }
  }
  g_frameWorker.cv.notify_all();

  double overlapMs = 0.0;
  if (overlapEncode) {
    // Mutex-free: the producer drains and records the next frame in parallel, taking the renderer
    // mutex per drain, and this phase never takes it.
    const auto overlapStart = WorkerClock::now();
    g_workerStep.store(kWorkerOverlap, std::memory_order_relaxed);
    presentationJobs = encode_sealed_frame(sealedFrame, ctx);
    publish_presentations(std::move(presentationJobs), ctx.interpolationActive);
    if (imguiNewFrameOwed) {
      // Safe only now: every slot has replayed this frame's ImGui draw lists.
      // imgui::new_frame locks g_rendererGpuMutex internally only when building font textures.
      imgui::new_frame(window::get_window_size());
    }
    const auto overlapDur = WorkerClock::now() - overlapStart;
    overlapMs = msOf(overlapDur);
    g_workerBusyNanos.fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(overlapDur).count(),
        std::memory_order_relaxed);
    {
      std::lock_guard lock(g_frameWorker.mutex);
      g_frameWorker.ready.store(true, std::memory_order_release);
    }
    g_frameWorker.cv.notify_all();
  }

  {
    const auto cycleEnd = WorkerClock::now();
    const double busy = sealPrepareBusy + overlapMs;
    static WorkerClock::time_point s_window{};
    static int s_logged = 0;
    if (cycleEnd - s_window > std::chrono::minutes(1)) {
      s_window = cycleEnd;
      s_logged = 0;
    }
    if (busy >= 16.7 && s_logged++ < 30) {
      Log.info("Slow render frame: {:.1f} ms (lock {:.1f}, seal {:.1f}, encode {:.1f}, publish {:.1f}, prepare next {:.1f}, overlap {:.1f}; "
               "{} pipelines queued)",
               busy, msOf(locked - cycleStart), msOf(sealed - locked), msOf(encoded - sealed), msOf(published - encoded),
               msOf(prepareEnd - prepareStart), overlapMs, gfx::g_stats.queuedPipelines);
    }
  }

  g_workerCycles.fetch_add(1, std::memory_order_relaxed);
  record_frame_telemetry();
  return true;
}
#endif

// Synchronous frame submission: seal, encode and present inline on the calling thread. Used when
// the frame worker is disabled (RenderDoc captures) and on the boot path.
void end_frame_impl(bool pumpEvents, bool drainFifo) {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  webgpu::fail_if_device_lost();
  if (pumpEvents) {
    window::pump_events();
  }
  gfx::SealedFrame sealedFrame;
  SealedFrameContext ctx;
  std::vector<PresentationJob> presentationJobs;
  if (drainFifo) gx::fifo::drain();
  {
    std::lock_guard gpuLock(g_rendererGpuMutex);
    seal_frame_locked(sealedFrame, ctx);
    presentationJobs = encode_sealed_frame(sealedFrame, ctx);
  }
  publish_presentations(std::move(presentationJobs), ctx.interpolationActive);
  record_frame_telemetry();
#else
  (void)pumpEvents;
  (void)drainFifo;
#endif
}

bool begin_frame(bool pumpEvents = true) noexcept {
#ifdef AURORA_ENABLE_GX
  // The asynchronous fast path below can return a logically prepared frame
  // without entering begin_frame_impl(), so loss must be checked before it.
  webgpu::fail_if_device_lost();
#endif
  if (!frame_worker_requested()) {
    return begin_frame_impl(true);
  }

  ensure_frame_worker_started();
  // SDL needs event pumping on the window-owning producer thread, and the worker passes
  // pumpEvents=false, so keep it here even when the fast path returns early. With the GX thread the
  // producer pumps before posting the rest here.
  if (pumpEvents) {
    window::pump_events();
  }
  bool waitForSurfacePreparation = false;
#ifdef AURORA_ENABLE_GX
  // A surface mutation can legitimately fail preparation, and optimistic success would let GX/ImGui
  // record into a frame that was never begun, so join this path and return its real result.
  // Sync dynamic-res render-target resize before GX records the next frame (RE4_DYNRES_SYNC_RESIZE=0 disables).
  static const bool s_syncDynresResize = [] {
    const char* v = std::getenv("RE4_DYNRES_SYNC_RESIZE");
    return v == nullptr || v[0] != '0';
  }();
  waitForSurfacePreparation =
      !window::is_presentable() || !g_surface || surface_generation_changed() ||
      window::native_resize_pending() || (s_syncDynresResize && window::frame_buffer_resize_pending()) ||
      window::is_paused() ||
      !window::native_window_size_matches(
          webgpu::g_graphicsConfig.surfaceConfiguration.width,
          webgpu::g_graphicsConfig.surfaceConfiguration.height);
#endif
  bool workerPreparationPending = false;
  {
    std::lock_guard lock(g_frameWorker.mutex);
    // The runtime begins right after an asynchronous end, so treat the worker's pending begin as an
    // active frame unless a resize needs the real preparation result.
    if (!g_frameWorker.ready.load(std::memory_order_acquire)) {
      g_frameWorker.prepareAllowed = true;
      g_frameWorker.cv.notify_one();
      if (!waitForSurfacePreparation) {
        return true;
      }
      workerPreparationPending = true;
    } else if (g_frameWorker.framePrepared) {
      return true;
    }
  }

  if (workerPreparationPending) {
    // DONE, not SEALED: this only runs while the window is changing and the caller is about to act on
    // the surface, so keep the resize path fully serialized.
    wait_for_frame_worker_private(FrameWorkerPhase::Done);
    std::lock_guard lock(g_frameWorker.mutex);
    return g_frameWorker.framePrepared;
  }

  {
    std::lock_guard lock(g_frameWorker.mutex);
    if (g_frameWorker.framePrepared) {
      return true;
    }
  }

  const bool prepared = begin_frame_impl(false);
  {
    std::lock_guard lock(g_frameWorker.mutex);
    g_frameWorker.framePrepared = prepared;
  }
  return prepared;
}

void end_frame() {
#ifdef AURORA_ENABLE_GX
  webgpu::fail_if_device_lost();
#endif
  if (!frame_worker_requested()) {
    end_frame_impl(true, true);
    return;
  }

  ensure_frame_worker_started();
  // DONE: this seals another frame, which means reusing the worker's encoder
  // state and its SealedFrame. The previous cycle must be completely finished.
  wait_for_frame_worker_private(FrameWorkerPhase::Done);

  // Seal all current GX work on the CPU while the renderer is known ready.
  // Later FIFO writes belong exclusively to the next frame.
  gx::fifo::drain();
  {
    std::lock_guard lock(g_frameWorker.mutex);
    g_frameWorker.framePrepared = false;
    g_frameWorker.sealed.store(false, std::memory_order_release);
    g_frameWorker.ready.store(false, std::memory_order_release);
    g_frameWorker.jobPending = true;
    g_frameWorker.prepareAllowed = false;
  }
  g_frameWorker.cv.notify_one();
}

// RE4_GX_THREAD: the frame's begin and end run on the GX thread, after the GX work queued
// before them, so the producer starts the next frame without waiting for this one to be decoded.
// The latest fenced begin/end; producer only.
uint64_t g_lastFrameFence = 0;

bool frame_ops_offloaded() noexcept {
#ifdef AURORA_ENABLE_GX
  return gx::thread::offload() && frame_worker_requested();
#else
  return false;
#endif
}

// Producer half of begin_frame() with the GX thread on. False when the surface is changing: the
// caller then syncs and begins on this thread, which reports the real preparation result.
bool begin_frame_offloaded() noexcept {
#ifdef AURORA_ENABLE_GX
  webgpu::fail_if_device_lost();
  window::pump_events();
  static const bool s_syncDynresResize = [] {
    const char* v = std::getenv("RE4_DYNRES_SYNC_RESIZE");
    return v == nullptr || v[0] != '0';
  }();
  const bool surfaceChanging =
      g_surfaceReconfigurePending.load(std::memory_order_acquire) || surface_generation_changed() ||
      webgpu::vsync_change_pending() || !window::is_presentable() || !g_surface ||
      window::native_resize_pending() || (s_syncDynresResize && window::frame_buffer_resize_pending()) ||
      window::is_paused() ||
      !window::native_window_size_matches(webgpu::g_graphicsConfig.surfaceConfiguration.width,
                                          webgpu::g_graphicsConfig.surfaceConfiguration.height);
  if (surfaceChanging) {
    return false;
  }
  g_lastFrameFence = gx::thread::post_fenced([] { begin_frame(false); }, "begin_frame");
  return true;
#else
  return false;
#endif
}
} // namespace

// GXCopyTex (dest) and create_copy_texture (nullptr): see take_frame_copy_novelty.
void note_copy_destination(const void* dest) noexcept {
  std::lock_guard lock(g_copyDestMutex);
  if (dest == nullptr) {
    g_copyDestNew = true;
    return;
  }
  if (std::find(g_copyDestsPrev.begin(), g_copyDestsPrev.end(), dest) == g_copyDestsPrev.end()) {
    g_copyDestNew = true;
  }
  if (std::find(g_copyDestsFrame.begin(), g_copyDestsFrame.end(), dest) == g_copyDestsFrame.end()) {
    g_copyDestsFrame.push_back(dest);
  }
}

void wait_for_frame_worker() noexcept { wait_for_frame_worker_private(FrameWorkerPhase::Done); }
std::chrono::nanoseconds wait_for_frame_worker_sealed() noexcept {
  if (g_frameWorker.sealed.load(std::memory_order_acquire)) {
    return std::chrono::nanoseconds::zero();
  }
  const auto started = std::chrono::steady_clock::now();
  wait_for_frame_worker_private(FrameWorkerPhase::Sealed);
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started);
}
bool wait_for_frame_worker_for(std::chrono::microseconds timeout) noexcept {
  return wait_for_frame_worker_private_for(FrameWorkerPhase::Done, timeout);
}
std::recursive_mutex& renderer_gpu_mutex() noexcept { return g_rendererGpuMutex; }
// Android surfaceDestroyed, on the Java UI thread while the ANativeWindow still exists. Dawn's OpenGL
// ES backend keeps an EGL surface on that window; released later (on the first frame after the app
// came back), eglMakeCurrent on it failed with EGL_BAD_NATIVE_WINDOW and the device was lost, so every
// return from the background closed the game (Infinix X656, PowerVR GE8320, Android 10, 2026-11-30).
// Vulkan recreates its swapchain on the next frame without trouble, so only GL. A renderer holding the
// surface for more than 500 ms keeps the old path rather than blocking the UI thread.
void release_gl_surface_for_window_loss() noexcept {
#ifdef AURORA_ENABLE_GX
  if (webgpu::g_backendType != wgpu::BackendType::OpenGLES &&
      webgpu::g_backendType != wgpu::BackendType::OpenGL) {
    return;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  std::unique_lock surfaceOwnership(g_surfaceMutex, std::defer_lock);
  std::unique_lock gpuLock(g_rendererGpuMutex, std::defer_lock);
  for (;;) {
    if (surfaceOwnership.try_lock()) {
      if (gpuLock.try_lock()) {
        break;
      }
      surfaceOwnership.unlock();
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      Log.warn("OpenGL ES: renderer busy, surface released on the next frame instead");
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  if (!g_surface) {
    return;
  }
  webgpu::release_surface();
  Log.info("OpenGL ES: surface released before the Android window went away");
#endif
}
void submit_staging_commands(const wgpu::CommandBuffer& commands) {
  std::lock_guard submitLock(g_queueSubmitMutex);
  webgpu::g_queue.Submit(1, &commands);
}
} // namespace aurora

// C API bindings
AuroraInfo aurora_initialize(int argc, char* argv[], const AuroraConfig* config) {
  return aurora::initialize(argc, argv, *config);
}
void aurora_shutdown() {
  AURORA_GX_SYNC(Other);
  aurora::gx::thread::shutdown();
  aurora::shutdown();
}
const AuroraEvent* aurora_update() { return aurora::update(); }
bool aurora_begin_frame() {
  if (aurora::frame_ops_offloaded() && aurora::begin_frame_offloaded()) {
    return true;
  }
  AURORA_GX_SYNC(BeginFrame);
  return aurora::begin_frame();
}
void aurora_end_frame() {
  if (aurora::frame_ops_offloaded()) {
    aurora::g_lastFrameFence = aurora::gx::thread::post_fenced([] { aurora::end_frame(); }, "end_frame");
    return;
  }
  AURORA_GX_SYNC(EndFrame);
  aurora::end_frame();
}
void aurora_set_frame_worker_wait_callback(AuroraFrameWorkerWaitCallback callback) {
  aurora::g_frameWorkerWaitCallback.store(callback, std::memory_order_release);
}
void aurora_wait_for_frame_worker() {
  if (aurora::frame_ops_offloaded()) {
    // ImGui callers only need the last posted begin/end to have run and the worker to be DONE; the
    // GX work queued after them can keep decoding.
    aurora::gx::thread::wait_fence(aurora::g_lastFrameFence, aurora::gx::thread::SyncReason::EndFrame);
    aurora::wait_for_frame_worker();
    return;
  }
  AURORA_GX_SYNC(Other);
  aurora::wait_for_frame_worker();
}
void aurora_get_frame_worker_totals(AuroraFrameWorkerTotals* totals) {
  totals->cycles = aurora::g_workerCycles.load(std::memory_order_relaxed);
  totals->busyNanos = aurora::g_workerBusyNanos.load(std::memory_order_relaxed);
  totals->prepareNanos = aurora::g_workerPrepareNanos.load(std::memory_order_relaxed);
  totals->producerWaitNanos = aurora::g_producerWaitNanos.load(std::memory_order_relaxed);
  totals->gpuNanos = aurora::g_gpuNanos.load(std::memory_order_relaxed);
  totals->gpuFrames = aurora::g_gpuFrames.load(std::memory_order_relaxed);
  totals->droppedPresents = aurora::g_droppedPresents.load(std::memory_order_relaxed);
}
bool aurora_wait_for_frame_worker_for(uint32_t timeoutMicros) {
  return aurora::wait_for_frame_worker_for(std::chrono::microseconds(timeoutMicros));
}
void aurora_note_input_sample() {
  aurora::g_inputSampleNanos.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()).count(),
                           std::memory_order_release);
}

void aurora_set_present_schedule(uint64_t baseNanos, uint64_t intervalNanos) {
  aurora::g_presentScheduleBaseNanos.store(baseNanos, std::memory_order_release);
  aurora::g_presentScheduleIntervalNanos.store(intervalNanos, std::memory_order_release);
#ifdef AURORA_ENABLE_GX
  aurora::gx::set_frame_interpolation_source_period(intervalNanos);
#endif
}
void aurora_set_present_drain(bool drain) {
#ifdef AURORA_ENABLE_GX
  aurora::g_presentDrainRequested.store(drain, std::memory_order_release);
#else
  (void)drain;
#endif
}
void aurora_set_frameskip(int mode) {
  const int clamped = mode < 0 ? 0 : (mode > 2 ? 2 : mode);
  if (aurora::g_frameskipMode.exchange(clamped, std::memory_order_relaxed) != clamped) {
    aurora::Log.info("Frameskip: {}", clamped == 0 ? "off" : (clamped == 1 ? "auto" : "every other frame"));
  }
}
int aurora_get_frameskip() { return aurora::g_frameskipMode.load(std::memory_order_relaxed); }
void aurora_get_picture_map(float out[10]) {
  const uint64_t src = g_dispCopySrcPacked.load(std::memory_order_relaxed);
  out[0] = static_cast<float>((src >> 48) & 0xFFFFu);
  out[1] = static_cast<float>((src >> 32) & 0xFFFFu);
  out[2] = static_cast<float>((src >> 16) & 0xFFFFu);
  out[3] = static_cast<float>(src & 0xFFFFu);
  for (int i = 0; i < 6; ++i) out[4 + i] = aurora::g_pictureViewport[i].load(std::memory_order_relaxed);
}
void aurora_report_frame_late(bool late) {
  if (late) aurora::g_frameLate.store(true, std::memory_order_relaxed);
}
// 60 FPS (Lite or full) presents its in-between pictures from the presentation worker, a second thread
// on Dawn's OpenGL ES context: eglMakeCurrent failed with EGL_BAD_ACCESS right after "Enabled bounded
// asynchronous presentation worker" and the device was lost (Infinix X656, GLES, 60 FPS Lite, 2026-11-30;
// the same error on an Adreno 512 in b2hwii). OpenGL ES keeps 60 FPS off.
static bool frame_generation_blocked_on_gl() {
#ifdef AURORA_ENABLE_GX
  if (aurora::webgpu::g_backendType != wgpu::BackendType::OpenGLES &&
      aurora::webgpu::g_backendType != wgpu::BackendType::OpenGL) {
    return false;
  }
  static std::atomic_bool s_logged{false};
  if (!s_logged.exchange(true)) {
    aurora::Log.warn("60 FPS off: OpenGL ES presents from one thread only (EGL_BAD_ACCESS)");
  }
  return true;
#else
  return false;
#endif
}
void aurora_set_frame_gen_lite(bool on) {
  aurora::gfx::frame_gen_lite::set_enabled(on && !frame_generation_blocked_on_gl());
}
void aurora_set_frame_gen_lite_held(bool held) { aurora::gfx::frame_gen_lite::set_held(held); }
void aurora_set_frame_interpolation_held(bool held) {
#ifdef AURORA_ENABLE_GX
  aurora::gx::set_frame_interpolation_held(held);
#else
  (void)held;
#endif
}
bool aurora_get_frame_gen_lite() { return aurora::gfx::frame_gen_lite::enabled(); }
bool aurora_frame_generation_active() {
  return aurora_get_frame_interpolation_fps() != 0 || aurora::gfx::frame_gen_lite::enabled();
}
void aurora_set_scene_view(const float view[12]) {
  if (aurora::gfx::frame_gen_lite::enabled()) aurora::gfx::frame_gen_lite::set_scene_view(view);
}
void aurora_get_frame_gen_lite_stats(uint64_t* warped, uint64_t* repeated, uint64_t* cuts) {
  const auto st = aurora::gfx::frame_gen_lite::stats();
  if (warped) *warped = st.warped;
  if (repeated) *repeated = st.repeated;
  if (cuts) *cuts = st.cuts;
}
uint64_t aurora_skipped_frames_total() { return aurora::g_skippedFrames.load(std::memory_order_relaxed); }

void aurora_report_producer_paced(bool paced) {
#ifdef AURORA_ENABLE_GX
  aurora::gx::report_producer_paced(paced);
  // Frameskip with 60 FPS Lite leaves out the in-between picture, not the game's own: it is the
  // heavier one (village, Adreno 618: 11-17 ms against 8-13 ms) and only shows for one retrace.
  // Auto: when the last measured frame with its in-between picture took more than 90% of the game
  // frame on the GPU, and never two frames in a row: a frame drawn without one has nothing to
  // measure, and counting the last in-between's time on top of it kept Auto skipping every one
  // (30 pictures a second). The presenter's lateness is no measure either: pictures reached it
  // 8-45 ms past their time with every in-between left out too. Always: every other frame (45
  // pictures a second). A frame the producer made late already goes out alone.
  const uint64_t lastGpu = aurora::g_lastFrameGpuNanos.load(std::memory_order_relaxed);
  const uint64_t period = aurora::g_presentScheduleIntervalNanos.load(std::memory_order_relaxed);
  const bool behind = aurora::g_lastFrameHadLite.load(std::memory_order_relaxed) && lastGpu != 0 &&
                      period != 0 && lastGpu * 10 > period * 9;
  const int mode = aurora::g_frameskipMode.load(std::memory_order_relaxed);
  static bool s_odd = false, s_skippedLast = false;
  s_odd = !s_odd;
  const bool skip = paced && aurora::gfx::frame_gen_lite::enabled() &&
                    ((mode == 1 && behind && !s_skippedLast) || (mode == 2 && s_odd));
  s_skippedLast = skip;
  if (skip) {
    aurora::gx::skip_interpolation_at_seal();
    aurora::g_skippedFrames.fetch_add(1, std::memory_order_relaxed);
  }
#else
  (void)paced;
#endif
}
void aurora_get_frame_interpolation_diagnostics(AuroraFrameInterpolationDiagnostics* diagnostics) {
  if (diagnostics != nullptr) {
    aurora::gx::get_frame_interpolation_diagnostics(*diagnostics);
  }
}

void aurora_get_present_timing(AuroraPresentTiming* timing) {
  if (timing != nullptr) {
    *timing = aurora::snapshot_present_timing();
  }
}
void aurora_set_vsync(bool enabled) { aurora::webgpu::request_vsync(enabled); }
void aurora_note_display_vsync(int64_t vsyncNanos, int64_t periodNanos) {
  if (periodNanos > 0) aurora::g_displayPeriodNs.store(periodNanos, std::memory_order_release);
  aurora::g_displayVsyncNs.store(vsyncNanos, std::memory_order_release);
}
void aurora_set_picture_hold(bool on) {
  const bool prev = aurora::picture_hold_enabled();
  aurora::g_pictureHold.store(on ? 1 : 0, std::memory_order_relaxed);
  if (prev != on) {
    aurora::Log.info("even frame pacing (picture hold): {}", on ? "on" : "off");
  }
}
bool aurora_get_picture_hold() { return aurora::picture_hold_enabled(); }
void aurora_set_present_every_refresh(bool on) {
  const bool prev = aurora::present_every_refresh_enabled();
  aurora::g_presentEveryRefresh.store(on ? 1 : 0, std::memory_order_relaxed);
  if (prev != on) {
    aurora::Log.info("present every refresh: {}", on ? "on" : "off");
    aurora::g_presenter.cv.notify_all();
  }
}
bool aurora_get_present_every_refresh() { return aurora::present_every_refresh_enabled(); }
extern "C" int AuroraFrameWorkerTid() { return aurora::g_workerTid.load(std::memory_order_relaxed); }
extern "C" int AuroraPresenterTid() { return aurora::g_presenterTid.load(std::memory_order_relaxed); }
// One line for the stall watchdog: the frame worker's and the presenter's steps and flags, and how far
// the last display vsync is from now (the presenter's picture hold waits on it). try_lock: a thread
// stuck while holding a mutex must not take the watchdog with it.
extern "C" void AuroraVulkanDebugDump(char* out, size_t size) { aurora::webgpu::vulkan_debug_dump(out, size); }

extern "C" void AuroraRenderDebugState(char* out, size_t size) {
  using namespace aurora;
  static const char* const kWorker[] = {"idle", "gpu lock", "seal", "encode", "publish",
                                        "wait for begin_frame", "prepare", "overlap encode"};
  static const char* const kPresenter[] = {"idle", "acquire", "encode", "schedule wait", "picture hold",
                                           "present"};
  const int w = g_workerStep.load(std::memory_order_relaxed);
  const int p = g_presenterStep.load(std::memory_order_relaxed);
  int jobPending = -1, prepareAllowed = -1, framePrepared = -1, presenterJobs = -1;
  if (std::unique_lock lock{g_frameWorker.mutex, std::try_to_lock}) {
    jobPending = g_frameWorker.jobPending;
    prepareAllowed = g_frameWorker.prepareAllowed;
    framePrepared = g_frameWorker.framePrepared;
  }
  if (std::unique_lock lock{g_presenter.mutex, std::try_to_lock}) {
    presenterJobs = static_cast<int>(g_presenter.jobs.size());
  }
  const int64_t now =
      std::chrono::duration_cast<std::chrono::nanoseconds>(PresentClock::now().time_since_epoch()).count();
  const int64_t vsync = g_displayVsyncNs.load(std::memory_order_relaxed);
  std::snprintf(out, size,
                "frame worker %s (sealed %d, ready %d, job %d, begin_frame %d, prepared %d), presenter %s "
                "(jobs %d), last vsync %.1f ms ago, period %.2f ms",
                w >= 0 && w < 8 ? kWorker[w] : "?", g_frameWorker.sealed.load() ? 1 : 0,
                g_frameWorker.ready.load() ? 1 : 0, jobPending, prepareAllowed, framePrepared,
                p >= 0 && p < 6 ? kPresenter[p] : "?", presenterJobs,
                vsync != 0 ? static_cast<double>(now - vsync) / 1e6 : -1.0,
                static_cast<double>(g_displayPeriodNs.load(std::memory_order_relaxed)) / 1e6);
}
bool aurora_get_vsync() { return aurora::webgpu::vsync_enabled(); }
void aurora_set_frame_interpolation_fps(uint32_t targetFps) {
#ifdef AURORA_ENABLE_GX
  aurora::gx::set_frame_interpolation_fps(targetFps != 0 && frame_generation_blocked_on_gl() ? 0 : targetFps);
#else
  (void)targetFps;
#endif
}
uint32_t aurora_get_frame_interpolation_fps() {
#ifdef AURORA_ENABLE_GX
  return aurora::gx::frame_interpolation_fps();
#else
  return 0;
#endif
}
void aurora_request_frame_capture(uint32_t frame, const char* outputPath) {
  aurora::g_captureOutputPath = outputPath != nullptr ? outputPath : "frame_capture.bmp";
  aurora::g_captureFrame.store(frame, std::memory_order_release);
}
bool aurora_flush_efb_copies_to_ram() {
  AURORA_GX_SYNC(Copy);
#ifdef AURORA_ENABLE_GX
  if (!aurora::gfx::efb_ram::has_pending()) {
    return true;
  }
  // This finalizes the frame still being recorded, on the producer thread, so join the whole cycle
  // first: the encode phase owns the previous passes, EFB targets and image pool.
  aurora::wait_for_frame_worker();
  // The renderer is about to submit a prefix of the active frame. Its resumed
  // suffix cannot safely be replayed against the same mutable EFB resources.
  aurora::gx::mark_frame_interpolation_replay_unsafe();
  aurora::gx::fifo::drain();
  if (!aurora::gfx::efb_ram::prepare_downloads()) return false;
  const wgpu::CommandEncoderDescriptor encoderDescriptor{
      .label = "GX CPU-visible EFB copy encoder",
  };
  auto encoder = aurora::webgpu::g_device.CreateCommandEncoder(&encoderDescriptor);
  aurora::gfx::end_batch(encoder);
  aurora::gfx::render(encoder);
  aurora::gfx::efb_ram::encode_downloads(encoder);
  const wgpu::CommandBufferDescriptor commandDescriptor{
      .label = "GX CPU-visible EFB copy command buffer",
  };
  const auto commandBuffer = encoder.Finish(&commandDescriptor);
  {
    std::lock_guard submitLock(aurora::g_queueSubmitMutex);
    aurora::webgpu::g_queue.Submit(1, &commandBuffer);
  }
  const bool copied = aurora::gfx::efb_ram::complete_downloads();
  aurora::gfx::after_submit();
  const bool resumed = aurora::gfx::resume_frame();
  return copied && resumed;
#else
  return true;
#endif
}
bool aurora_flush_efb_copy_to_ram(void* dest) {
  AURORA_GX_SYNC(Copy);
#ifdef AURORA_ENABLE_GX
  if (dest == nullptr || !aurora::gfx::efb_ram::has_pending(dest)) {
    return false;
  }

  // See aurora_flush_efb_copies_to_ram: this encodes the in-progress frame on
  // the producer thread, so the worker's overlapped encode has to be finished.
  aurora::wait_for_frame_worker();
  // Preserve the requested output cadence by duplicating the completed native
  // image instead of replaying this split frame.
  aurora::gx::mark_frame_interpolation_replay_unsafe();
  aurora::gx::fifo::drain();
  if (!aurora::gfx::efb_ram::prepare_downloads(dest)) return false;
  const wgpu::CommandEncoderDescriptor encoderDescriptor{
      .label = "GX demanded EFB copy encoder",
  };
  auto encoder = aurora::webgpu::g_device.CreateCommandEncoder(&encoderDescriptor);
  aurora::gfx::end_batch(encoder);
  aurora::gfx::render(encoder);
  aurora::gfx::efb_ram::encode_downloads(encoder, dest);
  const wgpu::CommandBufferDescriptor commandDescriptor{
      .label = "GX demanded EFB copy command buffer",
  };
  const auto commandBuffer = encoder.Finish(&commandDescriptor);
  {
    std::lock_guard submitLock(aurora::g_queueSubmitMutex);
    aurora::webgpu::g_queue.Submit(1, &commandBuffer);
  }
  const bool copied = aurora::gfx::efb_ram::complete_downloads();
  aurora::gfx::after_submit();
  const bool resumed = aurora::gfx::resume_frame();
  return copied && resumed;
#else
  (void)dest;
  return true;
#endif
}
AuroraBackend aurora_get_backend() { return aurora::g_config.desiredBackend; }
const AuroraBackend* aurora_get_available_backends(size_t* count) {
  if (count != nullptr) {
    *count = aurora::PreferredBackendOrder.size();
  }
  return aurora::PreferredBackendOrder.data();
}
void aurora_set_log_level(AuroraLogLevel level) { aurora::g_config.logLevel = level; }
void aurora_set_pause_on_focus_lost(bool value) { aurora::g_config.pauseOnFocusLost = value; }
void aurora_set_disable_copy_filter(bool disabled) { aurora::g_config.disableCopyFilter = disabled; }
bool aurora_get_disable_copy_filter() { return aurora::g_config.disableCopyFilter; }
void aurora_set_background_input(bool value) {
  aurora::g_config.allowJoystickBackgroundEvents = value;
  aurora::window::set_background_input(value);
}
void aurora_set_display_mode(AuroraDisplayMode mode) { aurora::window::set_display_mode(mode); }
AuroraDisplayMode aurora_get_display_mode() { return aurora::window::get_display_mode(); }
void aurora_set_metalfx_spatial(bool enabled) { aurora::g_metalfxRequested.store(enabled); }
bool aurora_get_metalfx_spatial() { return aurora::g_metalfxRequested.load(); }
namespace aurora::gx {
extern int g_textureFilterMode;  // shader_info.cpp
}
void aurora_set_texture_filter(int mode) { aurora::gx::g_textureFilterMode = std::clamp(mode, 0, 2); }
int aurora_get_texture_filter() { return aurora::gx::g_textureFilterMode; }
void aurora_set_fsr(int mode) { aurora::webgpu::fsr::set_mode(mode); }
int aurora_get_fsr() { return aurora::webgpu::fsr::mode(); }
bool aurora_is_metalfx_spatial_supported() { return aurora::g_metalfxSupported.load(); }
AuroraMetalFXStatus aurora_get_metalfx_status() { return aurora::g_metalfxStatus.load(); }
