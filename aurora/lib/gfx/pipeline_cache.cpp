#include "pipeline_cache.hpp"

#include "clear.hpp"
#include "../gx/pipeline.hpp"
#include "../fs_helper.hpp"
#include "../sqlite_utils.hpp"
#include "../webgpu/gpu.hpp"

#include <aurora/gfx.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <limits>
#include <list>
#include <mutex>
#include <thread>
#include <vector>

#include <SDL3/SDL_iostream.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <fmt/format.h>
#include <tracy/Tracy.hpp>

namespace aurora::gfx {
static Module Log("aurora::gfx::pipeline_cache");

constexpr int PipelineCacheSchema = 1;
constexpr const char* InitialPipelineCacheName = "initial_pipeline_cache.db";
constexpr const char* SdlVfsName = "aurora_pipeline_cache_sdl_vfs";

struct CachedPipeline {
  wgpu::RenderPipeline pipeline;
  // Kept when prewarm let-go or the live pipeline cap is active so a warm/evicted pipeline
  // can be recreated from the driver's pipeline cache on the first draw that needs it.
  NewPipelineCallback create;
  std::list<PipelineRef>::iterator lruIt;
  uint32_t firstFrameUsed = UINT32_MAX;
  uint32_t room = 0;  // the room it was last recorded with (aurora_set_pipeline_room)
  bool inLru = false;
  bool warm = false;
  bool usedByDraw = false;
  bool pin = false;  // clear pipelines stay live
};

struct PipelineCacheWrite {
  ShaderType type;
  PipelineRef hash;
  uint32_t configVersion;
  ByteBuffer config;
  uint32_t firstFrameUsed = UINT32_MAX;
};

struct PendingPipeline {
  PipelineRef hash;
  uint32_t firstFrameUsed = UINT32_MAX;
  NewPipelineCallback create;
  std::optional<PipelineCacheWrite> cacheWrite;
  bool prewarmOnly = false;
  bool pin = false;
};

// Ported from Aurora 5ffb07e: only persist pipeline configs after a successful compile,
// so a bad config cannot get stuck in SQLite and crash every future startup.
static bool persist_after_compile_enabled() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("AURORA_PERSIST_AFTER_COMPILE");
    return !(env != nullptr && env[0] == '0');
  }();
  return enabled;
}

struct SdlVfsSqliteFile {
  sqlite3_file base;
  SDL_IOStream* io = nullptr;
};

static std::mutex g_pipelineMutex;
// PowerVR B-Series (aurora_no_background_pipeline_builds; SB3Utage e26e64b): hashes recorded in
// pipeline_cache.db-skip from an earlier driver crash are never built again and their draws skip.
static absl::flat_hash_set<PipelineRef> g_skippedCrashPipelines;
static bool g_hasPipelineThread = false;
static bool g_pipelineFrameActive = false;
static std::atomic_bool g_skipUnreadyGxPipelines = false;
static size_t g_pipelinesPerFrame = 0;
// Keep first-use compilation bounded. The render command stream remains ordered;
// it waits for a queued pipeline only when the corresponding draw is consumed.
constexpr size_t MaxQueuedPipelineBuilds = 256;
// First-use compilation works best as a short parallel burst. Leave two logical processors for the
// render and game threads, and cap large hosts to limit driver submissions and memory use.
constexpr size_t ReservedLogicalProcessors = 2;
constexpr size_t MaxPipelineWorkers = 22;
// Cached clear and GX pipelines are prewarmed using the full worker pool.
constexpr size_t MaxBackgroundPipelineWorkers = MaxPipelineWorkers;
// For synchronous pipeline fallback (OpenGL)
#ifdef NDEBUG
constexpr size_t BuildPipelinesPerFrame = 5;
#else
constexpr size_t BuildPipelinesPerFrame = 1;
#endif
static std::vector<std::thread> g_pipelineThreads;
static bool g_pipelineThreadEnd = false;
static size_t g_activeBackgroundPipelineWorkers = 0;
// While playing (after the boot prewarm), compiles take at most this many cores so they do not
// take CPU time from the game thread, like Dolphin's 1-thread compiler next to its all-core
// precompiler. A burst (a stage load queues dozens) still gets the whole pool.
// AURORA_PIPELINE_PLAY_WORKERS overrides it (0 = whole pool).
#if defined(__ANDROID__)
constexpr size_t DefaultPlayPipelineWorkers = 2;
#else
constexpr size_t DefaultPlayPipelineWorkers = 0;
#endif
constexpr size_t PlayPipelineBurst = 8;
static size_t g_playPipelineWorkers = DefaultPlayPipelineWorkers;
static size_t g_activePipelineCompiles = 0;
static std::condition_variable g_pipelineCv;
static absl::flat_hash_map<PipelineRef, CachedPipeline> g_pipelines;
static std::deque<PendingPipeline> g_priorityPipelines;
static std::deque<PendingPipeline> g_backgroundPipelines;
static absl::flat_hash_set<PipelineRef> g_pendingPipelines;
// Prewarm let-go + bounded live pipeline LRU (default on for PowerVR, opt-in via AURORA_PIPELINE_LET_GO=1
// or AURORA_PIPELINE_LIVE_MAX=<n> elsewhere). All fields below except the init-time config are guarded by
// g_pipelineMutex.
static bool g_letGoEnabled = false;
static size_t g_livePipelineMax = 0;
static size_t g_livePipelineCount = 0;
static uint64_t g_letGoCount = 0;
static uint64_t g_evictedCount = 0;
static uint64_t g_reloadedCount = 0;
static std::list<PipelineRef> g_liveLru;
static absl::flat_hash_set<PipelineRef> g_currentRoomSet;
static absl::flat_hash_set<PipelineRef> g_drawRequestedPipelines;
// Boot prewarm telemetry: how long the cached-recipe rebuild takes and how well the
// Dawn blob cache served it. Logged once, when the launch queue first drains.
static std::atomic_bool g_prewarmActive{false};
static std::chrono::steady_clock::time_point g_prewarmStart{};
static uint32_t g_prewarmCount = 0;

static bool pipeline_lifecycle_managed() noexcept { return g_letGoEnabled || g_livePipelineMax > 0; }

static sqlite3* g_pipelineCacheDb = nullptr;
static sqlite3_stmt* g_pipelineCacheLoadStmt = nullptr;
static sqlite3_stmt* g_pipelineCacheUpsertStmt = nullptr;
static bool g_pipelineCacheBroken = false;
static std::thread g_pipelineCacheWriterThread;
static std::condition_variable g_pipelineCacheWriterCv;
static std::mutex g_pipelineCacheWriterMutex;
static std::deque<PipelineCacheWrite> g_pipelineCacheWriteQueue;
static absl::flat_hash_set<PipelineRef> g_pipelineCachePendingWrites;
static bool g_pipelineCacheWriterStop = false;
// Room record (aurora_set_pipeline_room): the cached pipelines each room drew, in the pipeline_rooms table.
// It is not part of PipelineCacheSchema: an older cache just gains the table, and a failure there only
// loses the room order, never the cache.
static sqlite3_stmt* g_pipelineRoomInsertStmt = nullptr;
static std::atomic_bool g_roomRecordOn{false};
static std::atomic_uint32_t g_pipelineRoom{0};
static std::deque<std::pair<PipelineRef, uint32_t>> g_roomWriteQueue;           // g_pipelineCacheWriterMutex
static absl::flat_hash_map<uint32_t, std::vector<PipelineRef>> g_roomPipelines;  // g_pipelineMutex
static absl::flat_hash_set<uint64_t> g_roomRecorded;                            // g_pipelineMutex
static int g_sdlVfsRegisterResult = SQLITE_ERROR;

static SdlVfsSqliteFile* sdl_vfs_file(sqlite3_file* file) {
  return reinterpret_cast<SdlVfsSqliteFile*>(file);
}

static sqlite3_vfs* default_vfs(sqlite3_vfs* vfs) {
  return static_cast<sqlite3_vfs*>(vfs->pAppData);
}

static int sdl_vfs_close(sqlite3_file* file) {
  auto* vfsFile = sdl_vfs_file(file);
  if (vfsFile->io != nullptr) {
    SDL_CloseIO(vfsFile->io);
    vfsFile->io = nullptr;
  }
  return SQLITE_OK;
}

static int sdl_vfs_read(sqlite3_file* file, void* buffer, int amount, sqlite3_int64 offset) {
  auto* vfsFile = sdl_vfs_file(file);
  if (vfsFile->io == nullptr || offset < 0 || amount < 0) {
    return SQLITE_IOERR_READ;
  }
  if (SDL_SeekIO(vfsFile->io, offset, SDL_IO_SEEK_SET) < 0) {
    return SQLITE_IOERR_SEEK;
  }

  auto* dst = static_cast<uint8_t*>(buffer);
  int total = 0;
  while (total < amount) {
    const size_t read = SDL_ReadIO(vfsFile->io, dst + total, static_cast<size_t>(amount - total));
    if (read == 0) {
      if (SDL_GetIOStatus(vfsFile->io) == SDL_IO_STATUS_EOF) {
        std::memset(dst + total, 0, static_cast<size_t>(amount - total));
        return SQLITE_IOERR_SHORT_READ;
      }
      return SQLITE_IOERR_READ;
    }
    if (read > static_cast<size_t>(std::numeric_limits<int>::max() - total)) {
      return SQLITE_IOERR_READ;
    }
    total += static_cast<int>(read);
  }
  return SQLITE_OK;
}

static int sdl_vfs_write(sqlite3_file*, const void*, int, sqlite3_int64) { return SQLITE_READONLY; }

static int sdl_vfs_truncate(sqlite3_file*, sqlite3_int64) { return SQLITE_READONLY; }

static int sdl_vfs_sync(sqlite3_file*, int) { return SQLITE_OK; }

static int sdl_vfs_file_size(sqlite3_file* file, sqlite3_int64* size) {
  auto* vfsFile = sdl_vfs_file(file);
  if (vfsFile->io == nullptr || size == nullptr) {
    return SQLITE_IOERR_FSTAT;
  }

  const auto ioSize = SDL_GetIOSize(vfsFile->io);
  if (ioSize < 0) {
    return SQLITE_IOERR_FSTAT;
  }
  *size = static_cast<sqlite3_int64>(ioSize);
  return SQLITE_OK;
}

static int sdl_vfs_lock(sqlite3_file*, int) { return SQLITE_OK; }

static int sdl_vfs_unlock(sqlite3_file*, int) { return SQLITE_OK; }

static int sdl_vfs_check_reserved_lock(sqlite3_file*, int* reserved) {
  if (reserved != nullptr) {
    *reserved = 0;
  }
  return SQLITE_OK;
}

static int sdl_vfs_file_control(sqlite3_file*, int op, void* arg) {
  switch (op) {
  case SQLITE_FCNTL_LOCKSTATE:
    *static_cast<int*>(arg) = SQLITE_LOCK_NONE;
    return SQLITE_OK;
  case SQLITE_FCNTL_HAS_MOVED:
    *static_cast<int*>(arg) = 0;
    return SQLITE_OK;
  case SQLITE_FCNTL_SIZE_HINT:
    return SQLITE_OK;
  default:
    return SQLITE_NOTFOUND;
  }
}

