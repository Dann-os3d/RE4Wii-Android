// android_bridge.cpp - JNI entry points the Android app (com.shiinobu.re4) calls into libmain.so.
#if defined(__ANDROID__)

#include <aurora/aurora.h>
#include <aurora/gfx.h>

#include "cheats.h"
#include "custom_cheats.h"
#include "game_tweaks.h"
#include "gecko/gecko_gate.h"
#include "macro/macro_gate.h"
#include "macro/macro_player.h"
#include "remake_gate.h"
#include "minimap.h"
#include "crosshair.h"
#include "cpu_boost.h"
#include "display_settings.h"
#include "hle_stubs.h"
#include "host_suspend.h"
#include "graphics_info.h"
#include "runtime_config.h"
#include "settings_overlay.h"
#include "system_stats.h"
#include "thermal.h"
#include "keybinds.h"
#include "virtual_remote.h"

#include "netplay/net_socket.h"
#include "netplay_session.h"
#include "netplay_start.h"
#include "netplay_ui.h"

#include <SDL3/SDL_system.h>
#include <jni.h>

#include <atomic>
#include <cstdio>

namespace ShaderWait {  // main.cpp
extern std::atomic<uint32_t> g_state;
extern std::atomic<uint32_t> g_total;
extern std::atomic<uint32_t> g_remaining;
}

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

namespace AndroidBridge {

// Network play: ask the activity to start the game again in a fresh process (GameActivity
// .restartForSession), then park this thread until Android ends the process.
bool RestartGame() {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (env == nullptr || activity == nullptr) {
        return false;
    }
    jclass type = env->GetObjectClass(activity);
    jmethodID restart = type != nullptr ? env->GetMethodID(type, "restartForSession", "()V") : nullptr;
    if (restart == nullptr) {
        env->ExceptionClear();
        return false;
    }
    env->CallVoidMethod(activity, restart);
    env->DeleteLocalRef(activity);
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

} // namespace AndroidBridge

extern "C" {

uint32_t WPAD_HLE_GetRumbleState();

// GameActivity.nativeSetTouchState: the on-screen Classic Controller buttons
// (VirtualRemote::TouchButton bits) for player 1. Called from the UI thread on every change.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetTouchState(JNIEnv*, jclass, jint buttons)
{
    VirtualRemote::SetTouchState(static_cast<uint32_t>(buttons));
}

// GameActivity.nativeButtonsPad: a gamepad key of a pad Android lists only as buttons
// (VirtualRemote::SetButtonsPad); `name` is the device's name.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeButtonsPad(JNIEnv* env, jclass, jint sdlButton,
                                                                          jboolean down, jstring name)
{
    const char* text = name != nullptr ? env->GetStringUTFChars(name, nullptr) : nullptr;
    VirtualRemote::SetButtonsPad(sdlButton, down == JNI_TRUE, text);
    if (text != nullptr) env->ReleaseStringUTFChars(name, text);
}

// GameActivity.nativeSetTouchSticks: the on-screen sticks, -1..1 with +y up.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetTouchSticks(
    JNIEnv*, jclass, jfloat leftX, jfloat leftY, jfloat rightX, jfloat rightY)
{
    VirtualRemote::SetTouchSticks(leftX, leftY, rightX, rightY);
}

// GameActivity.nativeSetMacroEnabled: Settings > Controls > Macro Buttons gate (default Off).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetMacroEnabled(JNIEnv*, jclass, jboolean on)
{
    Macro::SetSetting(on == JNI_TRUE);
}

// GameActivity.nativeSetMacros: JSON definition of up to 12 macros (Macro::SetMacrosJson).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetMacros(JNIEnv* env, jclass, jstring json)
{
    const char* text = json != nullptr ? env->GetStringUTFChars(json, nullptr) : nullptr;
    Macro::SetMacrosJson(text != nullptr ? text : "");
    if (text != nullptr) env->ReleaseStringUTFChars(json, text);
}

