#pragma once

// Optional GX thread (RE4_GX_THREAD=1). The producer (game) thread keeps only the __gx shadow
// registers and the FIFO write buffer; everything that decodes or consumes GX state (g_gxState, gfx
// staging, texture caches) runs on the GX thread, in submission order:
//   - FIFO bytes are handed over in chunks (drain() submits instead of decoding),
//   - void API calls that touch decoded state are posted as closures (post()),
//   - calls that return decoded state to the caller wait for the GX thread to go idle (sync()) and
//     then run on the producer; while it is idle the producer owns every GX structure.
// Off by default; with it off every function here is a no-op and offload() is false.

#include <atomic>
#include <cstdint>
#include <functional>

// Ported from SB3Utage commit 08a2bf1: inline enabled(), on_gx_thread() via tpidr_el0, sync_after().
#if defined(__aarch64__) && defined(__linux__)
#define AURORA_GX_THREAD_TP_CHECK 1
#else
#define AURORA_GX_THREAD_TP_CHECK 0
#endif

namespace aurora::gx::thread {

// Why the producer waited for the GX thread (logged as counts).
enum class SyncReason : uint8_t {
  DrawDone,
  BeginFrame,
  EndFrame,
  Query,
  Copy,
  Settings,
  Other,
  Count,
};

namespace detail {
extern std::atomic<int> g_enabledKnown;
bool enabled_slow() noexcept;
extern std::atomic<uintptr_t> g_gxThreadTp;
bool on_gx_thread_slow() noexcept;
extern std::atomic<unsigned> g_syncAfterMask;
void sync_after_slow(unsigned bit);
} // namespace detail

inline bool enabled() noexcept {
  const int known = detail::g_enabledKnown.load(std::memory_order_relaxed);
  return known >= 0 ? known != 0 : detail::enabled_slow();
}
inline bool on_gx_thread() noexcept {
#if AURORA_GX_THREAD_TP_CHECK
  if (const uintptr_t gxTp = detail::g_gxThreadTp.load(std::memory_order_relaxed); gxTp != 0) {
    return reinterpret_cast<uintptr_t>(__builtin_thread_pointer()) == gxTp;
  }
#endif
  return detail::on_gx_thread_slow();
}
// True on the producer while the GX thread is enabled: callers forward instead of running inline.
inline bool offload() noexcept { return enabled() && !on_gx_thread(); }

// Hand the producer's pending FIFO bytes to the GX thread without waiting.
void submit();
// Submit pending FIFO bytes, then run fn on the GX thread after them.
void post(std::function<void()> fn, const char* name = nullptr);
// Submit pending FIFO bytes and wait until the GX thread has run everything queued.
void sync(SyncReason reason);
// Like post(), and returns a ticket that wait_fence() can wait for without draining what is queued
// after it.
uint64_t post_fenced(std::function<void()> fn, const char* name = nullptr);
// A fence after everything written so far that rides on the next queued chunk (producer only).
uint64_t mark_lazy();
// Wait until the GX thread has finished the fenced item `ticket` (0 returns at once).
void wait_fence(uint64_t ticket, SyncReason reason);
// True once the GX thread has finished the fenced item `ticket` (0 counts as finished).
bool fence_reached(uint64_t ticket);

// Ported from SB3Utage commit 12f6601: stream state changes through FIFO instead of posted closures.
bool state_in_stream() noexcept;
void run_stream_call(uint8_t index, uint32_t arg);

// Bisecting (RE4_GX_SYNC_AFTER=mask): the producer syncs right after the call sites in `bit`
// (1 GXCallDisplayList, 2 GXEnd, 4 GXLoadTexObj, 8 every posted closure). No-op when not offloading.
enum : unsigned { kSyncAfterDisplayList = 1, kSyncAfterEnd = 2, kSyncAfterLoadTexObj = 4, kSyncAfterPost = 8 };
inline void sync_after(unsigned bit) {
  if ((detail::g_syncAfterMask.load(std::memory_order_relaxed) & bit) != 0) detail::sync_after_slow(bit);
}

struct Stats {
  uint64_t chunks = 0;
  uint64_t closures = 0;
  uint64_t bytes = 0;
  uint64_t syncs[static_cast<int>(SyncReason::Count)] = {};
  uint64_t producerWaitNanos = 0;
  uint64_t gxBusyNanos = 0;
};
// Totals since the last call (reset on read).
Stats take_stats() noexcept;

void shutdown();

} // namespace aurora::gx::thread

#define AURORA_GX_FORWARD(...)                                                                                         \
  do {                                                                                                                 \
    if (aurora::gx::thread::offload()) {                                                                               \
      aurora::gx::thread::post([=] { __VA_ARGS__; }, #__VA_ARGS__);                                                                  \
      return;                                                                                                          \
    }                                                                                                                  \
  } while (0)

#define AURORA_GX_SYNC(reason)                                                                                         \
  do {                                                                                                                 \
    if (aurora::gx::thread::offload()) aurora::gx::thread::sync(aurora::gx::thread::SyncReason::reason);              \
  } while (0)