static int sdl_vfs_sector_size(sqlite3_file*) { return 4096; }

static int sdl_vfs_device_characteristics(sqlite3_file*) {
  return SQLITE_IOCAP_IMMUTABLE | SQLITE_IOCAP_UNDELETABLE_WHEN_OPEN;
}

static constexpr sqlite3_io_methods SdlVfsIoMethods{
    .iVersion = 1,
    .xClose = sdl_vfs_close,
    .xRead = sdl_vfs_read,
    .xWrite = sdl_vfs_write,
    .xTruncate = sdl_vfs_truncate,
    .xSync = sdl_vfs_sync,
    .xFileSize = sdl_vfs_file_size,
    .xLock = sdl_vfs_lock,
    .xUnlock = sdl_vfs_unlock,
    .xCheckReservedLock = sdl_vfs_check_reserved_lock,
    .xFileControl = sdl_vfs_file_control,
    .xSectorSize = sdl_vfs_sector_size,
    .xDeviceCharacteristics = sdl_vfs_device_characteristics,
};

static int sdl_vfs_open(sqlite3_vfs*, sqlite3_filename name, sqlite3_file* file, int flags, int* outFlags) {
  auto* vfsFile = sdl_vfs_file(file);
  vfsFile->base.pMethods = nullptr;
  vfsFile->io = nullptr;

  if (name == nullptr || (flags & SQLITE_OPEN_READWRITE) != 0 || (flags & SQLITE_OPEN_READONLY) == 0) {
    return SQLITE_CANTOPEN;
  }

  vfsFile->io = SDL_IOFromFile(name, "rb");
  if (vfsFile->io == nullptr) {
    return SQLITE_CANTOPEN;
  }

  vfsFile->base.pMethods = &SdlVfsIoMethods;
  if (outFlags != nullptr) {
    *outFlags = SQLITE_OPEN_READONLY;
  }
  return SQLITE_OK;
}

static int sdl_vfs_delete(sqlite3_vfs*, const char*, int) { return SQLITE_READONLY; }

static int sdl_vfs_access(sqlite3_vfs*, const char* name, int flags, int* result) {
  if (result == nullptr) {
    return SQLITE_IOERR_ACCESS;
  }
  if (name == nullptr || flags == SQLITE_ACCESS_READWRITE) {
    *result = 0;
    return SQLITE_OK;
  }

  auto* io = SDL_IOFromFile(name, "rb");
  *result = io != nullptr ? 1 : 0;
  if (io != nullptr) {
    SDL_CloseIO(io);
  }
  return SQLITE_OK;
}

static int sdl_vfs_full_pathname(sqlite3_vfs*, const char* name, int outSize, char* out) {
  if (name == nullptr || out == nullptr || outSize <= 0) {
    return SQLITE_CANTOPEN;
  }
  sqlite3_snprintf(outSize, out, "%s", name);
  return SQLITE_OK;
}

static void* sdl_vfs_dl_open(sqlite3_vfs*, const char*) { return nullptr; }

static void sdl_vfs_dl_error(sqlite3_vfs*, int bytes, char* message) {
  if (message != nullptr && bytes > 0) {
    sqlite3_snprintf(bytes, message, "%s", "Dynamic loading is unsupported");
  }
}

static void (*sdl_vfs_dl_sym(sqlite3_vfs*, void*, const char*))(void) { return nullptr; }

static void sdl_vfs_dl_close(sqlite3_vfs*, void*) {}

static int sdl_vfs_randomness(sqlite3_vfs* vfs, int bytes, char* out) {
  if (auto* base = default_vfs(vfs); base != nullptr && base->xRandomness != nullptr) {
    return base->xRandomness(base, bytes, out);
  }
  if (out != nullptr && bytes > 0) {
    std::memset(out, 0, static_cast<size_t>(bytes));
  }
  return bytes;
}

static int sdl_vfs_sleep(sqlite3_vfs* vfs, int microseconds) {
  if (auto* base = default_vfs(vfs); base != nullptr && base->xSleep != nullptr) {
    return base->xSleep(base, microseconds);
  }
  return microseconds;
}

static int sdl_vfs_current_time(sqlite3_vfs* vfs, double* time) {
  if (auto* base = default_vfs(vfs); base != nullptr && base->xCurrentTime != nullptr) {
    return base->xCurrentTime(base, time);
  }
  if (time != nullptr) {
    *time = 2440587.5;
  }
  return SQLITE_OK;
}

static int sdl_vfs_get_last_error(sqlite3_vfs*, int, char*) { return SQLITE_OK; }

static bool register_sdl_vfs() {
  static std::once_flag registerOnce;
  std::call_once(registerOnce, [] {
    auto* baseVfs = sqlite3_vfs_find(nullptr);
    static sqlite3_vfs sdlVfs{
        .iVersion = 1,
        .szOsFile = static_cast<int>(sizeof(SdlVfsSqliteFile)),
        .mxPathname = 4096,
        .pNext = nullptr,
        .zName = SdlVfsName,
        .pAppData = baseVfs,
        .xOpen = sdl_vfs_open,
        .xDelete = sdl_vfs_delete,
        .xAccess = sdl_vfs_access,
        .xFullPathname = sdl_vfs_full_pathname,
        .xDlOpen = sdl_vfs_dl_open,
        .xDlError = sdl_vfs_dl_error,
        .xDlSym = sdl_vfs_dl_sym,
        .xDlClose = sdl_vfs_dl_close,
        .xRandomness = sdl_vfs_randomness,
        .xSleep = sdl_vfs_sleep,
        .xCurrentTime = sdl_vfs_current_time,
        .xGetLastError = sdl_vfs_get_last_error,
    };
    g_sdlVfsRegisterResult = sqlite3_vfs_register(&sdlVfs, 0);
  });
  return g_sdlVfsRegisterResult == SQLITE_OK;
}

#if defined(__cpp_lib_atomic_ref)
static std::atomic_ref queuedPipelines{g_stats.queuedPipelines};
static std::atomic_ref createdPipelines{g_stats.createdPipelines};
#else
struct AtomicStatRef {
  uint32_t& ref;
  void operator++() { __atomic_fetch_add(&ref, 1, __ATOMIC_RELAXED); }
  void operator--() { __atomic_fetch_sub(&ref, 1, __ATOMIC_RELAXED); }
  void operator++(int) { __atomic_fetch_add(&ref, 1, __ATOMIC_RELAXED); }
  void operator--(int) { __atomic_fetch_sub(&ref, 1, __ATOMIC_RELAXED); }
  void operator=(uint32_t val) { __atomic_store_n(&ref, val, __ATOMIC_RELAXED); }
  uint32_t load() const { return __atomic_load_n(&ref, __ATOMIC_RELAXED); }
};
static AtomicStatRef queuedPipelines{g_stats.queuedPipelines};
static AtomicStatRef createdPipelines{g_stats.createdPipelines};
#endif

template <typename PipelineConfig>
static PipelineCacheWrite make_pipeline_cache_write(ShaderType type, PipelineRef hash, const PipelineConfig& config,
                                                    uint32_t firstFrameUsed) {
  static_assert(std::has_unique_object_representations_v<PipelineConfig>);

  PipelineCacheWrite write{
      .type = type,
      .hash = hash,
      .configVersion = config.version,
      .config = ByteBuffer(sizeof(config)),
      .firstFrameUsed = firstFrameUsed,
  };
  std::memcpy(write.config.data(), &config, sizeof(config));
  return write;
}

static void enqueue_pipeline_cache_write(PipelineCacheWrite write) {
  if (g_pipelineCacheBroken || g_pipelineCacheDb == nullptr) {
    return;
  }

  {
    std::lock_guard lock{g_pipelineCacheWriterMutex};
    if (!g_pipelineCachePendingWrites.insert(write.hash).second) {
      return;
    }
    g_pipelineCacheWriteQueue.emplace_back(std::move(write));
  }
  g_pipelineCacheWriterCv.notify_one();
}

static uint64_t pipeline_room_key(PipelineRef hash, uint32_t room) {
  return static_cast<uint64_t>(hash) ^ (static_cast<uint64_t>(room) * 0x9E3779B97F4A7C15ull);
}

// g_pipelineMutex held. True when (hash, room) is new and has to be written.
static bool note_pipeline_room(PipelineRef hash, uint32_t room) {
  if (!g_roomRecorded.insert(pipeline_room_key(hash, room)).second) {
    return false;
  }
  g_roomPipelines[room].push_back(hash);
  if (room == g_pipelineRoom.load(std::memory_order_relaxed)) {
    g_currentRoomSet.insert(hash);
  }
  return true;
}

// g_pipelineMutex held.
static void insert_live_lru_locked(PipelineRef hash, CachedPipeline& entry) {
  if (!entry.inLru && entry.pipeline) {
    if (g_livePipelineMax > 0) {
      g_liveLru.push_back(hash);
      entry.lruIt = std::prev(g_liveLru.end());
    }
    entry.inLru = true;
    ++g_livePipelineCount;
  }
}

// g_pipelineMutex held.
static void touch_live_lru_locked(CachedPipeline& entry) {
  if (entry.inLru && g_livePipelineMax > 0) {
    g_liveLru.splice(g_liveLru.end(), g_liveLru, entry.lruIt);
  }
}

// g_pipelineMutex held. Moves evicted handles into `toRelease` so vkDestroyPipeline / deferred GPU
// release runs outside g_pipelineMutex. Current-room and pinned (clear) pipelines stay alive.
static void evict_live_pipelines_locked(std::vector<wgpu::RenderPipeline>& toRelease) {
  if (g_livePipelineMax == 0 || g_livePipelineCount <= g_livePipelineMax) {
    return;
  }
  for (auto it = g_liveLru.begin(); it != g_liveLru.end() && g_livePipelineCount > g_livePipelineMax;) {
    const PipelineRef hash = *it;
    auto pit = g_pipelines.find(hash);
    if (pit == g_pipelines.end() || !pit->second.pipeline) {
      it = g_liveLru.erase(it);
      if (pit != g_pipelines.end()) {
        pit->second.inLru = false;
      }
      continue;
    }
    if (pit->second.pin || !pit->second.create || g_currentRoomSet.contains(hash)) {
      ++it;
      continue;
    }
    toRelease.push_back(std::move(pit->second.pipeline));
    pit->second.pipeline = nullptr;
    pit->second.inLru = false;
    it = g_liveLru.erase(it);
    --g_livePipelineCount;
    ++g_evictedCount;
  }
}