// GameActivity.nativeMacroButton: macro button press/release (id 0..11, or < 0 to stop all).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeMacroButton(JNIEnv*, jclass, jint id, jboolean down)
{
    Macro::SetButtonState(static_cast<int>(id), down == JNI_TRUE);
}

// GameActivity.nativeActiveMacro: currently active macro id (0..11) or -1.
JNIEXPORT jint JNICALL Java_com_shiinobu_re4_GameActivity_nativeActiveMacro(JNIEnv*, jclass)
{
    return static_cast<jint>(Macro::ActiveMacroId());
}

// GameActivity.nativeSetGyroAim: gyro aiming tilt (-1..1, +y up), gated natively on aiming from any source.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetGyroAim(JNIEnv*, jclass, jfloat x, jfloat y)
{
    VirtualRemote::SetGyroAim(x, y);
}

// GameActivity.nativeTouchLook: Touch camera, Swipe (GameTweaks::TouchLook).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeTouchLook(JNIEnv*, jclass, jfloat yawDelta,
                                                                          jfloat lookUp, jboolean held)
{
    GameTweaks::TouchLook(yawDelta, lookUp, held == JNI_TRUE);
}

// GameActivity.nativeTouchAimDelta: direct touch aim deltas (GameTweaks::TouchAimDelta).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeTouchAimDelta(JNIEnv*, jclass, jfloat yawDelta,
                                                                              jfloat pitchDelta)
{
    GameTweaks::TouchAimDelta(yawDelta, pitchDelta);
}

// GameActivity.nativeApplyDisplaySettings: the Display menu. The aspect (0 original 4:3, 1 16:9,
// 2 fill the screen) and the render scale (480 lines per 1x) apply at the next frame; 4:3 versus a
// widescreen mode only at the next start, since the game reads it at boot.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeApplyDisplaySettings(
    JNIEnv*, jclass, jint aspect, jfloat renderScale, jboolean showFps, jboolean dynamicResolution,
    jint overlayItems, jboolean frameGraph, jboolean thermalControl, jint textureFilter, jboolean pictureHold)
{
    aurora_set_texture_filter(static_cast<int>(textureFilter));
    aurora_set_picture_hold(pictureHold == JNI_TRUE);
    Thermal::SetEnabled(thermalControl == JNI_TRUE);
    settings_overlay::SetOverlayItems(static_cast<uint32_t>(overlayItems));
    settings_overlay::SetFrameGraph(frameGraph == JNI_TRUE);
    // Through the settings overlay, so the game's own settings window shows the same choice. A scale
    // of 0 is "match the screen".
    // 2 Fill Screen (the letterbox bars removed), 3 Fill Screen with the game's bars, 4 4:3 Full Screen
    // (the 4:3 picture stretched to the screen). 16:9 (1) crops the bars too: the Wii's 16:9 output only
    // widens the 4:3 frame, whose 3D is a 16:9 band (rows 56-392), so the band showed at 2.37:1, wide
    // and flat (GitHub issue #3). Cropped, the band fills a 16:9 picture at its own shape (Windows
    // capture: the HUD's ammo ring round again), bars only at the sides.
    GameTweaks::SetRemoveBars(aspect == 1 || aspect == 2 || aspect < 0 || aspect > 4);
    DisplaySettings::SetStretch43(aspect == 4);
    settings_overlay::SetAspect(aspect == 4 ? DisplaySettings::kAspect4x3
                                : aspect < 0 || aspect > 1 ? DisplaySettings::kAspectFill
                                                           : static_cast<int32_t>(aspect));
    settings_overlay::SetRenderScale(renderScale >= 0.0f ? renderScale : 1.0f);
    settings_overlay::SetShowFps(showFps == JNI_TRUE);
    DisplaySettings::SetDynamicResolution(dynamicResolution == JNI_TRUE);
}

// GameActivity.nativeApplyLiveSettings: settings the in-game menu changes while playing. Upscaler
// 0 off, 1 FSR Light, 2 FSR Full, 3 SGSR.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeApplyLiveSettings(
    JNIEnv*, jclass, jint upscaler)
{
    if (upscaler >= 0 && upscaler <= 3 && aurora_get_fsr() != upscaler) {
        aurora_set_fsr(static_cast<int>(upscaler));
        RuntimeConfigFile::SetFsr(aurora_get_fsr());
    }
}

