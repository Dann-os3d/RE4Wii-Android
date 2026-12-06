#ifndef AURORA_AURORA_H
#define AURORA_AURORA_H

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>

extern "C" {
#else
#include "stdbool.h"
#include "stddef.h"
#include "stdint.h"
#endif

typedef enum {
  BACKEND_AUTO,
  BACKEND_D3D11,
  BACKEND_D3D12,
  BACKEND_METAL,
  BACKEND_VULKAN,
  BACKEND_OPENGL,
  BACKEND_OPENGLES,
  BACKEND_WEBGPU,
  BACKEND_NULL,
} AuroraBackend;

typedef enum {
  LOG_DEBUG,
  LOG_INFO,
  LOG_WARNING,
  LOG_ERROR,
  LOG_FATAL,
} AuroraLogLevel;

typedef enum {
  AURORA_DISPLAY_MODE_WINDOWED,
  AURORA_DISPLAY_MODE_BORDERLESS,
  AURORA_DISPLAY_MODE_EXCLUSIVE,
} AuroraDisplayMode;

typedef struct {
  int32_t x;
  int32_t y;
} AuroraWindowPos;

typedef struct {
  uint32_t width;
  uint32_t height;

  /**
   * Width of the main GX framebuffer.
   */
  uint32_t fb_width;

  /**
   * Height of the main GX framebuffer.
   */
  uint32_t fb_height;

  /**
   * The size of the framebuffer used to present to the operating system.
   * May differ from fb_width if Aurora is instructed to force an aspect ratio or resolution configuration.
   */
  uint32_t native_fb_width;

  /**
   * The size of the framebuffer used to present to the operating system.
   * May differ from fb_height if Aurora is instructed to force an aspect ratio or resolution configuration.
   */
  uint32_t native_fb_height;
  float scale;
} AuroraWindowSize;

typedef struct SDL_Window SDL_Window;
typedef struct AuroraEvent AuroraEvent;

typedef void (*AuroraLogCallback)(AuroraLogLevel level, const char* module, const char* message, unsigned int len);
typedef void (*AuroraImGuiInitCallback)(const AuroraWindowSize* size);

// GPU driver workarounds. AUTO picks them from the graphics adapter in use (see AuroraInfo.gpuName);
// ON and OFF force them, for a device the detection gets wrong.
typedef enum {
  AURORA_GPU_COMPAT_AUTO = 0,
  AURORA_GPU_COMPAT_ON = 1,
  AURORA_GPU_COMPAT_OFF = 2,
} AuroraGpuCompat;

typedef struct {
  const char* appName;
  const char* userPath;
  const char* cachePath;
  // Read-only application resources. Defaults to SDL_GetBasePath(), which is
  // where release builds place initial_pipeline_cache.db.
  const char* resourcesPath;
  AuroraBackend desiredBackend;
  uint32_t msaa;
  uint16_t maxTextureAnisotropy;
  // No vsync knob exists: the swapchain is always configured for a
  // non-blocking present mode (Immediate, else Mailbox). See best_present_mode.
  bool startFullscreen;
  bool allowJoystickBackgroundEvents;
  bool pauseOnFocusLost;
  bool allowTextureReplacements;
  bool allowTextureDumps;
  // Folder of the replacement textures (dumps go to its "Dump" subfolder). Null: <userPath>/texture_replacements
  // and <cachePath>/texture_dumps.
  const char* textureRoot;
  // Null: all of textureRoot is indexed. Otherwise the texture packs to use, one folder per line, the
  // first winning when two replace the same texture; "*" is the files directly in textureRoot.
  const char* texturePacks;
  // HD Textures (experimental): 0 off, 1 live (each texture the game uses is upscaled 2x on a
  // background thread and saved to <textureRoot>/HD-Cache, used from then on). Needs
  // allowTextureReplacements.
  uint8_t hdTextureMode;
  // Folder of the HD cache (null: <textureRoot>/HD-Cache). Indexed with the replacements.
  const char* hdCacheRoot;
  // Disk budget of HD-Cache in MB (0: 1024); no new textures are made once it is full.
  uint32_t hdCacheMegabytes;
  // Log the replacement name of each texture the game uses, once (for matching packs to the game).
  bool reportTextureKeys;
  bool disableCopyFilter;
  // When false, Aurora centers the first window. When true, windowPosX/Y are restored verbatim,
  // including negative coordinates on monitors left of or above the primary display.
  bool hasWindowPosition;
  int32_t windowPosX;
  int32_t windowPosY;
  uint32_t windowWidth;
  uint32_t windowHeight;
  void* iconRGBA8;
  uint32_t iconWidth;
  uint32_t iconHeight;
  AuroraLogCallback logCallback;
  AuroraLogLevel logLevel;
  AuroraImGuiInitCallback imGuiInitCallback;

  /*
   * The size of the GameCube's main memory, or MEM1 on the Wii.
   * Note that it will not be allocated at the exact 0x80000000 address, as that cannot be guaranteed.
   * This can be set to 0 to disable allocating this region.
   */
  uint32_t mem1Size;

  /*
   * The size of the GameCube's ARAM, or MEM2 on the Wii.
   * This can be set to 0 to disable allocating this region.
   */
  uint32_t mem2Size;

  // Optional directory for the portable GX pipeline database. When null, the
  // database is stored in cachePath with Dawn's machine-specific cache.
  const char* pipelineCachePath;

  AuroraGpuCompat gpuCompat;
} AuroraConfig;

typedef enum {
  AURORA_INITIALIZATION_SUCCESS = 0,
  AURORA_INITIALIZATION_GRAPHICS_UNAVAILABLE = 1,
} AuroraInitializationStatus;

typedef struct {
  AuroraBackend backend;
  const char* userPath;
  const char* cachePath;
  SDL_Window* window;
  AuroraWindowSize windowSize;
  AuroraInitializationStatus initializationStatus;
  // On failure, owned by SDL on the calling thread. Copy before another SDL call.
  const char* initializationError;
  // The graphics adapter ("Adreno (TM) 840") and whether the GPU driver workarounds are on.
  const char* gpuName;
  bool gpuCompatActive;
} AuroraInfo;

AuroraInfo aurora_initialize(int argc, char* argv[], const AuroraConfig* config);
void aurora_shutdown();
const AuroraEvent* aurora_update();
bool aurora_begin_frame();
void aurora_end_frame();
typedef void (*AuroraFrameWorkerWaitCallback)();
// Called from the producer thread at bounded intervals while Aurora waits for
// the asynchronous frame worker. The callback must not enter Aurora.
void aurora_set_frame_worker_wait_callback(AuroraFrameWorkerWaitCallback callback);
void aurora_wait_for_frame_worker();
bool aurora_wait_for_frame_worker_for(uint32_t timeoutMicros);
// Absolute schedule for the next sealed frame, on steady_clock: baseNanos anchors the group and
// intervalNanos is the period, so slot k of N+1 fires at base + k*interval/(N+1). Zeros clear it.
void aurora_set_present_schedule(uint64_t baseNanos, uint64_t intervalNanos);
// Requests that the next sealed interpolated frame emit only its native picture on this vsync so
// an ahead-of-real-time schedule drains one display refresh without burst-presenting.
void aurora_set_present_drain(bool drain);
// The game just read its controller (once per game frame). Each present then logs how old that read
// is ("input age", console.log every 5 s): the delay from input to picture after the read.
void aurora_note_input_sample();
// Reports whether the frame about to be sealed met its display boundary. Interpolation sizes its
// slot group from this, backing off after misses. Only paced presents may report.
void aurora_report_producer_paced(bool paced);
// Frameskip: 0 off, 1 auto (leave out the GPU work of the frame after one that missed its display
// boundary, never two in a row), 2 every other frame. The game's own frames still run in full; a
// skipped one is not drawn or presented, and the screen keeps the last picture. A frame whose EFB
// copies feed something new (a copy to a texture not copied the frame before, or a new copy texture)
// is always drawn, and so is every frame while interpolation inserts pictures.
void aurora_set_frameskip(int mode);
int aurora_get_frameskip(void);
// From the paced present: whether the frame about to be sealed missed its display boundary.
void aurora_report_frame_late(bool late);
// Frames left undrawn since start.
uint64_t aurora_skipped_frames_total(void);
// 60 FPS Lite: a 30 fps game gets one picture between two of its frames made by reprojection (the
// frame's 3D picture moved by half the camera's motion with its depth, then the frame's 2D drawn on
// top again) instead of redrawing the scene. Off by default; independent of the interpolation fps.
void aurora_set_frame_gen_lite(bool on);
bool aurora_get_frame_gen_lite(void);
// The display's vsync (steady_clock nanoseconds) and its period, as the platform reports them (Android:
// the Choreographer). The presenter keeps pictures on a steady rhythm of vsyncs with it. Any thread.
void aurora_note_display_vsync(int64_t vsyncNanos, int64_t periodNanos);
// Even frame pacing (the presenter's picture hold): a picture ready one vsync early against the steady
// rhythm waits that vsync. Smoother motion, up to one vsync more input latency. Off by default;
// AURORA_PICTURE_HOLD=1 turns it on at start. Any thread.
void aurora_set_picture_hold(bool on);
bool aurora_get_picture_hold(void);
// Present Every Refresh (recording / streaming): re-presents the last finished frame on display refreshes
// with no new game picture, keeping a steady 60 Hz swapchain stream for screen recorders. Off by default;
// AURORA_PRESENT_EVERY_REFRESH=1 turns it on at start. Any thread.
void aurora_set_present_every_refresh(bool on);
bool aurora_get_present_every_refresh(void);
// Menus, title, Load screen: 60 FPS Lite gives way to the full interpolation replay.
void aurora_set_frame_gen_lite_held(bool held);
void aurora_set_frame_interpolation_held(bool held);
// True while either 60 FPS mode inserts pictures (interpolation fps set, or Lite on).
bool aurora_frame_generation_active(void);
// The game's world-to-view camera matrix (GX Mtx, 3 rows of 4) for the frame being recorded, for
// 60 FPS Lite. A frame without one gets a repeated picture instead of a reprojected one.
void aurora_set_scene_view(const float view[12]);
// 60 FPS Lite totals since start: pictures reprojected, repeated (no camera, MSAA, ...), of which cuts.
void aurora_get_frame_gen_lite_stats(uint64_t* warped, uint64_t* repeated, uint64_t* cuts);
void aurora_request_frame_capture(uint32_t frame, const char* outputPath);
bool aurora_flush_efb_copies_to_ram();
bool aurora_flush_efb_copy_to_ram(void* dest);

void aurora_set_log_level(AuroraLogLevel level);
void aurora_set_pause_on_focus_lost(bool value);
void aurora_set_background_input(bool value);
void aurora_set_display_mode(AuroraDisplayMode mode);
AuroraDisplayMode aurora_get_display_mode();

typedef enum {
  AURORA_METALFX_DISABLED,
  AURORA_METALFX_UNSUPPORTED,
  AURORA_METALFX_NOT_UPSCALING,
  AURORA_METALFX_ACTIVE,
  AURORA_METALFX_ERROR,
} AuroraMetalFXStatus;

// Changes are consumed at the next sealed frame boundary. MetalFX only applies
// when both source dimensions are smaller than the aspect-fitted output.
void aurora_set_metalfx_spatial(bool enabled);
bool aurora_get_metalfx_spatial();
bool aurora_is_metalfx_spatial_supported();
AuroraMetalFXStatus aurora_get_metalfx_status();
// FSR1 when the game image is drawn larger than it was rendered, whenever MetalFX is not upscaling:
// 0 off, 1 light (bilinear + RCAS sharpen, one pass), 2 full (EASU upscale + RCAS).
void aurora_set_fsr(int mode);
int aurora_get_fsr();
// Texture Detail for mipmapped (3D world) textures: 0 as the game asks, 1 sharp (the Wii's mip
// level even when rendering below its resolution + 4x anisotropic), 2 sharpest (+ 16x anisotropic).
void aurora_set_texture_filter(int mode);
int aurora_get_texture_filter();

AuroraBackend aurora_get_backend();
const AuroraBackend* aurora_get_available_backends(size_t* count);

#ifdef __cplusplus
}
#endif

#endif