static void log_process_maps(const char* reason) {
  uint64_t live = 0;
  uint64_t cached = 0;
  uint64_t letGo = 0;
  uint64_t evicted = 0;
  uint64_t reloaded = 0;
  {
    std::lock_guard lock{g_pipelineMutex};
    live = g_livePipelineCount;
    cached = g_pipelines.size();
    letGo = g_letGoCount;
    evicted = g_evictedCount;
    reloaded = g_reloadedCount;
  }
#if defined(__ANDROID__) || defined(__linux__)
  size_t maps = 0;
  if (FILE* f = std::fopen("/proc/self/maps", "rb")) {
    char buf[16384];
    while (const size_t n = std::fread(buf, 1, sizeof(buf), f)) {
      for (size_t i = 0; i < n; ++i) {
        if (buf[i] == '\n') {
          ++maps;
        }
      }
    }
    std::fclose(f);
  }
  unsigned long limit = 65530;
  if (FILE* f = std::fopen("/proc/sys/vm/max_map_count", "rb")) {
    unsigned long parsed = 0;
    if (std::fscanf(f, "%lu", &parsed) == 1 && parsed > 0) {
      limit = parsed;
    }
    std::fclose(f);
  }
  if (pipeline_lifecycle_managed()) {
    Log.info("[mem] maps {} of {} ({}, pipelines: live {}, cached {}, let-go {}, evicted {}, reloaded {})",
             maps, limit, reason, live, cached, letGo, evicted, reloaded);
  } else {
    Log.info("[mem] maps {} of {} ({}, pipelines: live {})", maps, limit, reason, live);
  }
#else
  if (pipeline_lifecycle_managed()) {
    Log.info("[mem] maps n/a of 65530 ({}, pipelines: live {}, cached {}, let-go {}, evicted {}, reloaded {})",
             reason, live, cached, letGo, evicted, reloaded);
  } else {
    Log.info("[mem] maps n/a of 65530 ({}, pipelines: live {})", reason, live);
  }
#endif
}

static void enqueue_pipeline_room_write(PipelineRef hash, uint32_t room) {
  if (!g_roomRecordOn.load(std::memory_order_relaxed)) {
    return;
  }
  {
    std::lock_guard lock{g_pipelineCacheWriterMutex};
    g_roomWriteQueue.emplace_back(hash, room);
  }
  g_pipelineCacheWriterCv.notify_one();
}

template <typename Queue>
static auto find_pending_pipeline(Queue& queue, PipelineRef hash) {
  return std::find_if(queue.begin(), queue.end(), [=](const PendingPipeline& pending) { return pending.hash == hash; });
}

static PendingPipeline* touch_pending_pipeline(PipelineRef hash, bool prioritize) {
  auto priorityIt = find_pending_pipeline(g_priorityPipelines, hash);
  if (priorityIt != g_priorityPipelines.end()) {
    return &*priorityIt;
  }

  auto backgroundIt = find_pending_pipeline(g_backgroundPipelines, hash);
  if (backgroundIt == g_backgroundPipelines.end()) {
    return nullptr;
  }

  if (!prioritize) {
    return &*backgroundIt;
  }

  g_priorityPipelines.emplace_back(std::move(*backgroundIt));
  g_backgroundPipelines.erase(backgroundIt);
  g_pipelineCv.notify_all();
  return &g_priorityPipelines.back();
}

// A persistent resolve is the last chance to complete its producing draw, so promote its queued
// build ahead of first-use work. One already taken by a worker is compiling and has no entry.
static bool promote_pending_pipeline_for_wait(PipelineRef hash) {
  auto priorityIt = find_pending_pipeline(g_priorityPipelines, hash);
  if (priorityIt != g_priorityPipelines.end()) {
    if (priorityIt != g_priorityPipelines.begin()) {
      PendingPipeline pending = std::move(*priorityIt);
      g_priorityPipelines.erase(priorityIt);
      g_priorityPipelines.emplace_front(std::move(pending));
    }
    return true;
  }

  auto backgroundIt = find_pending_pipeline(g_backgroundPipelines, hash);
  if (backgroundIt == g_backgroundPipelines.end()) {
    return false;
  }
  PendingPipeline pending = std::move(*backgroundIt);
  g_backgroundPipelines.erase(backgroundIt);
  g_priorityPipelines.emplace_front(std::move(pending));
  return true;
}

template <typename Queue>
static bool remove_pending_pipeline(Queue& queue, PipelineRef hash) {
  const auto it = find_pending_pipeline(queue, hash);
  if (it == queue.end()) {
    return false;
  }
  queue.erase(it);
  return true;
}

template <typename PipelineConfig>
static PipelineRef find_pipeline_impl(ShaderType type, const PipelineConfig& config, NewPipelineCallback&& cb,
                                      bool persist, std::optional<uint32_t> firstFrameUsedOverride) {
  ZoneScoped;

  const PipelineRef hash = xxh3_hash(config, static_cast<HashType>(type));
  const uint32_t firstFrameUsed = firstFrameUsedOverride.value_or(current_frame());
  const bool cachePreload = firstFrameUsedOverride.has_value();
  const bool pin = type == ShaderType::Clear;
  bool notifyWorker = false;
  bool syncCreate = false;
  bool removedPending = false;
  bool notifyWaiters = false;
  std::optional<PipelineCacheWrite> cacheWrite;
  std::vector<wgpu::RenderPipeline> toRelease;
  {
    std::scoped_lock guard{g_pipelineMutex};
    if (g_skippedCrashPipelines.contains(hash)) {
      return hash;
    }
    const bool deferGxPipeline = g_hasPipelineThread && g_pipelineFrameActive && type == ShaderType::GX;
    const bool skipUnreadyGxPipeline = deferGxPipeline && g_skipUnreadyGxPipelines.load(std::memory_order_relaxed);
    auto pipelineIt = g_pipelines.find(hash);
    if (pipelineIt != g_pipelines.end()) {
      if (!cachePreload) {
        pipelineIt->second.usedByDraw = true;
      }
      if (pipeline_lifecycle_managed() && !pipelineIt->second.create) {
        pipelineIt->second.create = std::move(cb);
      }
      if (persist && firstFrameUsed < pipelineIt->second.firstFrameUsed &&
          (!persist_after_compile_enabled() || pipelineIt->second.warm || pipelineIt->second.pipeline)) {
        pipelineIt->second.firstFrameUsed = firstFrameUsed;
        cacheWrite = make_pipeline_cache_write(type, hash, config, firstFrameUsed);
      }
      if (!cachePreload && !pipelineIt->second.pipeline && pipelineIt->second.warm && pipelineIt->second.create &&
          g_hasPipelineThread && g_prewarmActive.load(std::memory_order_acquire) &&
          !g_pendingPipelines.contains(hash)) {
        g_priorityPipelines.emplace_front(PendingPipeline{
            .hash = hash,
            .firstFrameUsed = pipelineIt->second.firstFrameUsed,
            .create = pipelineIt->second.create,
            .prewarmOnly = false,
            .pin = pipelineIt->second.pin || pin,
        });
        g_pendingPipelines.insert(hash);
        ++queuedPipelines;
        notifyWorker = true;
      }
    } else if (g_pendingPipelines.contains(hash)) {
      auto* pending = touch_pending_pipeline(hash, g_pipelineFrameActive);
      if (!cachePreload) {
        if (pending != nullptr) {
          pending->prewarmOnly = false;
        } else {
          g_drawRequestedPipelines.insert(hash);
        }
      }
      if (pending != nullptr && firstFrameUsed < pending->firstFrameUsed) {
        pending->firstFrameUsed = firstFrameUsed;
        if (persist) {
          auto write = make_pipeline_cache_write(type, hash, config, firstFrameUsed);
          if (persist_after_compile_enabled()) {
            pending->cacheWrite = std::move(write);
          } else {
            cacheWrite = std::move(write);
          }
        }
      }
      if (g_pipelineFrameActive && !deferGxPipeline) {
        syncCreate = true;
      }
    } else {
      if (g_pipelineFrameActive && !deferGxPipeline) {
        syncCreate = true;
      } else {
        if (!cachePreload && deferGxPipeline && g_pendingPipelines.size() >= MaxQueuedPipelineBuilds &&
            !g_backgroundPipelines.empty()) {
          g_pendingPipelines.erase(g_backgroundPipelines.back().hash);
          g_backgroundPipelines.pop_back();
          --queuedPipelines;
        }

        // Keep the pipeline queued past the cap rather than compiling synchronously: the recorded draw
        // references this hash forever, and dropping it baked one-shot EFB copies incomplete.
        if (!cachePreload && g_pendingPipelines.size() >= MaxQueuedPipelineBuilds && !skipUnreadyGxPipeline) {
          syncCreate = true;
        } else {
          auto& targetQueue = deferGxPipeline ? g_priorityPipelines : g_backgroundPipelines;
          PendingPipeline entry{
              .hash = hash,
              .firstFrameUsed = firstFrameUsed,
              .create = std::move(cb),
              .prewarmOnly = cachePreload,
              .pin = pin,
          };
          if (persist) {
            auto write = make_pipeline_cache_write(type, hash, config, firstFrameUsed);
            if (persist_after_compile_enabled()) {
              entry.cacheWrite = std::move(write);
            } else {
              cacheWrite = std::move(write);
            }
          }
          targetQueue.emplace_back(std::move(entry));
          g_pendingPipelines.insert(hash);
          ++queuedPipelines;
          notifyWorker = true;
        }
      }
    }
  }

  if (syncCreate) {
    auto pipeline = cb();
    const bool compiled = static_cast<bool>(pipeline);
    {
      std::scoped_lock guard{g_pipelineMutex};
      removedPending = remove_pending_pipeline(g_priorityPipelines, hash);
      removedPending = remove_pending_pipeline(g_backgroundPipelines, hash) || removedPending;
      if (removedPending) {
        g_pendingPipelines.erase(hash);
      }
      g_drawRequestedPipelines.erase(hash);
      auto it = g_pipelines.find(hash);
      if (it == g_pipelines.end()) {
        CachedPipeline entry{
            .pipeline = std::move(pipeline),
            .create = pipeline_lifecycle_managed() ? std::move(cb) : NewPipelineCallback{},
            .firstFrameUsed = firstFrameUsed,
            .warm = compiled,
            .usedByDraw = !cachePreload,
            .pin = pin,
        };
        auto [insIt, _] = g_pipelines.emplace(hash, std::move(entry));
        if (insIt->second.pipeline) {
          insert_live_lru_locked(hash, insIt->second);
          evict_live_pipelines_locked(toRelease);
        }
        ++createdPipelines;
      } else {
        if (persist && firstFrameUsed < it->second.firstFrameUsed) {
          it->second.firstFrameUsed = firstFrameUsed;
        }
        if (!cachePreload) {
          it->second.usedByDraw = true;
        }
        if (pipeline_lifecycle_managed() && !it->second.create) {
          it->second.create = std::move(cb);
        }
        if (compiled) {
          const bool wasWarm = it->second.warm;
          it->second.warm = true;
          if (!it->second.pipeline) {
            it->second.pipeline = std::move(pipeline);
            insert_live_lru_locked(hash, it->second);
            if (wasWarm) {
              ++g_reloadedCount;
            }
            evict_live_pipelines_locked(toRelease);
          } else {
            toRelease.push_back(std::move(pipeline));
          }
        }
      }
      if (persist && (!persist_after_compile_enabled() || compiled)) {
        cacheWrite = make_pipeline_cache_write(type, hash, config, firstFrameUsed);
      }
      notifyWaiters = true;
    }
    toRelease.clear();
  }

  if (cacheWrite) {
    enqueue_pipeline_cache_write(std::move(*cacheWrite));
  }

  if (notifyWorker) {
    // Compiler workers and renderer waiters share this condition variable.
    g_pipelineCv.notify_all();
  }
  if (notifyWaiters) {
    g_pipelineCv.notify_all();
  }
  if (removedPending) {
    --queuedPipelines;
  }

  return hash;
}