// GameActivity.nativeSetSustained: Settings > Performance > Sustained Performance while playing. On
// the CPU boost lets go (cpu_boost.cpp); the window's own mode is set by the activity.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetSustained(JNIEnv*, jclass, jboolean on)
{
    CpuBoost::SetEnabled(on != JNI_TRUE);
}

// GameActivity.nativeSetVSync: Settings > Performance > VSync while playing (the next present).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetVSync(JNIEnv*, jclass, jboolean on)
{
    if (settings_overlay::VSync() != (on == JNI_TRUE)) settings_overlay::SetVSync(on == JNI_TRUE);
}

// GameActivity.nativeSetRealWidescreen: Settings > Display > Real Widescreen (Fill mode Hor+).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetRealWidescreen(JNIEnv*, jclass, jboolean on)
{
    DisplaySettings::SetRealWidescreen(on == JNI_TRUE);
}

// GameActivity.nativeApplyCheats: Settings > Cheats (cheats.h). A Once request applies at the next frame.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeApplyCheats(JNIEnv*, jclass, jboolean unlockAll,
                                                      jboolean infiniteHealth, jboolean infiniteAmmo,
                                                      jboolean specialWeapons, jboolean maxMoney,
                                                      jboolean autoAim, jboolean autoQte, jboolean itemStack,
                                                      jint playAs, jboolean biggestCase,
                                                      jboolean oneShotKills, jboolean steadyAim)
{
    Cheats::SetFromLauncher(unlockAll == JNI_TRUE, infiniteHealth == JNI_TRUE, infiniteAmmo == JNI_TRUE,
                            specialWeapons == JNI_TRUE, maxMoney == JNI_TRUE, autoAim == JNI_TRUE,
                            autoQte == JNI_TRUE, itemStack == JNI_TRUE, playAs,
                            biggestCase == JNI_TRUE, oneShotKills == JNI_TRUE, steadyAim == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_com_shiinobu_re4_GameActivity_nativeSetAutoAimOptions(JNIEnv*, jclass, jint part, jint mode)
{
    Cheats::SetAutoAimOptions(part, mode);
}

// GameActivity.nativeRoomJump: Developer > Stage Select (game_tweaks.cpp RequestRoomJump).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeRoomJump(JNIEnv*, jclass, jint room, jint point,
                                                                         jfloat x, jfloat y, jfloat z, jfloat angle)
{
    GameTweaks::RequestRoomJump(static_cast<uint16_t>(room), static_cast<uint8_t>(point), x, y, z, angle);
}

// GameActivity.nativeAimReversed: the game's Aim option (GameTweaks::AimReversed).
JNIEXPORT jboolean JNICALL Java_com_shiinobu_re4_GameActivity_nativeAimReversed(JNIEnv*, jclass)
{
    return GameTweaks::AimReversed() ? JNI_TRUE : JNI_FALSE;
}

// GameActivity.nativeSetFogLevel: Settings > Performance > Fog (0 Full, 1 Light, 2 Off; aurora gx.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetFogLevel(JNIEnv*, jclass, jint level)
{
    aurora_set_fog_level(static_cast<int>(level));
}

// GameActivity.nativeSetDisableFog: legacy bridge wrapper (aurora gx.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetDisableFog(JNIEnv*, jclass, jboolean disabled)
{
    aurora_set_disable_fog(disabled == JNI_TRUE);
}

// GameActivity.nativeSetBrightness: Settings > Display > Brightness (game_tweaks.cpp), -50..50.
// GameActivity.nativeSetMinimap: Settings > Minimap (minimap.cpp): Minimap::Flags bits, its size in percent
// of the screen's height, corner, zoom 0..2 and opacity in percent.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetMinimap(
    JNIEnv*, jclass, jint flags, jint sizePercent, jint corner, jint zoom, jint opacityPercent)
{
    Minimap::Configure(static_cast<uint32_t>(flags), sizePercent, corner, zoom, opacityPercent);
}

