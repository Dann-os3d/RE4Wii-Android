#ifndef AURORA_GFX_H
#define AURORA_GFX_H

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>

extern "C" {
#else
#include "stddef.h"
#include "stdint.h"
#endif

#ifndef NDEBUG
#define AURORA_GFX_DEBUG_GROUPS
#endif

void aurora_push_debug_group(const char* label);
void aurora_pop_debug_group();

typedef struct {
  uint32_t queuedPipelines;
  uint32_t createdPipelines;
  uint32_t drawCallCount;
  uint32_t mergedDrawCallCount;
  uint32_t lastVertSize;
  uint32_t lastUniformSize;
  uint32_t lastIndexSize;
  uint32_t lastStorageSize;
  uint32_t lastTextureUploadSize;
  uint32_t presentedFrameCount;
  uint32_t interpolatedFrameCount;
} AuroraStats;

typedef struct {
  uint64_t totalPresentCount;
  uint32_t sampleCount;
  double framesPerSecond;
  double averageFrameTimeMs;
  double p95FrameTimeMs;
  double jitterMs;
  // framesPerSecond with duplicated presentation slots scaled out, so this is the rate of frames
  // that carried new motion. Equal to framesPerSecond when every slot replayed real interpolation.
  double effectiveFramesPerSecond;
  // Longest gap between two frames with new motion in the last second (what a stutter feels like).
  double worstFrameTimeMs;
  // Presents with new motion since start (not duplicated slots), for exact rates over any window.
  uint64_t totalNewMotionCount;
} AuroraPresentTiming;

const AuroraStats* aurora_get_stats();
void aurora_get_present_timing(AuroraPresentTiming* timing);

// Frame worker totals since start: its cycles, its own time (seal, encode, submit, prepare), of which
// preparing the next frame (where a GPU that has fallen behind holds it), and the time the game
// thread spent waiting for it.
typedef struct {
  uint64_t cycles;
  uint64_t busyNanos;
  uint64_t prepareNanos;
  uint64_t producerWaitNanos;
  // GPU time of the presented frames and their count, from the Vulkan backend's timestamps (both 0
  // on Dawn or with AURORA_VK_GPU_TIMING=0).
  uint64_t gpuNanos;
  uint64_t gpuFrames;
  // Rendered frames the presenter threw away because Present() fell behind (any backend).
  uint64_t droppedPresents;
} AuroraFrameWorkerTotals;
void aurora_get_frame_worker_totals(AuroraFrameWorkerTotals* totals);

// Where the game's picture is on the surface: the EFB rectangle of the display copy (left, top,
// width, height, in the game's EFB units) and, for the last presented picture, its rectangle on the
// surface (left, top, width, height) and the surface's width and height, in pixels. Any thread.
void aurora_get_picture_map(float out[10]);
// One line: live host textures and the size of each texture cache.
void aurora_texture_memory_report(char* buffer, size_t size);

// Interpolation health: the per-frame fields describe the last sealed frame, the counters
// accumulate since it was configured. This answers "output FPS dropped but the game held 60".
typedef struct {
  uint32_t targetFps;          // configured target, 0 when interpolation is off
  uint32_t targetSamples;      // slots the pacing controller currently aims for
  uint32_t activeSamples;      // slots latched for the latest sealed frame
  uint32_t candidates;         // perspective draws in the latest sealed frame
  uint32_t matchable;          // candidates whose identity also existed last frame
  uint32_t matches;            // draws matched to the previous frame
  uint32_t eligible;           // latest frame inserted interpolated slots
  uint32_t replaySafe;         // latest frame could replay its command stream
  uint64_t framesSealed;
  uint64_t framesLowMatch;
  uint64_t framesReplayUnsafe;
  uint64_t slotReductions;
  uint64_t lateSealDrops;
  uint64_t blendDraws;         // in-between draws whose texture matrices, colours or lights moved and were blended
  uint64_t blendJumps;         // texture matrices or lights kept at the newer value (a wrap or a jump)
} AuroraFrameInterpolationDiagnostics;

void aurora_get_frame_interpolation_diagnostics(AuroraFrameInterpolationDiagnostics* diagnostics);

// Generates transform-interpolated perspective frames between consecutive logical frames, filling
// the period given to aurora_set_present_schedule (one retrace, or two for a 30 fps game).
// Supported targets are 0 (off), 60, 120, 180 and 240. Guest simulation and VI timing are unchanged.
void aurora_set_frame_interpolation_fps(uint32_t targetFps);
// V-Sync on (Fifo) or off (Immediate, else Mailbox); off by default.
void aurora_set_vsync(bool enabled);
bool aurora_get_vsync();
uint32_t aurora_get_frame_interpolation_fps();

// Newly encountered GX pipelines compile on the bounded worker queue. Draws whose pipeline is not
// ready are skipped rather than stalling submission, and pick it up once compilation finishes.
void aurora_set_skip_unready_pipelines(bool enabled);
bool aurora_get_skip_unready_pipelines();
uint32_t aurora_get_queued_pipeline_count();
// False where the GPU driver's pipeline cache is not kept between starts (Vulkan on PowerVR): every
// start compiles every pipeline again.
bool aurora_pipeline_cache_saved();
// False on OpenGL / OpenGL ES (and browser WebGPU): there is no compile worker, queued pipelines are
// built only at the end of a drawn frame, so nothing drains the queue while no frame is drawn.
bool aurora_pipelines_compile_in_background();
// While on, new pipelines compile on the whole worker pool instead of the play-time cap (a loading
// screen, where the game thread is waiting anyway).
void aurora_set_pipeline_loading_boost(bool enabled);
// True on an Imagination PowerVR GPU (any backend).
bool aurora_gpu_is_powervr();
// True on a PowerVR Rogue GPU (device name has "Rogue": GE8320, GM9446, ...), not B-Series (BXM).
bool aurora_gpu_is_powervr_rogue();
// True on PowerVR B-Series (Vulkan 1.1/1.2) where boot prewarm is skipped and crashed pipelines
// are never rebuilt (ported from SB3Utage 32757c8/e26e64b/93f3a69).
bool aurora_no_background_pipeline_builds();
// True once the GPU driver ran out of memory making a pipeline (Vulkan backend): the boot prewarm and
// shader wait stop, and the game goes on with that pipeline's draws skipped.
bool aurora_pipelines_out_of_memory();
// The game's current room (0: none). Pipelines drawn while a room is current are recorded with it in
// the pipeline cache; when a room becomes current, the cached pipelines recorded with it that are still
// waiting in the boot prewarm move to the front of the compile queue, so a room's own shaders come first
// when the prewarm has not finished (no shader wait: PowerVR, OpenGL, or Wait for shaders off).
void aurora_set_pipeline_room(uint32_t room);
// Recorded pipelines for `room` (from pipeline_rooms): writes how many are ready and how many are
// recorded and present in the cache or compile queue. Returns false if the room has none recorded.
bool aurora_get_room_pipeline_progress(uint32_t room, uint32_t* readyOut, uint32_t* totalOut);

// Controls whether display copies bypass the Wii's vertical copy filter.
void aurora_set_disable_copy_filter(bool disabled);
bool aurora_get_disable_copy_filter();
// Settings > Performance > Fog: 0 Full (original), 1 Light (softer GX fog, no fog/dust Esp sheets),
// 2 Off (no GX fog and no fog/dust Esp sheets, like Dolphin's Disable Fog).
void aurora_set_fog_level(int level);
int aurora_get_fog_level();
void aurora_set_disable_fog(bool disabled);
bool aurora_get_disable_fog();
// Settings > Performance > Reduce Effects (Experimental): skip additive 3D effect draws.
void aurora_set_reduce_effects(bool on);
bool aurora_get_reduce_effects();
// Draws every effect while true, whatever Reduce Effects says (rooms whose puzzles are effects).
void aurora_set_reduce_effects_paused(bool paused);
// Logs every GX draw of one frame ([drawtrace] lines), `delayFrames` displayed frames from now.
// Only while PowerVR diagnostics are on (AURORA_PVR_DIAG, see webgpu/gpu.hpp).
void aurora_request_draw_trace(uint32_t delayFrames);

// Guest-RAM write tracking. `generation` changes whenever guest RAM covering a host range was
// written (or returns AURORA_GUEST_WRITE_UNTRACKED); `notify` reports writes aurora made itself.
#define AURORA_GUEST_WRITE_UNTRACKED UINT64_MAX
typedef uint64_t (*AuroraGuestWriteGenerationCallback)(const void* hostPtr, size_t size);
typedef void (*AuroraGuestWriteNotifyCallback)(const void* hostPtr, size_t size);
void aurora_set_guest_write_hooks(AuroraGuestWriteGenerationCallback generation,
                                  AuroraGuestWriteNotifyCallback notify);

#ifdef __cplusplus
}
#endif

#endif