static void pipeline_cache_abort() {
  g_pipelineCacheBroken = true;
  if (g_pipelineCacheLoadStmt != nullptr) {
    sqlite3_finalize(g_pipelineCacheLoadStmt);
    g_pipelineCacheLoadStmt = nullptr;
  }
  if (g_pipelineCacheUpsertStmt != nullptr) {
    sqlite3_finalize(g_pipelineCacheUpsertStmt);
    g_pipelineCacheUpsertStmt = nullptr;
  }
  g_roomRecordOn.store(false, std::memory_order_relaxed);
  if (g_pipelineRoomInsertStmt != nullptr) {
    sqlite3_finalize(g_pipelineRoomInsertStmt);
    g_pipelineRoomInsertStmt = nullptr;
  }
  if (g_pipelineCacheDb != nullptr) {
    sqlite3_close(g_pipelineCacheDb);
    g_pipelineCacheDb = nullptr;
  }
}

static bool write_pipeline_cache_record(const PipelineCacheWrite& write);

static std::string pipeline_cache_seed_path() {
  if (g_config.resourcesPath == nullptr || g_config.resourcesPath[0] == '\0') {
    return InitialPipelineCacheName;
  }

  std::string path{g_config.resourcesPath};
  if (path.back() != '/' && path.back() != '\\') {
    path += '/';
  }
  path += InitialPipelineCacheName;
  return path;
}

static sqlite3* open_pipeline_cache_seed_db(const std::string& path) {
  if (!register_sdl_vfs()) {
    Log.warn("Failed to register SDL pipeline cache seed VFS");
    return nullptr;
  }

  sqlite3* seedDb = nullptr;
  const auto ret =
      sqlite3_open_v2(path.c_str(), &seedDb, SQLITE_OPEN_READONLY | SQLITE_OPEN_PRIVATECACHE, SdlVfsName);
  if (ret != SQLITE_OK) {
    if (seedDb != nullptr) {
      sqlite3_close(seedDb);
    }
    Log.info("No bundled initial pipeline cache found at '{}'", path);
    return nullptr;
  }

  bool schemaMatch = false;
  const auto schemaQuery = fmt::format("SELECT 1 FROM aurora_schema WHERE value = {}", PipelineCacheSchema);
  const auto schemaRet =
      sqlite::exec(seedDb, schemaQuery.c_str(), [&schemaMatch](int, char**, char**) { schemaMatch = true; });
  if (schemaRet != SQLITE_OK) {
    Log.warn("Failed to read bundled pipeline cache schema from '{}': {}", path, sqlite3_errmsg(seedDb));
    sqlite3_close(seedDb);
    return nullptr;
  }
  if (!schemaMatch) {
    Log.warn("Bundled pipeline cache '{}' does not use schema version {}", path, PipelineCacheSchema);
    sqlite3_close(seedDb);
    return nullptr;
  }

  return seedDb;
}

static void seed_pipeline_cache() {
  if (g_pipelineCacheBroken || g_pipelineCacheDb == nullptr || g_pipelineCacheUpsertStmt == nullptr) {
    return;
  }

  const auto seedPath = pipeline_cache_seed_path();
  // Merged once per seed file (the Android app unpacks a new one with each APK, a new size or time):
  // the testers' seed is 10k rows, too many to upsert at every start. Its stamp is kept in aurora_seed.
  std::string stamp;
  {
    std::error_code ec;
    const auto path = fs_path_from_string(seedPath);
    const auto size = std::filesystem::file_size(path, ec);
    if (!ec) {
      const auto time = std::filesystem::last_write_time(path, ec);
      if (!ec) {
        stamp = fmt::format("{}:{}", size, static_cast<long long>(time.time_since_epoch().count()));
      }
    }
  }
  if (!stamp.empty()) {
    bool merged = false;
    const auto query = fmt::format("SELECT 1 FROM aurora_seed WHERE stamp = '{}'", stamp);
    if (sqlite::exec(g_pipelineCacheDb, "CREATE TABLE IF NOT EXISTS aurora_seed (stamp TEXT NOT NULL);") == SQLITE_OK &&
        sqlite::exec(g_pipelineCacheDb, query.c_str(), [&merged](int, char**, char**) { merged = true; }) == SQLITE_OK &&
        merged) {
      Log.info("Bundled pipeline cache '{}' already merged", seedPath);
      return;
    }
  }

  sqlite3* seedDb = open_pipeline_cache_seed_db(seedPath);
  if (seedDb == nullptr) {
    return;
  }

  sqlite3_stmt* seedStmt = nullptr;
  auto closeSeed = [&] {
    if (seedStmt != nullptr) {
      sqlite3_finalize(seedStmt);
      seedStmt = nullptr;
    }
    sqlite3_close(seedDb);
  };

  auto ret = sqlite3_prepare_v3(seedDb,
                                "SELECT type, hash, config_version, config_size, config, first_frame_used "
                                "FROM pipeline_cache",
                                -1, 0, &seedStmt, nullptr);
  if (ret != SQLITE_OK) {
    Log.warn("Failed to read bundled pipeline cache rows from '{}': {}", seedPath, sqlite3_errmsg(seedDb));
    closeSeed();
    return;
  }

  bool writeFailed = false;
  bool readFailed = false;
  uint32_t mergedRows = 0;
  uint32_t skippedRows = 0;
  {
    sqlite::Transaction tx(g_pipelineCacheDb, Log, true);
    if (!tx) {
      Log.error("Failed to begin pipeline cache seed transaction");
      closeSeed();
      pipeline_cache_abort();
      return;
    }

    while ((ret = sqlite3_step(seedStmt)) == SQLITE_ROW) {
      const auto typeValue = sqlite3_column_int(seedStmt, 0);
      const auto hashValue = sqlite3_column_int64(seedStmt, 1);
      const auto configVersionValue = sqlite3_column_int(seedStmt, 2);
      const auto configSizeValue = sqlite3_column_int(seedStmt, 3);
      const auto* configBlob = static_cast<const uint8_t*>(sqlite3_column_blob(seedStmt, 4));
      const auto configBlobSize = sqlite3_column_bytes(seedStmt, 4);
      const auto firstFrameUsedValue = sqlite3_column_int64(seedStmt, 5);
      constexpr auto MaxShaderTypeValue = std::numeric_limits<std::underlying_type_t<ShaderType>>::max();
      if (typeValue < 0 || typeValue > MaxShaderTypeValue || configVersionValue < 0 || configSizeValue < 0 ||
          configSizeValue != configBlobSize || (configBlobSize > 0 && configBlob == nullptr) ||
          firstFrameUsedValue < 0 || firstFrameUsedValue > std::numeric_limits<uint32_t>::max()) {
        ++skippedRows;
        continue;
      }

      PipelineCacheWrite write{
          .type = static_cast<ShaderType>(typeValue),
          .hash = static_cast<PipelineRef>(hashValue),
          .configVersion = static_cast<uint32_t>(configVersionValue),
          .config = ByteBuffer(static_cast<size_t>(configBlobSize)),
          .firstFrameUsed = static_cast<uint32_t>(firstFrameUsedValue),
      };
      if (configBlobSize > 0) {
        std::memcpy(write.config.data(), configBlob, static_cast<size_t>(configBlobSize));
      }

      if (!write_pipeline_cache_record(write)) {
        writeFailed = true;
        break;
      }
      ++mergedRows;
    }

    if (!writeFailed && ret != SQLITE_DONE) {
      Log.warn("Failed while reading bundled pipeline cache rows from '{}': {}", seedPath, sqlite3_errmsg(seedDb));
      readFailed = true;
    }

    if (!writeFailed && !readFailed) {
      tx.commit();
    }
  }

  closeSeed();

  if (writeFailed) {
    pipeline_cache_abort();
    return;
  }

  if (!readFailed) {
    Log.info("Seeded pipeline cache from '{}' ({} rows merged, {} rows skipped)", seedPath, mergedRows,
             skippedRows);
    if (!stamp.empty()) {
      const auto record = fmt::format("DELETE FROM aurora_seed; INSERT INTO aurora_seed VALUES ('{}');", stamp);
      sqlite::exec(g_pipelineCacheDb, record.c_str());
    }
  }
}