// GameActivity.nativeSetCrosshair: Settings > Display > Crosshair (crosshair.cpp): 0 off, 1 "+", 2 dot,
// and its size in percent (50..200).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetCrosshair(JNIEnv*, jclass, jint style,
                                                                              jint sizePercent)
{
    Crosshair::Configure(style, sizePercent);
}

JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetBrightness(JNIEnv*, jclass, jint offset)
{
    GameTweaks::SetBrightness(static_cast<int>(offset));
}

// GameActivity.nativeSetReduceEffects: Settings > Performance > Reduce Effects (aurora command_processor.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetReduceEffects(JNIEnv*, jclass, jboolean on)
{
    aurora_set_reduce_effects(on == JNI_TRUE);
}

// GameActivity.nativeSetReduceScreenFilters: Settings > Performance > Reduce Screen Filters (game_tweaks.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetReduceScreenFilters(JNIEnv*, jclass, jboolean on)
{
    GameTweaks::SetSkippedScreenFilters(on == JNI_TRUE ? GameTweaks::kReducedScreenFilters : 0u);
}

// GameActivity.nativeSetReduceShadows: Settings > Performance > Reduce Shadows (game_tweaks.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetReduceShadows(JNIEnv*, jclass, jboolean on)
{
    GameTweaks::SetReduceShadows(on == JNI_TRUE);
}

// GameActivity.nativeSetDrawDistance: Settings > Effects > Draw Distance (game_tweaks.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetDrawDistance(JNIEnv*, jclass, jfloat scale)
{
    GameTweaks::SetDrawDistance(scale);
}

// GameActivity.nativeShaderWait: the shader wait's progress (main.cpp ShaderWait):
// {state 0 not started / 1 waiting / 2 game running, shaders done, shaders in all}.
JNIEXPORT jintArray JNICALL Java_com_shiinobu_re4_GameActivity_nativeShaderWait(JNIEnv* env, jclass)
{
    const uint32_t total = ShaderWait::g_total.load(std::memory_order_relaxed);
    const uint32_t remaining = ShaderWait::g_remaining.load(std::memory_order_relaxed);
    const jint values[3] = {static_cast<jint>(ShaderWait::g_state.load(std::memory_order_acquire)),
                            static_cast<jint>(total > remaining ? total - remaining : 0), static_cast<jint>(total)};
    jintArray out = env->NewIntArray(3);
    if (out != nullptr) env->SetIntArrayRegion(out, 0, 3, values);
    return out;
}

// GameActivity.nativeSetFrameskip: Settings > Performance > Frameskip (0 off, 1 auto, 2 every other
// frame; aurora_set_frameskip).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetFrameskip(JNIEnv*, jclass, jint mode)
{
    aurora_set_frameskip(static_cast<int>(mode));
}

// GameActivity.nativeSetLaserColor: Settings > Display > Laser Color (game_tweaks.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetLaserColor(JNIEnv*, jclass, jint preset)
{
    GameTweaks::SetLaserColor(static_cast<int>(preset));
}

// GameActivity.nativeSetCameraDistance: Settings > Display > Camera Distance (game_tweaks.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetCameraDistance(JNIEnv*, jclass, jfloat distance)
{
    GameTweaks::SetCameraDistance(static_cast<float>(distance));
}

// GameActivity.nativeSetRemakeFeatures: Settings > Mods > RE4 Remake Features (0 Auto, 1 Off; remake_gate.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetRemakeFeatures(JNIEnv*, jclass, jint mode)
{
    Remake::SetSetting(static_cast<int>(mode));
}

// GameActivity.nativeSetQuickSlots: Settings > Mods > Quick Slots (Off/On without mods; remake_gate.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetQuickSlots(JNIEnv*, jclass, jboolean on)
{
    Remake::SetQuickSlotsSetting(on == JNI_TRUE);
}

