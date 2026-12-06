package com.shiinobu.re4;

import java.util.LinkedHashMap;
import java.util.Locale;
import java.util.Map;

/**
 * Single mapping between F10's option keys (settings_overlay.cpp kGameOptionDefaults) and
 * Android's AppSettings preferences. AppSettings stays the single source of truth on Android:
 * GameActivity pushes {@link #encode(AppSettings)} into native's mirror on every apply, and
 * polls pending F10 edits through {@link #apply(AppSettings, String)} before persisting and
 * re-applying.
 */
final class F10Options {
    private interface Getter { double get(AppSettings s); }
    private interface Setter { void set(AppSettings s, double v); }

    private static final class Entry {
        final Getter get;
        final Setter set;
        Entry(Getter get, Setter set) {
            this.get = get;
            this.set = set;
        }
    }

    private static final Map<String, Entry> TABLE = new LinkedHashMap<>();

    private static void add(String key, Getter get, Setter set) {
        TABLE.put(key, new Entry(get, set));
    }

    private static int asInt(double v) {
        return (int) Math.round(v);
    }

    private static boolean asBool(double v) {
        return Math.round(v) != 0;
    }

    static {
        // Display / Screen & Overlay (non-Opt rows bridged so Config.toml [video] never drifts)
        add("game_language", AppSettings::gameLanguage,
                (s, v) -> s.setGameLanguage(Math.max(0, Math.min(6, asInt(v)))));
        add("aspect_mode", AppSettings::aspectMode, (s, v) -> s.setAspectMode(asInt(v) == 3 ? AppSettings.ASPECT_FILL : Math.max(0, Math.min(4, asInt(v)))));
        add("real_widescreen", s -> s.realWidescreen() ? 1 : 0, (s, v) -> s.setRealWidescreen(asBool(v)));
        add("resolution_scale", AppSettings::resolutionScale, (s, v) -> s.setResolutionScale((float) v));
        add("show_fps", s -> s.showFps() ? 1 : 0, (s, v) -> s.setShowFps(asBool(v)));
        add("overlay_style", AppSettings::overlayStyle, (s, v) -> s.setOverlayStyle(asInt(v) == 1 ? 1 : 0));
        add("overlay_items", s -> s.overlayItems() & 63, (s, v) -> s.setOverlayItems(asInt(v) & 63));
        add("frame_graph", s -> s.frameGraph() ? 1 : 0, (s, v) -> s.setFrameGraph(asBool(v)));
        add("fsr", AppSettings::fsr, (s, v) -> s.setFsr(Math.max(0, Math.min(3, asInt(v)))));
        add("sixty_fps_mode", AppSettings::sixtyFpsMode,
                (s, v) -> s.setSixtyFpsMode(Math.max(0, Math.min(3, asInt(v)))));

        // Display / Gameplay
        add("laser_color", AppSettings::laserColor, (s, v) -> s.setLaserColor(asInt(v)));
        add("crosshair", AppSettings::crosshair, (s, v) -> s.setCrosshair(asInt(v)));
        add("crosshair_size", AppSettings::crosshairSize, (s, v) -> s.setCrosshairSize(asInt(v)));
        add("camera_distance", AppSettings::cameraDistance, (s, v) -> s.setCameraDistance(asInt(v)));
        add("brightness", AppSettings::brightness, (s, v) -> s.setBrightness(asInt(v)));

        // Mods
        add("remake_features", AppSettings::remakeFeatures, (s, v) -> s.setRemakeFeatures(asInt(v)));
        add("quick_slots", s -> s.quickSlotsOn() ? 1 : 0, (s, v) -> s.setQuickSlotsOn(asBool(v)));

        // Speedrun
        add("speedrun_mode", s -> s.speedrunMode() ? 1 : 0, (s, v) -> s.setSpeedrunMode(asBool(v)));
        add("speedrun_corner", AppSettings::speedrunCorner, (s, v) -> s.setSpeedrunCorner(asInt(v)));
        add("speedrun_size", AppSettings::speedrunSize, (s, v) -> s.setSpeedrunSize(asInt(v)));
        add("speedrun_opacity", AppSettings::speedrunOpacity, (s, v) -> s.setSpeedrunOpacity(asInt(v)));
        add("speedrun_shows", AppSettings::speedrunShows, (s, v) -> s.setSpeedrunShows(asInt(v)));
        add("speedrun_pauses", AppSettings::speedrunPauses, (s, v) -> s.setSpeedrunPauses(asInt(v)));
        add("speedrun_pause_igt", AppSettings::speedrunPauseIgt, (s, v) -> s.setSpeedrunPauseIgt(asInt(v)));
        add("speedrun_pause_rta", AppSettings::speedrunPauseRta, (s, v) -> s.setSpeedrunPauseRta(asInt(v)));
        add("speedrun_start", AppSettings::speedrunStart, (s, v) -> s.setSpeedrunStart(asInt(v)));
        add("speedrun_end", AppSettings::speedrunEnd, (s, v) -> s.setSpeedrunEnd(asInt(v)));
        add("speedrun_layout", AppSettings::speedrunLayout, (s, v) -> s.setSpeedrunLayout(asInt(v)));
        add("speedrun_main_clock", AppSettings::speedrunMainClock, (s, v) -> s.setSpeedrunMainClock(asInt(v)));
        add("speedrun_components", AppSettings::speedrunComponents, (s, v) -> s.setSpeedrunComponents(asInt(v)));
        add("speedrun_split_rows", AppSettings::speedrunSplitRows, (s, v) -> s.setSpeedrunSplitRows(asInt(v)));
        add("speedrun_color", AppSettings::speedrunColor, (s, v) -> s.setSpeedrunColor(asInt(v)));
        add("speedrun_offset_x", AppSettings::speedrunOffsetX, (s, v) -> s.setSpeedrunOffsetX(asInt(v)));
        add("speedrun_offset_y", AppSettings::speedrunOffsetY, (s, v) -> s.setSpeedrunOffsetY(asInt(v)));
        add("speedrun_margin", AppSettings::speedrunMargin, (s, v) -> s.setSpeedrunMargin(asInt(v)));

        // Minimap
        add("minimap", s -> s.minimap() ? 1 : 0, (s, v) -> s.setMinimap(asBool(v)));
        add("minimap_markers", AppSettings::minimapMarkers, (s, v) -> s.setMinimapMarkers(asInt(v)));
        add("minimap_orientation", AppSettings::minimapOrientation, (s, v) -> s.setMinimapOrientation(asInt(v)));
        add("minimap_corner", AppSettings::minimapCorner, (s, v) -> s.setMinimapCorner(asInt(v)));
        add("minimap_zoom", AppSettings::minimapZoom, (s, v) -> s.setMinimapZoom(asInt(v)));
        add("minimap_size", AppSettings::minimapSize, (s, v) -> s.setMinimapSize(asInt(v)));
        add("minimap_opacity", AppSettings::minimapOpacity, (s, v) -> s.setMinimapOpacity(asInt(v)));

        // Graphics / Performance
        add("texture_filter", AppSettings::textureFilter, (s, v) -> s.setTextureFilter(asInt(v)));
        add("frameskip", AppSettings::frameskip, (s, v) -> s.setFrameskip(asInt(v)));
        add("picture_hold", s -> s.pictureHold() ? 1 : 0, (s, v) -> s.setPictureHold(asBool(v)));
        add("present_every_refresh", s -> s.presentEveryRefresh() ? 1 : 0, (s, v) -> s.setPresentEveryRefresh(asBool(v)));
        add("fog_level", AppSettings::fogLevel, (s, v) -> s.setFogLevel(asInt(v)));
        add("draw_distance", AppSettings::drawDistance, (s, v) -> s.setDrawDistance(asInt(v)));

        // Controls (gamepad + comfort; keyboard & mouse are owned by F10 in Config.toml)
        add("gamepad_camera_sensitivity", AppSettings::gamepadCameraSensitivity,
                (s, v) -> s.setGamepadCameraSensitivity((float) v));
        add("gamepad_aim_sensitivity", AppSettings::gamepadAimSensitivity,
                (s, v) -> s.setGamepadAimSensitivity((float) v));
        add("gamepad_invert_aim_y", s -> s.gamepadInvertAimY() ? 1 : 0,
                (s, v) -> s.setGamepadInvertAimY(asBool(v)));
        add("gamepad_camera_locked", s -> s.gamepadCameraLocked() ? 1 : 0,
                (s, v) -> s.setGamepadCameraLocked(asBool(v)));
        add("invert_right_y", s -> s.invertRightY() ? 1 : 0, (s, v) -> s.setInvertRightY(asBool(v)));
        add("swap_sticks", s -> s.swapSticks() ? 1 : 0, (s, v) -> s.setSwapSticks(asBool(v)));
        add("alt_controls", s -> s.altControls() ? 1 : 0, (s, v) -> s.setAltControls(asBool(v)));
        add("auto_run", s -> s.autoRun() ? 1 : 0, (s, v) -> s.setAutoRun(asBool(v)));
        add("toggle_aim", s -> s.toggleAim() ? 1 : 0, (s, v) -> s.setToggleAim(asBool(v)));
        add("toggle_run", s -> s.toggleRun() ? 1 : 0, (s, v) -> s.setToggleRun(asBool(v)));
        add("tap_qte", s -> s.tapQte() ? 1 : 0, (s, v) -> s.setTapQte(asBool(v)));
        add("macro_buttons", s -> s.macroButtons() ? 1 : 0, (s, v) -> s.setMacroButtons(asBool(v)));
        add("game_vibration", AppSettings::gameVibration, (s, v) -> s.setGameVibration(asInt(v)));
        add("stick_dead_zone", AppSettings::stickDeadZone, (s, v) -> s.setStickDeadZone(asInt(v)));
        add("stick_range", AppSettings::stickRange, (s, v) -> s.setStickRange(asInt(v)));

        // Cheats (guarded by BuildConfig.CHEATS)
        add("cheats_enabled", s -> BuildConfig.CHEATS ? 1 : 0, null);
        add("cheat_unlock_all", s -> s.cheatUnlockAll() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatUnlockAll(asBool(v)); });
        add("cheat_infinite_health", s -> s.cheatInfiniteHealth() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatInfiniteHealth(asBool(v)); });
        add("cheat_infinite_ammo", s -> s.cheatInfiniteAmmo() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatInfiniteAmmo(asBool(v)); });
        add("cheat_special_weapons", s -> s.cheatSpecialWeapons() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatSpecialWeapons(asBool(v)); });
        add("cheat_max_money", s -> s.cheatMaxMoney() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatMaxMoney(asBool(v)); });
        add("cheat_auto_aim", s -> s.cheatAutoAim() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatAutoAim(asBool(v)); });
        add("cheat_auto_aim_part", AppSettings::cheatAutoAimPart,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatAutoAimPart(asInt(v)); });
        add("cheat_auto_aim_mode", AppSettings::cheatAutoAimMode,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatAutoAimMode(asInt(v)); });
        add("cheat_auto_qte", s -> s.cheatAutoQte() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatAutoQte(asBool(v)); });
        add("cheat_item_stack", s -> s.cheatItemStack() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatItemStack(asBool(v)); });
        add("cheat_play_as", AppSettings::cheatPlayAs, (s, v) -> {
            if (!BuildConfig.CHEATS) return;
            final int id = asInt(v);
            s.setCheatPlayAs(id >= 2 && id <= 5 ? id : 0);
        });
        add("cheat_biggest_case", s -> s.cheatBiggestCase() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatBiggestCase(asBool(v)); });
        add("cheat_one_shot", s -> s.cheatOneShotKills() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatOneShotKills(asBool(v)); });
        add("cheat_steady_aim", s -> s.cheatSteadyAim() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setCheatSteadyAim(asBool(v)); });
        add("gecko_asm", s -> s.geckoAsmOn() ? 1 : 0,
                (s, v) -> { if (BuildConfig.CHEATS) s.setGeckoAsmOn(asBool(v)); });
    }

    /** Encodes all app-owned options as "k=v|k=v" for nativeSetAppOptions. */
    static String encode(AppSettings settings) {
        final StringBuilder out = new StringBuilder(1024);
        for (Map.Entry<String, Entry> e : TABLE.entrySet()) {
            if (out.length() > 0) out.append('|');
            final double v = e.getValue().get.get(settings);
            final double rounded = Math.rint(v);
            out.append(e.getKey()).append('=');
            if (Math.abs(v - rounded) < 1e-6 && Math.abs(rounded) < 1e15) {
                out.append((long) rounded);
            } else {
                out.append(String.format(Locale.ROOT, "%.6g", v));
            }
        }
        return out.toString();
    }

    /** Applies "k=v|k=v" edits returned by nativeTakeAppOptions into AppSettings. */
    static boolean apply(AppSettings settings, String entries) {
        if (entries == null || entries.isEmpty()) return false;
        boolean changed = false;
        int pos = 0;
        final int len = entries.length();
        while (pos < len) {
            int end = entries.indexOf('|', pos);
            if (end < 0) end = len;
            final int eq = entries.indexOf('=', pos);
            if (eq > pos && eq < end) {
                final String key = entries.substring(pos, eq);
                final Entry entry = TABLE.get(key);
                if (entry != null && entry.set != null) {
                    try {
                        final double value = Double.parseDouble(entries.substring(eq + 1, end));
                        if (Double.isFinite(value)) {
                            entry.set.set(settings, value);
                            changed = true;
                        }
                    } catch (NumberFormatException ignored) {
                    }
                }
            }
            pos = end + 1;
        }
        return changed;
    }

    private F10Options() {}
}