static bool prepare_pipeline_cache_db() {
  if (g_pipelineCacheBroken) {
    return false;
  }
  if (g_pipelineCacheDb != nullptr) {
    return true;
  }

  const auto path = fs_path_to_string(fs_path_from_string(g_config.pipelineCachePath) / "pipeline_cache.db");
  auto ret = sqlite3_open(path.c_str(), &g_pipelineCacheDb);
  if (ret != SQLITE_OK) {
    Log.error("Failed to open pipeline cache database: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
    return false;
  }

  ret = sqlite::exec(g_pipelineCacheDb, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;");
  if (ret != SQLITE_OK) {
    Log.error("Failed to set pipeline cache pragmas: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
    return false;
  }

  bool schemaFailed = false;
  {
    sqlite::Transaction tx(g_pipelineCacheDb, Log, true);
    if (!tx) {
      Log.error("Failed to begin pipeline cache schema transaction");
      schemaFailed = true;
    } else {
      ret = sqlite::exec(g_pipelineCacheDb, "CREATE TABLE IF NOT EXISTS aurora_schema(value INTEGER);");
      if (ret != SQLITE_OK) {
        Log.error("Failed to create pipeline cache schema table: {}", sqlite3_errmsg(g_pipelineCacheDb));
        schemaFailed = true;
      }
    }

    bool schemaMatch = false;
    if (!schemaFailed) {
      const auto schemaQuery = fmt::format("SELECT 1 FROM aurora_schema WHERE value = {}", PipelineCacheSchema);
      ret = sqlite::exec(g_pipelineCacheDb, schemaQuery.c_str(),
                         [&schemaMatch](int, char**, char**) { schemaMatch = true; });
      if (ret != SQLITE_OK) {
        Log.error("Failed to read pipeline cache schema version: {}", sqlite3_errmsg(g_pipelineCacheDb));
        schemaFailed = true;
      }
    }

    if (!schemaFailed && !schemaMatch) {
      const auto schemaSql = fmt::format(
          R"(DROP TABLE IF EXISTS pipeline_cache;
DROP TABLE IF EXISTS aurora_seed;
DROP TABLE IF EXISTS pipeline_rooms;
CREATE TABLE pipeline_cache (
  type INTEGER NOT NULL,
  hash INTEGER NOT NULL,
  config_version INTEGER NOT NULL,
  config_size INTEGER NOT NULL,
  config BLOB NOT NULL,
  first_frame_used INTEGER NOT NULL,
  PRIMARY KEY (type, hash)
);
CREATE INDEX pipeline_cache_load_order_idx
  ON pipeline_cache(type, config_version, first_frame_used);
DELETE FROM aurora_schema;
INSERT INTO aurora_schema VALUES ({});)",
          PipelineCacheSchema);
      ret = sqlite::exec(g_pipelineCacheDb, schemaSql.c_str());
      if (ret != SQLITE_OK) {
        Log.error("Failed to initialize pipeline cache schema: {}", sqlite3_errmsg(g_pipelineCacheDb));
        schemaFailed = true;
      }
    }

    if (!schemaFailed) {
      tx.commit();
    }
  }

  if (schemaFailed) {
    pipeline_cache_abort();
    return false;
  }

  ret = sqlite3_prepare_v3(g_pipelineCacheDb,
                           "SELECT hash, config, first_frame_used FROM pipeline_cache "
                           "WHERE type = ? AND config_version = ? "
                           "ORDER BY first_frame_used ASC, rowid ASC",
                           -1, SQLITE_PREPARE_PERSISTENT, &g_pipelineCacheLoadStmt, nullptr);
  if (ret != SQLITE_OK) {
    Log.error("Failed to prepare pipeline cache load statement: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
    return false;
  }

  ret = sqlite3_prepare_v3(
      g_pipelineCacheDb,
      "INSERT INTO pipeline_cache (type, hash, config_version, config_size, config, first_frame_used) "
      "VALUES (?, ?, ?, ?, ?, ?) "
      "ON CONFLICT(type, hash) DO UPDATE SET "
      "config_version = excluded.config_version, "
      "config_size = excluded.config_size, "
      "config = excluded.config, "
      "first_frame_used = MIN(pipeline_cache.first_frame_used, excluded.first_frame_used)",
      -1, SQLITE_PREPARE_PERSISTENT, &g_pipelineCacheUpsertStmt, nullptr);
  if (ret != SQLITE_OK) {
    Log.error("Failed to prepare pipeline cache upsert statement: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
    return false;
  }

  if (sqlite::exec(g_pipelineCacheDb,
                   "CREATE TABLE IF NOT EXISTS pipeline_rooms (hash INTEGER NOT NULL, room INTEGER NOT NULL, "
                   "PRIMARY KEY (hash, room)) WITHOUT ROWID;") == SQLITE_OK &&
      sqlite3_prepare_v3(g_pipelineCacheDb, "INSERT OR IGNORE INTO pipeline_rooms (hash, room) VALUES (?, ?)", -1,
                         SQLITE_PREPARE_PERSISTENT, &g_pipelineRoomInsertStmt, nullptr) == SQLITE_OK) {
    g_roomRecordOn.store(true, std::memory_order_relaxed);
  } else {
    Log.warn("Pipeline room record unavailable: {}", sqlite3_errmsg(g_pipelineCacheDb));
  }

  seed_pipeline_cache();
  if (g_pipelineCacheBroken) {
    return false;
  }

  return true;
}

static void prune_old_pipeline_cache_versions() {
  if (!prepare_pipeline_cache_db()) {
    return;
  }

  const auto clearDelete = fmt::format("DELETE FROM pipeline_cache WHERE type = {} AND config_version < {}",
                                       underlying(ShaderType::Clear), clear::ClearPipelineConfigVersion);
  auto ret = sqlite::exec(g_pipelineCacheDb, clearDelete.c_str());
  if (ret != SQLITE_OK) {
    Log.error("Failed to prune clear pipeline cache rows: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
    return;
  }

  const auto gxDelete = fmt::format("DELETE FROM pipeline_cache WHERE type = {} AND config_version < {}",
                                    underlying(ShaderType::GX), gx::GXPipelineConfigVersion);
  ret = sqlite::exec(g_pipelineCacheDb, gxDelete.c_str());
  if (ret != SQLITE_OK) {
    Log.error("Failed to prune GX pipeline cache rows: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
  }
}

static bool write_pipeline_cache_record(const PipelineCacheWrite& write) {
  const auto fail = [&]() {
    sqlite3_reset(g_pipelineCacheUpsertStmt);
    sqlite3_clear_bindings(g_pipelineCacheUpsertStmt);
    return false;
  };

  auto ret = sqlite3_bind_int(g_pipelineCacheUpsertStmt, 1, underlying(write.type));
  if (ret != SQLITE_OK) {
    Log.error("Failed to bind pipeline cache type: {}", sqlite3_errmsg(g_pipelineCacheDb));
    return fail();
  }
  ret = sqlite3_bind_int64(g_pipelineCacheUpsertStmt, 2, static_cast<sqlite3_int64>(write.hash));
  if (ret != SQLITE_OK) {
    Log.error("Failed to bind pipeline cache hash: {}", sqlite3_errmsg(g_pipelineCacheDb));
    return fail();
  }
  ret = sqlite3_bind_int(g_pipelineCacheUpsertStmt, 3, static_cast<int>(write.configVersion));
  if (ret != SQLITE_OK) {
    Log.error("Failed to bind pipeline cache config version: {}", sqlite3_errmsg(g_pipelineCacheDb));
    return fail();
  }
  ret = sqlite3_bind_int(g_pipelineCacheUpsertStmt, 4, static_cast<int>(write.config.size()));
  if (ret != SQLITE_OK) {
    Log.error("Failed to bind pipeline cache config size: {}", sqlite3_errmsg(g_pipelineCacheDb));
    return fail();
  }
  ret = sqlite3_bind_blob64(g_pipelineCacheUpsertStmt, 5, write.config.data(), write.config.size(), SQLITE_TRANSIENT);
  if (ret != SQLITE_OK) {
    Log.error("Failed to bind pipeline cache config blob: {}", sqlite3_errmsg(g_pipelineCacheDb));
    return fail();
  }
  ret = sqlite3_bind_int64(g_pipelineCacheUpsertStmt, 6, static_cast<sqlite3_int64>(write.firstFrameUsed));
  if (ret != SQLITE_OK) {
    Log.error("Failed to bind pipeline cache first-frame-used: {}", sqlite3_errmsg(g_pipelineCacheDb));
    return fail();
  }

  ret = sqlite3_step(g_pipelineCacheUpsertStmt);
  if (ret != SQLITE_DONE) {
    Log.error("Failed to upsert pipeline cache row: {}", sqlite3_errmsg(g_pipelineCacheDb));
    return fail();
  }

  sqlite3_reset(g_pipelineCacheUpsertStmt);
  sqlite3_clear_bindings(g_pipelineCacheUpsertStmt);
  return true;
}

// Writer thread only. A failure turns the room record off and leaves the pipeline cache alone.
static void write_pipeline_room_records(const std::deque<std::pair<PipelineRef, uint32_t>>& rooms) {
  sqlite3_stmt* stmt = g_pipelineRoomInsertStmt;
  if (stmt == nullptr || !g_roomRecordOn.load(std::memory_order_relaxed)) {
    return;
  }
  for (const auto& [hash, room] : rooms) {
    const bool ok = sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(hash)) == SQLITE_OK &&
                    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(room)) == SQLITE_OK &&
                    sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    if (!ok) {
      Log.warn("Pipeline room record off: {}", sqlite3_errmsg(g_pipelineCacheDb));
      g_roomRecordOn.store(false, std::memory_order_relaxed);
      return;
    }
  }
}

static void pipeline_cache_writer() {
#ifdef TRACY_ENABLE
  tracy::SetThreadName("Pipeline cache writer thread");
#endif

  auto nextMapsLog = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (true) {
    std::deque<PipelineCacheWrite> batch;
    std::deque<std::pair<PipelineRef, uint32_t>> roomBatch;
    bool logMapsNow = false;
    {
      std::unique_lock lock{g_pipelineCacheWriterMutex};
      g_pipelineCacheWriterCv.wait_until(lock, nextMapsLog, [] {
        return g_pipelineCacheWriterStop || !g_pipelineCacheWriteQueue.empty() || !g_roomWriteQueue.empty();
      });
      if (g_pipelineCacheWriterStop && g_pipelineCacheWriteQueue.empty() && g_roomWriteQueue.empty()) {
        return;
      }
      batch.swap(g_pipelineCacheWriteQueue);
      roomBatch.swap(g_roomWriteQueue);
      g_pipelineCachePendingWrites.clear();
      const auto now = std::chrono::steady_clock::now();
      if (!g_pipelineCacheWriterStop && now >= nextMapsLog) {
        logMapsNow = true;
        nextMapsLog = now + std::chrono::seconds(60);
      }
    }

    if (!batch.empty() || !roomBatch.empty()) {
      bool writeFailed = false;
      {
        sqlite::Transaction tx(g_pipelineCacheDb, Log, true);
        if (!tx) {
          Log.error("Failed to begin pipeline cache write transaction");
          writeFailed = true;
        } else {
          for (const auto& write : batch) {
            if (!write_pipeline_cache_record(write)) {
              writeFailed = true;
              break;
            }
          }

          if (!writeFailed) {
            write_pipeline_room_records(roomBatch);
            tx.commit();
          }
        }
      }

      if (writeFailed) {
        pipeline_cache_abort();
        return;
      }
    }

    if (logMapsNow) {
      log_process_maps("60s");
    }
  }
}

// Called under g_pipelineMutex.
static std::atomic_bool g_loadingBoost{false};  // aurora_set_pipeline_loading_boost

static bool pipeline_compile_slot_free() {
  if (g_playPipelineWorkers == 0 || g_prewarmActive.load(std::memory_order_acquire) ||
      g_loadingBoost.load(std::memory_order_relaxed)) {
    return true;
  }
  return g_activePipelineCompiles < g_playPipelineWorkers || g_priorityPipelines.size() > PlayPipelineBurst;
}

// Thread time inside create() (shader generation + the backend), for the prewarm log line.
static std::atomic<uint64_t> g_createNanos{0};

static void note_pipeline_queue_drained() {
  if (!g_prewarmActive.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  // Persist the monolithic Vulkan pipeline cache once after boot prewarm only; doing it on
  // every drained burst stalls the device lock mid-race. Later first-use compiles are
  // covered by the shutdown serialize.
  webgpu::serialize_pipeline_caches();
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_prewarmStart);
  const auto stats = webgpu::blob_cache_stats();
  Log.info("Pipeline prewarm finished: {} pipelines in {:.1f} s, {:.1f} s thread time in create (blob cache: {}/{} "
           "hits, {} stores, {:.1f} MiB loaded)",
           g_prewarmCount, elapsed.count() / 1000.0, static_cast<double>(g_createNanos.load()) / 1e9, stats.hits,
           stats.lookups, stats.stores, static_cast<double>(stats.hitBytes) / (1024.0 * 1024.0));
  log_process_maps("prewarm");
}

static void compile_pending_pipeline(PendingPipeline pending) {
  const auto createStart = std::chrono::steady_clock::now();
  auto result = pending.create();
  const bool compiled = static_cast<bool>(result);
  std::optional<PipelineCacheWrite> deferredWrite;
  if (compiled && pending.cacheWrite) {
    deferredWrite = std::move(pending.cacheWrite);
  }
  g_createNanos += static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - createStart).count());
  std::vector<wgpu::RenderPipeline> toRelease;
  {
    std::lock_guard lock{g_pipelineMutex};
    const bool wasRequestedByDraw = !pending.prewarmOnly || g_drawRequestedPipelines.erase(pending.hash) > 0;
    const bool keepForRoom = g_currentRoomSet.contains(pending.hash);
    const bool letGo = g_letGoEnabled && compiled && !wasRequestedByDraw && !keepForRoom && !pending.pin;
    auto it = g_pipelines.find(pending.hash);
    if (it != g_pipelines.end()) {
      it->second.usedByDraw = it->second.usedByDraw || wasRequestedByDraw;
      if (pipeline_lifecycle_managed() && !it->second.create) {
        it->second.create = std::move(pending.create);
      }
      if (compiled) {
        const bool wasWarm = it->second.warm;
        it->second.warm = true;
        if (!it->second.pipeline && !letGo) {
          it->second.pipeline = std::move(result);
          insert_live_lru_locked(pending.hash, it->second);
          if (wasWarm) {
            ++g_reloadedCount;
          }
          evict_live_pipelines_locked(toRelease);
        } else {
          toRelease.push_back(std::move(result));
          if (letGo) {
            ++g_letGoCount;
          }
        }
      }
    } else {
      CachedPipeline entry{
          .pipeline = letGo ? wgpu::RenderPipeline{} : std::move(result),
          .create = pipeline_lifecycle_managed() ? std::move(pending.create) : NewPipelineCallback{},
          .firstFrameUsed = pending.firstFrameUsed,
          .warm = compiled,
          .usedByDraw = wasRequestedByDraw,
          .pin = pending.pin,
      };
      if (letGo) {
        toRelease.push_back(std::move(result));
        ++g_letGoCount;
      }
      auto [insIt, _] = g_pipelines.emplace(pending.hash, std::move(entry));
      if (insIt->second.pipeline) {
        insert_live_lru_locked(pending.hash, insIt->second);
        evict_live_pipelines_locked(toRelease);
      }
      ++createdPipelines;
    }
    g_pendingPipelines.erase(pending.hash);
  }
  toRelease.clear();
  if (deferredWrite) {
    enqueue_pipeline_cache_write(std::move(*deferredWrite));
  }
  g_pipelineCv.notify_all();
  --queuedPipelines;
  if (queuedPipelines.load() == 0) {
    note_pipeline_queue_drained();
  }
}

static void drop_prewarm_after_out_of_memory_locked();

static void pipeline_worker() {
#ifdef TRACY_ENABLE
  tracy::SetThreadName("Pipeline compilation thread");
#endif

  while (true) {
    PendingPipeline pending;
    bool background = false;
    {
      std::unique_lock lock{g_pipelineMutex};
      g_pipelineCv.wait(lock, [] {
        if (g_pipelineThreadEnd) {
          return true;
        }
        if (!pipeline_compile_slot_free()) {
          return false;
        }
        return !g_priorityPipelines.empty() ||
               (!g_backgroundPipelines.empty() &&
                g_activeBackgroundPipelineWorkers < MaxBackgroundPipelineWorkers);
      });
      if (g_pipelineThreadEnd) {
        return;
      }
      background = g_priorityPipelines.empty();
      auto& source = background ? g_backgroundPipelines : g_priorityPipelines;
      pending = std::move(source.front());
      source.pop_front();
      if (background) {
        ++g_activeBackgroundPipelineWorkers;
      }
      ++g_activePipelineCompiles;
    }
    compile_pending_pipeline(std::move(pending));
    {
      std::lock_guard lock{g_pipelineMutex};
      --g_activePipelineCompiles;
      if (background) {
        --g_activeBackgroundPipelineWorkers;
      }
      drop_prewarm_after_out_of_memory_locked();
    }
    g_pipelineCv.notify_all();
  }
}

// After the driver ran out of memory making a pipeline (aurora_pipelines_out_of_memory), the boot
// prewarm stops: queued prewarm-only pipelines are dropped and build when a draw first needs them.
// g_pipelineMutex held. Once per run.
static size_t drop_prewarm_only_locked();

static void drop_prewarm_after_out_of_memory_locked() {
  static bool s_dropped = false;
  if (s_dropped || !aurora_pipelines_out_of_memory()) {
    return;
  }
  s_dropped = true;
  const size_t dropped = drop_prewarm_only_locked();
  Log.warn("GPU driver out of memory: prewarm stopped, {} queued pipelines left to build on first draw", dropped);
}

// g_pipelineMutex held: removes the queued prewarm-only pipelines; each builds when a draw first needs it.
static size_t drop_prewarm_only_locked() {
  size_t dropped = 0;
  for (auto it = g_backgroundPipelines.begin(); it != g_backgroundPipelines.end();) {
    if (it->prewarmOnly && !it->pin) {
      g_pendingPipelines.erase(it->hash);
      it = g_backgroundPipelines.erase(it);
      ++dropped;
    } else {
      ++it;
    }
  }
  for (size_t i = 0; i < dropped; ++i) {
    --queuedPipelines;
  }
  return dropped;
}

static void build_synchronous_pipelines_for_frame() {
  while (g_pipelinesPerFrame < BuildPipelinesPerFrame) {
    PendingPipeline pending;
    {
      std::lock_guard lock{g_pipelineMutex};
      if (g_priorityPipelines.empty() && g_backgroundPipelines.empty()) {
        return;
      }
      auto& source = !g_priorityPipelines.empty() ? g_priorityPipelines : g_backgroundPipelines;
      pending = std::move(source.front());
      source.pop_front();
    }
    compile_pending_pipeline(std::move(pending));
    ++g_pipelinesPerFrame;
  }
}

static size_t pipeline_worker_count() {
  if (const char* env = std::getenv("AURORA_PIPELINE_WORKERS"); env != nullptr && env[0] != '\0') {
    const size_t requested = static_cast<size_t>(std::strtoul(env, nullptr, 10));
    if (requested > 0) {
      return std::clamp(requested, size_t{1}, MaxPipelineWorkers);
    }
  }
  const size_t logicalProcessors = std::thread::hardware_concurrency();
  if (logicalProcessors == 0) {
    return 1;
  }
  const size_t availableWorkers =
      logicalProcessors > ReservedLogicalProcessors ? logicalProcessors - ReservedLogicalProcessors : 1;
  return std::clamp(availableWorkers, size_t{1}, MaxPipelineWorkers);
}

template <typename PipelineConfig, typename CreateFn>
static void load_pipeline_cache_entries(ShaderType type, uint32_t configVersion, CreateFn&& create) {
  if (!prepare_pipeline_cache_db()) {
    return;
  }

  auto ret = sqlite3_bind_int(g_pipelineCacheLoadStmt, 1, underlying(type));
  if (ret != SQLITE_OK) {
    Log.error("Failed to bind pipeline cache load type: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
    return;
  }
  ret = sqlite3_bind_int(g_pipelineCacheLoadStmt, 2, static_cast<int>(configVersion));
  if (ret != SQLITE_OK) {
    Log.error("Failed to bind pipeline cache load config version: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
    return;
  }

  while ((ret = sqlite3_step(g_pipelineCacheLoadStmt)) == SQLITE_ROW) {
    const auto storedHash = static_cast<PipelineRef>(sqlite3_column_int64(g_pipelineCacheLoadStmt, 0));
    const auto* configBlob = static_cast<const uint8_t*>(sqlite3_column_blob(g_pipelineCacheLoadStmt, 1));
    const auto configSize = sqlite3_column_bytes(g_pipelineCacheLoadStmt, 1);
    const auto firstFrameUsed = static_cast<uint32_t>(sqlite3_column_int64(g_pipelineCacheLoadStmt, 2));
    if (configSize != static_cast<int>(sizeof(PipelineConfig)) || (configSize != 0 && configBlob == nullptr)) {
      continue;
    }
    if (xxh3_hash_s(configBlob, static_cast<size_t>(configSize), static_cast<HashType>(type)) != storedHash) {
      Log.warn("Skipping cached pipeline configuration with mismatched content hash");
      continue;
    }
    PipelineConfig config;
    std::memcpy(&config, configBlob, sizeof(config));
    if (config.version != configVersion) {
      continue;
    }
    if constexpr (std::is_same_v<PipelineConfig, gx::PipelineConfig>) {
      if (!gx::valid_pipeline_config(config)) {
        Log.warn("Skipping invalid cached GX pipeline configuration");
        continue;
      }
    }

    find_pipeline_impl(type, config, [=] { return create(config); }, false, firstFrameUsed);
  }

  if (ret != SQLITE_DONE) {
    Log.error("Failed to read pipeline cache rows: {}", sqlite3_errmsg(g_pipelineCacheDb));
    pipeline_cache_abort();
  }

  sqlite3_reset(g_pipelineCacheLoadStmt);
  sqlite3_clear_bindings(g_pipelineCacheLoadStmt);
}

// The room record into memory, for set_pipeline_room.
static void load_pipeline_rooms() {
  if (g_pipelineCacheBroken || g_pipelineCacheDb == nullptr || !g_roomRecordOn.load(std::memory_order_relaxed)) {
    return;
  }
  size_t rows = 0;
  std::lock_guard guard{g_pipelineMutex};
  const int ret = sqlite::exec(g_pipelineCacheDb, "SELECT hash, room FROM pipeline_rooms",
                               [&rows](int columns, char** values, char**) {
                                 if (columns < 2 || values[0] == nullptr || values[1] == nullptr) {
                                   return;
                                 }
                                 const auto hash = static_cast<PipelineRef>(std::strtoll(values[0], nullptr, 10));
                                 const auto room = static_cast<uint32_t>(std::strtoul(values[1], nullptr, 10));
                                 if (room != 0 && note_pipeline_room(hash, room)) {
                                   ++rows;
                                 }
                               });
  if (ret != SQLITE_OK) {
    Log.warn("Failed to read the pipeline room record: {}", sqlite3_errmsg(g_pipelineCacheDb));
    return;
  }
  Log.info("Pipeline room record: {} pipelines in {} rooms", rows, g_roomPipelines.size());
}

static void load_pipeline_cache() {
  if (!prepare_pipeline_cache_db()) {
    return;
  }
  prune_old_pipeline_cache_versions();
  if (g_pipelineCacheBroken) {
    return;
  }
  load_pipeline_cache_entries<clear::PipelineConfig>(ShaderType::Clear, clear::ClearPipelineConfigVersion,
                                                     clear::create_pipeline);
  load_pipeline_cache_entries<gx::PipelineConfig>(ShaderType::GX, gx::GXPipelineConfigVersion,
                                                  gx::create_pipeline);
  load_pipeline_rooms();
  const auto queued = queuedPipelines.load();
  if (queued > 0) {
    g_prewarmCount = queued;
    g_prewarmStart = std::chrono::steady_clock::now();
    g_prewarmActive.store(true, std::memory_order_release);
  }
}

static void start_pipeline_cache_writer() {
  if (!prepare_pipeline_cache_db()) {
    return;
  }

  g_pipelineCacheWriterStop = false;
  g_pipelineCacheWriterThread = std::thread(pipeline_cache_writer);
}

static void stop_pipeline_cache_writer() {
  if (g_pipelineCacheWriterThread.joinable()) {
    {
      std::lock_guard lock{g_pipelineCacheWriterMutex};
      g_pipelineCacheWriterStop = true;
    }
    g_pipelineCacheWriterCv.notify_one();
    g_pipelineCacheWriterThread.join();
  } else {
    g_pipelineCacheWriterStop = false;
  }

  g_pipelineCacheWriteQueue.clear();
  g_pipelineCachePendingWrites.clear();
}

template <>
PipelineRef find_pipeline(ShaderType type, const clear::PipelineConfig& config, NewPipelineCallback&& cb) {
  return find_pipeline_impl(type, config, std::move(cb), true, std::nullopt);
}

template <>
PipelineRef find_pipeline(ShaderType type, const gx::PipelineConfig& config, NewPipelineCallback&& cb) {
  return find_pipeline_impl(type, config, std::move(cb), true, std::nullopt);
}

void initialize_pipeline_cache() {
  g_pipelineCacheBroken = false;
  g_pipelineCacheWriterStop = false;
  g_pipelineFrameActive = false;
  g_pipelineThreadEnd = false;
  g_activeBackgroundPipelineWorkers = 0;
  g_activePipelineCompiles = 0;
  {
    const char* letGoEnv = std::getenv("AURORA_PIPELINE_LET_GO");
    // Not on PowerVR Rogue: an Infinix X656 (GE8320, driver 1.1.100, Android 10, 2.0 test 2026-11-28)
    // got vkCreateGraphicsPipelines -1 (OUT_OF_HOST_MEMORY) after ~170-240 shader-wait pipelines with
    // let-go on, also from an empty pipeline cache, while 1.1 (no cache) and 1.3 (260 MB cache) on the
    // same phone, both without let-go, made the whole prewarm. On the GM9446 (OPPO CPH2209) let-go made
    // every start compile all 14852 pipelines (nothing left to share). B-Series (BXM) keeps it.
    g_letGoEnabled = letGoEnv != nullptr && letGoEnv[0] != '\0'
                         ? letGoEnv[0] != '0'
                         : aurora_gpu_is_powervr() && !aurora_gpu_is_powervr_rogue();
    if (const char* liveMaxEnv = std::getenv("AURORA_PIPELINE_LIVE_MAX");
        liveMaxEnv != nullptr && liveMaxEnv[0] != '\0') {
      g_livePipelineMax = static_cast<size_t>(std::strtoul(liveMaxEnv, nullptr, 10));
    } else {
      g_livePipelineMax = g_letGoEnabled ? size_t{3000} : size_t{0};
    }
    g_livePipelineCount = 0;
    g_letGoCount = 0;
    g_evictedCount = 0;
    g_reloadedCount = 0;
    g_liveLru.clear();
    g_currentRoomSet.clear();
    g_drawRequestedPipelines.clear();
    if (pipeline_lifecycle_managed()) {
      Log.info("Pipeline lifecycle: prewarm let-go {}, live cap {}", g_letGoEnabled ? "on" : "off", g_livePipelineMax);
    }
  }

  if (webgpu::g_backendType == wgpu::BackendType::OpenGL || webgpu::g_backendType == wgpu::BackendType::OpenGLES ||
      webgpu::g_backendType == wgpu::BackendType::WebGPU) {
    g_hasPipelineThread = false;
  } else {
    g_hasPipelineThread = true;
    const size_t workerCount = pipeline_worker_count();
    g_pipelineThreads.reserve(workerCount);
    for (size_t i = 0; i < workerCount; ++i) {
      g_pipelineThreads.emplace_back(pipeline_worker);
    }
    if (const char* env = std::getenv("AURORA_PIPELINE_PLAY_WORKERS")) {
      g_playPipelineWorkers = static_cast<size_t>(std::strtoul(env, nullptr, 10));
    }
    Log.info("Enabled {} priority pipeline compilation workers ({} background prewarm, {} while playing)",
             workerCount, MaxBackgroundPipelineWorkers, g_playPipelineWorkers);
  }

  load_pipeline_cache();
  // OpenGL / OpenGL ES has no compile worker and Dawn's GL backend does not persist glProgramBinary
  // across runs: keeping the boot prewarm re-queued all ~13K-14K recipes from pipeline_cache.db on
  // every launch and compiled 5 programs/frame on the render thread from 0 (PowerVR GE8320 FPS 1 /
  // force close 2026-11-30; Adreno 512 #73 recompiling 12,868 from 0 every start). Build pipelines
  // on first draw instead. AURORA_GL_PREWARM=1 restores the old synchronous prewarm.
  if (!g_hasPipelineThread) {
    const char* keep = std::getenv("AURORA_GL_PREWARM");
    if (keep == nullptr || keep[0] != '1') {
      size_t dropped = 0;
      {
        std::lock_guard lock{g_pipelineMutex};
        dropped = drop_prewarm_only_locked();
        if (g_priorityPipelines.empty() && g_backgroundPipelines.empty()) {
          g_prewarmActive.store(false, std::memory_order_release);
        }
      }
      Log.info("Single-threaded renderer (no compile worker): prewarm off, {} cached pipelines build on first draw",
               dropped);
    }
  }
  // PowerVR B-Series on Vulkan 1.1/1.2 (SB3Utage 32757c8/e26e64b/93f3a69): drop boot prewarm so
  // cached pipelines build on first draw, and load pipeline_cache.db-skip so a pipeline that
  // crashed the driver on an earlier run is never built again. Rogue keeps boot prewarm.
  if (aurora_no_background_pipeline_builds()) {
    size_t dropped = 0;
    size_t skipCount = 0;
    {
      std::lock_guard lock{g_pipelineMutex};
      dropped = drop_prewarm_only_locked();
      if (g_priorityPipelines.empty() && g_backgroundPipelines.empty()) {
        g_prewarmActive.store(false, std::memory_order_release);
      }
      if (g_config.pipelineCachePath != nullptr && g_config.pipelineCachePath[0] != '\0') {
        const std::string skipPath =
            fs_path_to_string(fs_path_from_string(g_config.pipelineCachePath) / "pipeline_cache.db-skip");
        if (FILE* f = std::fopen(skipPath.c_str(), "r")) {
          char line[64];
          while (std::fgets(line, sizeof(line), f) != nullptr) {
            char* end = nullptr;
            const unsigned long long h = std::strtoull(line, &end, 16);
            if (end != line && h != 0) {
              g_skippedCrashPipelines.insert(static_cast<PipelineRef>(h));
            }
          }
          std::fclose(f);
        }
      }
      skipCount = g_skippedCrashPipelines.size();
    }
    Log.info("PowerVR B-Series: boot prewarm off ({} cached pipelines build on first draw, {} crash-skipped)",
             dropped, skipCount);
  }
  if (!g_pipelineCacheBroken) {
    start_pipeline_cache_writer();
  }
}

void shutdown_pipeline_cache() {
  if (g_hasPipelineThread) {
    {
      std::lock_guard lock{g_pipelineMutex};
      g_pipelineThreadEnd = true;
    }
    g_pipelineCv.notify_all();
    for (auto& thread : g_pipelineThreads) {
      thread.join();
    }
  }
  g_pipelineThreads.clear();
  g_hasPipelineThread = false;
  g_activeBackgroundPipelineWorkers = 0;
  g_activePipelineCompiles = 0;

  stop_pipeline_cache_writer();
  pipeline_cache_abort();
  g_pipelineCacheBroken = false;
  g_pipelineFrameActive = false;
  g_pipelinesPerFrame = 0;
  g_pipelines.clear();
  g_priorityPipelines.clear();
  g_backgroundPipelines.clear();
  g_pendingPipelines.clear();
  g_liveLru.clear();
  g_currentRoomSet.clear();
  g_drawRequestedPipelines.clear();
  g_roomPipelines.clear();
  g_roomRecorded.clear();
  g_livePipelineCount = 0;
  g_letGoCount = 0;
  g_evictedCount = 0;
  g_reloadedCount = 0;
  g_letGoEnabled = false;
  g_livePipelineMax = 0;

  queuedPipelines = 0;
  createdPipelines = 0;
}

void begin_pipeline_frame() {
  g_pipelineFrameActive = true;
  if (!g_hasPipelineThread) {
    g_pipelinesPerFrame = 0;
  }
}

void end_pipeline_frame() {
  g_pipelineFrameActive = false;
  if (!g_hasPipelineThread) {
    build_synchronous_pipelines_for_frame();
  }
}

void set_skip_unready_pipelines(bool enabled) noexcept {
  g_skipUnreadyGxPipelines.store(enabled, std::memory_order_relaxed);
}

bool skip_unready_pipelines() noexcept { return g_skipUnreadyGxPipelines.load(std::memory_order_relaxed); }

uint32_t queued_pipeline_count() noexcept {
#if defined(__cpp_lib_atomic_ref)
  return queuedPipelines.load(std::memory_order_relaxed);
#else
  return queuedPipelines.load();
#endif
}

// g_pipelineMutex held, at bind time (every encoded draw, display-list replays included, ready or not):
// records `ref` with the current room. The cost while the room stays the same: one compare per bind.
// Returns the room to write, 0 for none.
static uint32_t note_bound_pipeline_room(PipelineRef ref, CachedPipeline* cached) {
  const uint32_t room = g_pipelineRoom.load(std::memory_order_relaxed);
  if (room == 0) {
    return 0;
  }
  if (cached != nullptr) {
    if (cached->room == room) {
      return 0;
    }
    cached->room = room;
  } else if (!g_pendingPipelines.contains(ref)) {
    return 0;
  }
  return note_pipeline_room(ref, room) ? room : 0;
}

bool try_pipeline(PipelineRef ref, wgpu::RenderPipeline& pipeline) {
  uint32_t roomWrite = 0;
  bool found = false;
  bool notifyWorker = false;
  NewPipelineCallback recreate;
  std::vector<wgpu::RenderPipeline> toRelease;
  {
    std::scoped_lock lock{g_pipelineMutex};
    if (g_skippedCrashPipelines.contains(ref)) {
      return false;
    }
    const auto it = g_pipelines.find(ref);
    roomWrite = note_bound_pipeline_room(ref, it != g_pipelines.end() ? &it->second : nullptr);
    if (it != g_pipelines.end()) {
      if (it->second.pipeline) {
        it->second.usedByDraw = true;
        touch_live_lru_locked(it->second);
        pipeline = it->second.pipeline;
        found = true;
      } else if (it->second.warm && it->second.create) {
        it->second.usedByDraw = true;
        if (!g_prewarmActive.load(std::memory_order_acquire)) {
          recreate = it->second.create;
        } else if (g_hasPipelineThread && !g_pendingPipelines.contains(ref)) {
          g_priorityPipelines.emplace_front(PendingPipeline{
              .hash = ref,
              .firstFrameUsed = it->second.firstFrameUsed,
              .create = it->second.create,
              .prewarmOnly = false,
              .pin = it->second.pin,
          });
          g_pendingPipelines.insert(ref);
          ++queuedPipelines;
          notifyWorker = true;
        }
      } else if (!it->second.warm) {
        pipeline = it->second.pipeline;
        found = true;
      }
    }
  }
  if (recreate) {
    auto rebuilt = recreate();
    {
      std::scoped_lock lock{g_pipelineMutex};
      if (const auto it = g_pipelines.find(ref); it != g_pipelines.end()) {
        if (!it->second.pipeline && rebuilt) {
          it->second.pipeline = std::move(rebuilt);
          it->second.usedByDraw = true;
          insert_live_lru_locked(ref, it->second);
          ++g_reloadedCount;
          evict_live_pipelines_locked(toRelease);
        } else if (rebuilt) {
          toRelease.push_back(std::move(rebuilt));
        }
        pipeline = it->second.pipeline;
        found = static_cast<bool>(pipeline);
      } else if (rebuilt) {
        toRelease.push_back(std::move(rebuilt));
      }
    }
    toRelease.clear();
  }
  if (notifyWorker) {
    g_pipelineCv.notify_all();
  }
  if (roomWrite != 0) {
    enqueue_pipeline_room_write(ref, roomWrite);
  }
  return found;
}

static bool wait_pipeline_impl(PipelineRef ref, wgpu::RenderPipeline& pipeline, bool fatalIfMissing,
                               bool persistentPass) {
  std::vector<wgpu::RenderPipeline> toRelease;
  std::unique_lock lock{g_pipelineMutex};
  if (g_skippedCrashPipelines.contains(ref)) {
    return false;
  }
  const auto hasLive = [ref] {
    const auto it = g_pipelines.find(ref);
    return it != g_pipelines.end() && static_cast<bool>(it->second.pipeline);
  };
  if (!hasLive() && g_pendingPipelines.contains(ref)) {
    ZoneScopedN("wait_pipeline");
    const auto finished = [ref, &hasLive] {
      return hasLive() || !g_pendingPipelines.contains(ref) || g_pipelineThreadEnd;
    };
    if (persistentPass) {
      if (promote_pending_pipeline_for_wait(ref)) {
        g_pipelineCv.notify_all();
      }
      // A persistent resolve is the last chance to produce its texture, so timing out here corrupts it
      // permanently. Only a pass marked requireReadyPipelines takes this path.
    }
    g_pipelineCv.wait(lock, finished);
  }
  auto it = g_pipelines.find(ref);
  if (const uint32_t roomWrite = note_bound_pipeline_room(ref, it != g_pipelines.end() ? &it->second : nullptr);
      roomWrite != 0) {
    enqueue_pipeline_room_write(ref, roomWrite);  // takes only the writer's mutex
  }
  if (it != g_pipelines.end() && !it->second.pipeline && it->second.warm && it->second.create) {
    NewPipelineCallback recreate = it->second.create;
    lock.unlock();
    auto rebuilt = recreate();
    lock.lock();
    it = g_pipelines.find(ref);
    if (it != g_pipelines.end()) {
      if (!it->second.pipeline && rebuilt) {
        it->second.pipeline = std::move(rebuilt);
        it->second.usedByDraw = true;
        insert_live_lru_locked(ref, it->second);
        ++g_reloadedCount;
        evict_live_pipelines_locked(toRelease);
      } else if (rebuilt) {
        toRelease.push_back(std::move(rebuilt));
      }
    } else if (rebuilt) {
      toRelease.push_back(std::move(rebuilt));
    }
  }
  if (it == g_pipelines.end()) {
    lock.unlock();
    toRelease.clear();
    if (fatalIfMissing) {
      Log.fatal("Pipeline 0x{:x} is unavailable at its ordered draw boundary", static_cast<uint64_t>(ref));
    }
    Log.error("Pipeline 0x{:x} is unavailable for a persistent resolve pass; dropping its draw",
              static_cast<uint64_t>(ref));
    return false;
  }
  if (it->second.pipeline) {
    it->second.usedByDraw = true;
    touch_live_lru_locked(it->second);
  }
  pipeline = it->second.pipeline;
  lock.unlock();
  toRelease.clear();
  return true;
}

bool wait_pipeline(PipelineRef ref, wgpu::RenderPipeline& pipeline) {
  return wait_pipeline_impl(ref, pipeline, true, false);
}

// Wait briefly for an unready pipeline (ported from SB3Utage 9213644): budget AURORA_PIPELINE_WAIT_MS
// (default 6 ms per 16 ms; 0 = immediate skip like legacy try_pipeline). After a 16 ms window with
// 8+ skipped draws, expands to AURORA_PIPELINE_BURST_MS (default 20 ms, 0 = off) for 1 s so scene
// transitions show their objects instead of dropping draws for frames.
bool wait_pipeline_briefly(PipelineRef ref, wgpu::RenderPipeline& pipeline) {
  static const auto budget = std::chrono::milliseconds([] {
    const char* env = std::getenv("AURORA_PIPELINE_WAIT_MS");
    return env != nullptr && env[0] != '\0' ? std::clamp(std::atoi(env), 0, 50) : 6;
  }());
  static const auto burstBudget = std::chrono::milliseconds([] {
    const char* env = std::getenv("AURORA_PIPELINE_BURST_MS");
    return env != nullptr && env[0] != '\0' ? std::clamp(std::atoi(env), 0, 50) : 20;
  }());
  if (try_pipeline(ref, pipeline)) {
    return true;
  }
  if (budget.count() <= 0) {
    return false;
  }
  static std::chrono::steady_clock::time_point s_window{};
  static std::chrono::nanoseconds s_left{};
  static uint32_t s_windowSkips = 0;
  static std::chrono::steady_clock::time_point s_burstUntil{};
  static uint32_t s_waited = 0, s_skipped = 0;
  static std::chrono::nanoseconds s_waitedFor{};
  static std::chrono::steady_clock::time_point s_logged = std::chrono::steady_clock::now();
  const auto note = [](bool ready, std::chrono::nanoseconds waited) {
    ++(ready ? s_waited : s_skipped);
    s_windowSkips += ready ? 0u : 1u;
    s_waitedFor += waited;
    const auto now = std::chrono::steady_clock::now();
    if (now - s_logged >= std::chrono::seconds(30)) {
      if (s_waited != 0 || s_skipped != 0) {
        Log.info("Pipelines: {} draws waited ({:.1f} ms), {} skipped (budget {} ms, burst {} ms)",
                 s_waited, static_cast<double>(s_waitedFor.count()) / 1e6, s_skipped, budget.count(),
                 burstBudget.count());
      }
      s_waited = s_skipped = 0;
      s_waitedFor = {};
      s_logged = now;
    }
  };
  const auto now = std::chrono::steady_clock::now();
  if (now - s_window >= std::chrono::milliseconds(16)) {
    if (s_windowSkips >= 8 && burstBudget > budget) {
      s_burstUntil = now + std::chrono::seconds(1);
    }
    s_windowSkips = 0;
    s_window = now;
    s_left = now < s_burstUntil ? burstBudget : budget;
  }
  if (s_left.count() <= 0) {
    note(false, {});
    return false;
  }
  bool ready = false;
  {
    std::unique_lock lock{g_pipelineMutex};
    if (g_skippedCrashPipelines.contains(ref)) {
      return false;
    }
    const auto hasLive = [ref] {
      const auto it = g_pipelines.find(ref);
      return it != g_pipelines.end() && static_cast<bool>(it->second.pipeline);
    };
    if (!hasLive() && g_pendingPipelines.contains(ref)) {
      if (promote_pending_pipeline_for_wait(ref)) {
        g_pipelineCv.notify_all();
      }
      g_pipelineCv.wait_for(lock, s_left, [ref, &hasLive] {
        return hasLive() || !g_pendingPipelines.contains(ref) || g_pipelineThreadEnd;
      });
    }
    if (const auto it = g_pipelines.find(ref); it != g_pipelines.end() && it->second.pipeline) {
      it->second.usedByDraw = true;
      touch_live_lru_locked(it->second);
      pipeline = it->second.pipeline;
      ready = true;
    }
  }
  const auto elapsed = std::chrono::steady_clock::now() - now;
  s_left = elapsed < s_left ? s_left - elapsed : std::chrono::nanoseconds{};
  note(ready, elapsed);
  return ready;
}

bool wait_pipeline_for_persistent_pass(PipelineRef ref, wgpu::RenderPipeline& pipeline) {
  return wait_pipeline_impl(ref, pipeline, false, true);
}

// A room became current: its recorded pipelines still in the prewarm go to the front of the background
// queue, keeping their order. Draws waiting on screen (the priority queue) still come first.
void set_pipeline_room(uint32_t room) {
  if (g_pipelineRoom.exchange(room, std::memory_order_relaxed) == room || room == 0) {
    return;
  }
  size_t known = 0;
  size_t moved = 0;
  size_t ready = 0;
  size_t waiting = 0;
  std::vector<wgpu::RenderPipeline> toRelease;
  {
    std::lock_guard guard{g_pipelineMutex};
    g_currentRoomSet.clear();
    const auto it = g_roomPipelines.find(room);
    if (it != g_roomPipelines.end()) {
      g_currentRoomSet.insert(it->second.begin(), it->second.end());
      known = it->second.size();
      waiting = g_backgroundPipelines.size();
      for (const PipelineRef hash : it->second) {
        ready += g_pipelines.contains(hash) ? 1 : 0;
      }
      if (ready < known && !g_backgroundPipelines.empty()) {
        std::deque<PendingPipeline> front;
        std::deque<PendingPipeline> rest;
        for (auto& pending : g_backgroundPipelines) {
          (g_currentRoomSet.contains(pending.hash) ? front : rest).emplace_back(std::move(pending));
        }
        moved = front.size();
        for (auto& pending : rest) {
          front.emplace_back(std::move(pending));
        }
        g_backgroundPipelines.swap(front);
      }
    }
    evict_live_pipelines_locked(toRelease);
  }
  toRelease.clear();
  if (moved != 0) {
    g_pipelineCv.notify_all();
  }
  // Only while the prewarm still runs (a room with everything ready has nothing to say).
  if (ready < known) {
    Log.info("room {:03X}: {} of its {} recorded pipelines ready, {} moved ahead of {} in the prewarm", room, ready,
             known, moved, waiting);
  }
}

bool get_room_pipeline_progress(uint32_t room, uint32_t* readyOut, uint32_t* totalOut) {
  uint32_t ready = 0;
  uint32_t total = 0;
  bool found = false;
  if (room != 0) {
    std::lock_guard guard{g_pipelineMutex};
    if (const auto it = g_roomPipelines.find(room); it != g_roomPipelines.end() && !it->second.empty()) {
      for (const PipelineRef hash : it->second) {
        if (g_pipelines.contains(hash)) {
          ++ready;
          ++total;
        } else if (g_pendingPipelines.contains(hash)) {
          ++total;
        }
      }
      found = total != 0;
    }
  }
  if (readyOut != nullptr) {
    *readyOut = ready;
  }
  if (totalOut != nullptr) {
    *totalOut = total;
  }
  return found;
}

} // namespace aurora::gfx

void aurora_set_skip_unready_pipelines(const bool enabled) { aurora::gfx::set_skip_unready_pipelines(enabled); }

bool aurora_get_skip_unready_pipelines() { return aurora::gfx::skip_unready_pipelines(); }

uint32_t aurora_get_queued_pipeline_count() { return aurora::gfx::queued_pipeline_count(); }

bool aurora_pipelines_compile_in_background() { return aurora::gfx::g_hasPipelineThread; }

void aurora_set_pipeline_room(const uint32_t room) { aurora::gfx::set_pipeline_room(room); }

bool aurora_get_room_pipeline_progress(const uint32_t room, uint32_t* readyOut, uint32_t* totalOut) {
  return aurora::gfx::get_room_pipeline_progress(room, readyOut, totalOut);
}

void aurora_set_pipeline_loading_boost(const bool enabled) {
  namespace gfx = aurora::gfx;
  if (gfx::g_loadingBoost.exchange(enabled, std::memory_order_relaxed) != enabled && enabled) {
    // Workers parked on the play-time cap re-check their slot.
    std::lock_guard lock{gfx::g_pipelineMutex};
    gfx::g_pipelineCv.notify_all();
  }
}