// GameActivity.nativeSetGeckoAsm: Settings > Cheats > Custom Codes > Gecko ASM Codes (gecko_gate.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetGeckoAsm(JNIEnv*, jclass, jboolean on)
{
    Gecko::SetAsmSetting(on == JNI_TRUE);
    CustomCheats::OnGeckoAsmChanged();
}

// GameActivity.nativeSetSpeedrunMode: Settings > Speedrun > Speedrun Mode (game_tweaks.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetSpeedrunMode(JNIEnv*, jclass, jboolean on)
{
    GameTweaks::SetSpeedrunMode(on == JNI_TRUE);
}

// GameActivity.nativeSetSpeedrunOverlay: Settings > Speedrun (corner, size %, background %, kSpeedrunShow* bits).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetSpeedrunOverlay(JNIEnv*, jclass, jint corner,
                                                                                   jint sizePercent,
                                                                                   jint opacityPercent, jint shows)
{
    GameTweaks::SpeedrunOverlay overlay = GameTweaks::SpeedrunOverlaySettings();
    overlay.corner = corner;
    overlay.sizePercent = sizePercent;
    overlay.opacityPercent = opacityPercent;
    overlay.shows = static_cast<uint32_t>(shows);
    GameTweaks::SetSpeedrunOverlay(overlay);
}

// GameActivity.nativeSetSpeedrunRules: Settings > Speedrun (kSpeedrunPause* bits, kSpeedrunStart* mode).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetSpeedrunRules(JNIEnv*, jclass, jint pauses,
                                                                                 jint startMode)
{
    GameTweaks::SetSpeedrunRules(static_cast<uint32_t>(pauses), static_cast<int>(startMode));
}

// GameActivity.nativeSetAutoRun: Settings > Controls > Auto Run (game_tweaks.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetAutoRun(JNIEnv*, jclass, jboolean on)
{
    GameTweaks::SetAutoRun(on == JNI_TRUE);
}

// GameActivity.nativeSetToggleAim: Settings > Controls > Toggle Aim (virtual_remote.cpp).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetToggleAim(JNIEnv*, jclass, jboolean on)
{
    GameTweaks::SetToggleAim(on == JNI_TRUE);
}

// GameActivity.nativeSetControlOptions: Settings > Controls, the gamepad and Toggle Run (virtual_remote.h).
// The mouse is F10's (settings_overlay.cpp, Config.toml [game]).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetControlOptions(JNIEnv*, jclass, jboolean alternate,
                                                                                jboolean swapFace, jint deadZone,
                                                                                jint range, jboolean toggleRun)
{
    VirtualRemote::SetPadOptions(alternate == JNI_TRUE, swapFace == JNI_TRUE, deadZone, range);
    VirtualRemote::SetToggleRun(toggleRun == JNI_TRUE);
}

// GameActivity.nativeSetStickOptions: Settings > Controls > Swap Sticks, Invert Camera Y, Right Stick Axes
// (StickAxes.java turns the pick into SDL's axis numbers for the connected gamepad).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetStickOptions(JNIEnv*, jclass, jboolean swapSticks,
                                                                              jboolean invertRightY, jint rightAxisX,
                                                                              jint rightAxisY)
{
    VirtualRemote::SetStickOptions(swapSticks == JNI_TRUE, invertRightY == JNI_TRUE, rightAxisX, rightAxisY);
}

// GameActivity.nativeImportKeyboardMouse: once, the app's old Settings > Controls keyboard / mouse rows into
// Config.toml, where F10 keeps them now (settings_overlay.h ImportKeyboardMouse).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeImportKeyboardMouse(
    JNIEnv* env, jclass, jstring keys, jfloat keyboardCamera, jfloat keyboardAim, jboolean keyboardInvertCameraY,
    jboolean mouseAim, jfloat mouseCamera, jfloat mouseAimSensitivity, jboolean mouseInvertCameraY,
    jboolean mouseInvertAimY, jboolean mouseCameraLocked)
{
    settings_overlay::KeyboardMouseImport values;
    const char* text = keys != nullptr ? env->GetStringUTFChars(keys, nullptr) : nullptr;
    values.keys = text != nullptr ? text : "";
    if (text != nullptr) {
        env->ReleaseStringUTFChars(keys, text);
    }
    values.keyboardCamera = static_cast<float>(keyboardCamera);
    values.keyboardAim = static_cast<float>(keyboardAim);
    values.keyboardInvertCameraY = keyboardInvertCameraY == JNI_TRUE;
    values.mouseAim = mouseAim == JNI_TRUE;
    values.mouseCamera = static_cast<float>(mouseCamera);
    values.mouseAimSensitivity = static_cast<float>(mouseAimSensitivity);
    values.mouseInvertCameraY = mouseInvertCameraY == JNI_TRUE;
    values.mouseInvertAimY = mouseInvertAimY == JNI_TRUE;
    values.mouseCameraLocked = mouseCameraLocked == JNI_TRUE;
    settings_overlay::ImportKeyboardMouse(values);
}

// GameActivity.nativeF10Open: the F10 window is up; the app then passes touches and the mouse to it.
JNIEXPORT jboolean JNICALL Java_com_shiinobu_re4_GameActivity_nativeF10Open(JNIEnv*, jclass)
{
    return settings_overlay::OverlayOpen() ? JNI_TRUE : JNI_FALSE;
}

// GameActivity.nativeF10Page: the tab and sub-tab F10 opens on next (e.g. Controls=3, Gamepad=2 / KB&M=3).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeF10Page(JNIEnv*, jclass, jint tab, jint subTab)
{
    settings_overlay::RequestPage(tab, subTab);
}

// GameActivity.nativeSetAppOptions: Android AppSettings mirror ("k=v|k=v") for F10's app-owned rows.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetAppOptions(JNIEnv* env, jclass, jstring entries)
{
    if (env == nullptr || entries == nullptr) return;
    const char* text = env->GetStringUTFChars(entries, nullptr);
    if (text != nullptr) {
        settings_overlay::SetAppOptions(text);
        env->ReleaseStringUTFChars(entries, text);
    }
}

// GameActivity.nativeTakeAppOptions: pending F10 edits ("k=v|k=v") for Java to persist and apply, else null.
JNIEXPORT jstring JNICALL Java_com_shiinobu_re4_GameActivity_nativeTakeAppOptions(JNIEnv* env, jclass)
{
    const std::string out = settings_overlay::TakeAppOptions();
    if (out.empty()) return nullptr;
    return env->NewStringUTF(out.c_str());
}

// GameActivity.nativeTakeOpenPhoneSettings: true once after F10's System > Phone Settings button is pressed.
JNIEXPORT jboolean JNICALL Java_com_shiinobu_re4_GameActivity_nativeTakeOpenPhoneSettings(JNIEnv*, jclass)
{
    return settings_overlay::TakeOpenPhoneSettings() ? JNI_TRUE : JNI_FALSE;
}

// GameActivity.nativeReloadCustomCheats: re-reads GeckoCodes/RB4E08.ini after the Android UI edits it.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeReloadCustomCheats(JNIEnv*, jclass)
{
    CustomCheats::RequestReload();
}

// GameActivity.nativeMouseAim: F10's Mouse Aim (the app lets the mouse through to the game while it is on).
JNIEXPORT jboolean JNICALL Java_com_shiinobu_re4_GameActivity_nativeMouseAim(JNIEnv*, jclass)
{
    return VirtualRemote::MouseAimEnabled() ? JNI_TRUE : JNI_FALSE;
}

// GameActivity.nativeQteTap: a tap on the picture answers the quick-time prompt on screen.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeQteTap(JNIEnv*, jclass)
{
    VirtualRemote::TapQte();
}

// GameActivity.nativeSetEasyQte: Settings > Controls > Easy QTE (pref tap_qte).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetEasyQte(JNIEnv*, jclass, jboolean on)
{
    VirtualRemote::SetEasyQte(on != JNI_FALSE);
}

// GameActivity.nativeKnifeSwipe: Knife by Swipe (+1 high, -1 low, 0 straight).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeKnifeSwipe(JNIEnv*, jclass, jint dir)
{
    VirtualRemote::KnifeSwipe(dir);
}

// GameActivity.nativeAimLatched: what Toggle Aim / Toggle Run hold now (1 L, 2 R, 4 B), for the touch controls.
JNIEXPORT jint JNICALL Java_com_shiinobu_re4_GameActivity_nativeAimLatched(JNIEnv*, jclass)
{
    return static_cast<jint>(VirtualRemote::AimLatched());
}

// GameActivity.nativeSetAimSensitivity: Settings > Controls > Aim Sensitivity (legacy wrapper).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetAimSensitivity(JNIEnv*, jclass, jfloat scale)
{
    GameTweaks::SetAimSensitivity(static_cast<float>(scale));
}

// GameActivity.nativeSetGamepadSensitivity: Settings > Controls > Gamepad camera / aim sensitivity and
// Invert Aim Y (virtual_remote.h). Keyboard and mouse ones are F10's.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetGamepadSensitivity(JNIEnv*, jclass, jfloat camera,
                                                                                     jfloat aim, jboolean invertAimY)
{
    VirtualRemote::SetGamepadSensitivity(static_cast<float>(camera), static_cast<float>(aim),
                                         invertAimY == JNI_TRUE);
}

// GameActivity.nativeSetGamepadCamera: Settings > Controls > Gamepad Camera (Free / Locked).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetGamepadCamera(JNIEnv*, jclass, jboolean locked)
{
    VirtualRemote::SetGamepadCameraLocked(locked == JNI_TRUE);
}

// GameActivity.nativeSetLeftStickAxes: Gamepad Buttons > Move (Left Stick), SDL joystick axis numbers or -1.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetLeftStickAxes(JNIEnv*, jclass, jint axisX, jint axisY)
{
    VirtualRemote::SetLeftStickAxes(axisX, axisY);
}

// GameActivity.nativeSetGamepadMap: Settings > Controls > Gamepad Buttons (virtual_remote.h).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetGamepadMap(JNIEnv* env, jclass, jstring map)
{
    const char* text = map != nullptr ? env->GetStringUTFChars(map, nullptr) : nullptr;
    VirtualRemote::SetGamepadMap(text != nullptr ? text : "");
    if (text != nullptr) {
        env->ReleaseStringUTFChars(map, text);
    }
}

JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetBattery(JNIEnv*, jclass, jint percent,
                                                                            jfloat tempC)
{
    SetHostBattery(percent, tempC);
}

// GameActivity.nativeGraphicsInfo: the GPU the game is drawing with and whether the GPU
// compatibility fixes are on, as "<name>\n<1|0>"; empty until the renderer has started.
JNIEXPORT jstring JNICALL Java_com_shiinobu_re4_GameActivity_nativeGraphicsInfo(JNIEnv* env, jclass)
{
    const std::string name = GraphicsInfo::Name();
    if (name.empty()) {
        return env->NewStringUTF("");
    }
    const std::string info = name + "\n" + (GraphicsInfo::CompatActive() ? "1" : "0");
    return env->NewStringUTF(info.c_str());
}

// GameActivity.nativeSetDeviceName: what this phone is called in room lists.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetDeviceName(JNIEnv* env, jclass, jstring name)
{
    if (name == nullptr) {
        return;
    }
    const char* utf8 = env->GetStringUTFChars(name, nullptr);
    if (utf8 != nullptr) {
        Netplay::SetDeviceName(utf8);
        env->ReleaseStringUTFChars(name, utf8);
    }
}

// GameActivity.nativeSessionActive: whether this run is a LAN session (the menu offers to leave it).
JNIEXPORT jboolean JNICALL Java_com_shiinobu_re4_GameActivity_nativeSessionActive(JNIEnv*, jclass)
{
    return NetplaySession::Active() ? JNI_TRUE : JNI_FALSE;
}

// GameActivity.nativePrepareToLeave: the menu's "Leave LAN game", before the app restarts the game.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativePrepareToLeave(JNIEnv*, jclass)
{
    NetplayStart::PrepareToLeave();
}

// GameActivity.nativeTap: a tap on the game's menus, as fractions of the screen (netplay_ui.h).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativePointer(JNIEnv*, jclass, jfloat x, jfloat y,
                                                                      jboolean held)
{
    NetplayUi::Pointer(x, y, held != JNI_FALSE);
}

JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeTap(JNIEnv*, jclass, jfloat x, jfloat y)
{
    NetplayUi::Tap(x, y);
}

// GameActivity.nativeTakeSettings: {render scale, show FPS 1/0, aspect, spinning coins 1/0, frame graph 1/0,
// V-Sync 1/0} when the game's settings
// window changed them since the last call, else null; the app saves them for the next start.
JNIEXPORT jfloatArray JNICALL Java_com_shiinobu_re4_GameActivity_nativeTakeSettings(JNIEnv* env, jclass)
{
    float scale = 1.0f;
    bool showFps = false;
    int aspect = DisplaySettings::kAspectFill;
    bool spinningCoins = true;
    bool frameGraph = false;
    bool vsync = false;
    if (!NetplayUi::TakeSettingsChange(scale, showFps, aspect, spinningCoins, frameGraph, vsync)) {
        return nullptr;
    }
    jfloatArray result = env->NewFloatArray(6);
    const jfloat values[6] = {scale, showFps ? 1.0f : 0.0f, static_cast<jfloat>(aspect), spinningCoins ? 1.0f : 0.0f,
                              frameGraph ? 1.0f : 0.0f, vsync ? 1.0f : 0.0f};
    env->SetFloatArrayRegion(result, 0, 6, values);
    return result;
}

// GameActivity.nativeTapScreen: whether a menu that taps drive is up (the app hides its remote).
JNIEXPORT jboolean JNICALL Java_com_shiinobu_re4_GameActivity_nativeTapScreen(JNIEnv*, jclass)
{
    return NetplayUi::TapScreenUp() ? JNI_TRUE : JNI_FALSE;
}

// GameActivity.nativeSetBackground: the app left the screen (true) or came back (false). Leaving, the
// game writes a backup Quick Save and pauses (host_suspend.h); nativeGamePaused says when it has.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetBackground(JNIEnv*, jclass, jboolean background)
{
    if (background) {
        HostSuspend::RequestPause(true);
    } else if (!settings_overlay::OverlayHoldsPause()) {
        HostSuspend::RequestResume();
    }
}

// GameActivity.nativeSetMenuPause: the Back menu is open (true) or closed (false). A pause without the
// backup save, since the app stays on screen.
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeSetMenuPause(JNIEnv*, jclass, jboolean paused)
{
    if (paused) {
        HostSuspend::RequestPause(false);
    } else {
        HostSuspend::RequestResume();
    }
}

JNIEXPORT jboolean JNICALL Java_com_shiinobu_re4_GameActivity_nativeGamePaused(JNIEnv*, jclass)
{
    return HostSuspend::Paused() ? JNI_TRUE : JNI_FALSE;
}

// GameActivity.nativeLog: appends one diagnostic line from Java to console.log (stderr is unbuffered
// and redirected to the run's console.log by InitializeProcessTranscript).
JNIEXPORT void JNICALL Java_com_shiinobu_re4_GameActivity_nativeLog(JNIEnv* env, jclass, jstring message)
{
    if (env == nullptr || message == nullptr) {
        return;
    }
    const char* text = env->GetStringUTFChars(message, nullptr);
    if (text != nullptr) {
        std::fprintf(stderr, "%s\n", text);
        env->ReleaseStringUTFChars(message, text);
    }
}

// GameActivity.nativeRumbleState: channel-0 WPAD motor state (bits 0..3 = last 4 samples, bits 8..31 = counter).
JNIEXPORT jint JNICALL Java_com_shiinobu_re4_GameActivity_nativeRumbleState(JNIEnv*, jclass)
{
    return static_cast<jint>(WPAD_HLE_GetRumbleState());
}

} // extern "C"

#endif // __ANDROID__
