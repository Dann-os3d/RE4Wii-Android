package com.shiinobu.re4;

import android.app.Activity;
import android.app.Dialog;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

/**
 * What changed in each build: the versions in a strip across the top, the
 * chosen version's changes below. Opens once after an install or update (on the newest
 * version) and from the launcher's What's New tile. The newest entry is first and describes the
 * build installed; add one for every release, listing only what that build changed.
 */
final class ReleaseNotes {
    private static final class Entry {
        final String version, title, date;
        final String[] added, fixed, known;
        Entry(String version, String title, String date, String[] added, String[] fixed, String[] known) {
            this.version = version;
            this.title = title;
            this.date = date;
            this.added = added;
            this.fixed = fixed;
            this.known = known;
        }
    }

    private static final Entry[] ALL = {
        new Entry("2.1", "Fixes from the 2.0 reports", "2026-12-05",
                new String[] {
                    "Custom Codes: paste a whole Dolphin cheat file ([Gecko] / $Name) at once, reorder codes with up/down arrows, and edit a code's name or lines.",
                    "Speedrun Mode: shows Loadless Time (LRT), In-Game Time (IGT, keeps running through door loads and pauses in the pause menu like Steam), and optional RTA; stops automatically on the black frame right after the final jetski escape cutscene (with selectable end points).",
                    "Speedrun LiveSplit layout: full panel with split list, green/red delta vs personal best, gold best segments, previous segment, sum of best (saved to speedrun-pb.json), per-clock pause rules, color themes, and placement inside the 4:3 / 16:9 game picture.",
                    "Present Every Refresh (recording / streaming) in Settings > Performance and F10: re-presents the last frame on idle display refreshes so screen recordings and live streams stay smooth (off by default).",
                    "Game Language: choose Spanish, French, German, Italian, or Japanese text from the US disc (voices stay English; restart to apply)."},
                new String[] {
                    "Infinite Health keeps Ashley alive when Leon's shotgun or rifle hits her or an explosion catches her: she falls and gets back up instead of dying.",
                    "A crash some time after loading a save with a large Leon mod (for example Leon RE4R) while Leon wears Special Costume 2.",
                    "Touch aiming follows the finger: a fast swipe now moves the sight as far as a slow swipe of the same length. Aim Sensitivity still applies; the scope works as before.",
                    "OpenGL ES renderer: no more compiling every shader again at each start; shaders are built when the game first needs them.",
                    "Audio on weaker phones: the audio buffer now grows automatically after underruns in release builds, reducing crackle and gaps during heavy scenes or door loads.",
                    "F10 menu (Controls > Aim & Camera): Gamepad, Keyboard, and Mouse sensitivity and invert buttons now work instead of colliding.",
                    "Touch layout editor: the right stick used for scope and binoculars zoom can now be moved even while Camera by Touch is on.",
                    "Play As: Leon-only room items now appear for stand-in characters in the main story.",
                    "Play As Ada: she no longer hangs in the air after a fall (Water Hall balcony).",
                    "Cheats > Item Stack now stops at 999: the case shows three digits, so a stack past 999 read 0.",
                    "Keyboard & Mouse on Android: right-click aiming on combo keyboard+mouse dongles no longer triggers a stray Enter / OK press.",
                    "Keyboard & Mouse on Android: a right click on combo keyboard+mouse dongles no longer presses OK in the attache case.",
                    "Touch Button Style: new Line Art pictures (by datfooldive) are the default for everyone; the 2.0 icons are now called Minimal, and Item Liquid is now Liquid (Settings > Controls > Touch).",
                    "Speedrun timer: a save loaded near the end now also stops the timer at the chosen end point instead of running through the credits.",
                    "Keyboard & Mouse: aiming with the mouse inside a rifle scope or binoculars is now smooth instead of jumping in coarse steps.",
                    "Play As: in the rope cutscene after Del Lago, the stand-in character's face no longer turns see-through.",
                    "Infinite Health: survives heavy single hits larger than remaining health (such as Krauser's knife on Professional); instant-death moves still kill as before."},
                new String[] {
                    "Separate Ways boulder chase: Easy QTE and Auto QTE may still not be enough on some phones. Being looked into.",
                    "Gyro Aim does not work in the shooting range minigame yet."}),
        new Entry("2.0", "Settings redesign, mods, smoother 60 FPS", "2026-12-02",
                new String[] {
                    "Settings redesigned with tabs on the left, sub-tabs per section, and an info button (i) on every setting explaining what it does.",
                    "Controls reorganised into Touch, Gyro, Gamepad, Keyboard & Mouse, and Comfort; Camera by Touch combines the touch camera choices into Off, Turn Leon, and Look Around.",
                    "Separate Camera Sensitivity, Aim Sensitivity, and vertical invert options for Touch, Gyro, Gamepad, Keyboard, and Mouse (default 100% keeps the same feel; existing values carry over automatically).",
                    "Touch Controls now has Auto, Always, and Off: in Auto, any gamepad button, stick, trigger, or D-pad press hides the touch buttons until you touch the screen again.",
                    "Game Vibration (Auto, Phone, Controller, or Off): in-game rumble can vibrate a supported controller (Android 12+) or the phone, separate from Touch Haptics.",
                    "Gyro Aim can now use a connected controller's own gyroscope (Android 12+, Gyro From: Auto, Phone, or Controller) and adds Invert Gyro Left/Right.",
                    "Automatic right-stick detection picks the right axes for wired and Bluetooth controllers automatically, with a manual override still available in Check Gamepad.",
                    "Less gamepad stick and trigger input delay on Android 11 and newer (controller motion arrives immediately instead of waiting for the next screen refresh).",
                    "New keyboard layout (like CubeEvil4): E or Space acts, I J K L move the camera, the arrow keys are the D-pad and Enter confirms in menus. Keys you set yourself stay as they are.",
                    "Speedrun tab: Speedrun Mode moved there, and the timer's parts (IGT, RTA, chapter, last split), corner, size and background can be set; splits can be kept out of speedrun.csv or cleared.",
                    "Mouse Camera (Keyboard & Mouse): Free, the new default, moves the camera with the mouse like the right stick when not aiming, without turning Leon. Locked keeps the 1.2 behaviour.",
                    "Keyboard and mouse settings moved to F10 (Settings > Controls > Keyboard & Mouse > Open): keys set there are no longer reset after a restart. F10 now pauses the game and works with touch and the mouse.",
                    "Full F10 settings on Android: using a physical keyboard or mouse hides the touch buttons, shows an F10 notice once, and lets Back or the gear open the full F10 settings menu (touching the screen returns to touch controls).",
                    "Gamepad Camera (Settings > Controls > Gamepad): Free keeps the game's own right-stick camera; Locked makes the right stick turn Leon and tilt the camera, like Mouse Camera Locked.",
                    "Gamepad Buttons can set the sticks too: Move (Left Stick) and Camera (Right Stick), push the stick you want and its axes are kept (for pads whose sticks come out swapped or on the wrong axes).",
                    "Gamepad Buttons now accepts the C and Z keys some cheap pads send for A and R1 (SHANWAN / Retro-bit), so those buttons can be set.",
                    "Closing the game by swiping it from Recents on Infinix phones no longer shows \"The game closed unexpectedly\" in the launcher.",
                    "Custom Codes (Settings > Cheats > Custom Codes and F10): paste your own Dolphin Gecko data codes, plus an optional Gecko ASM Codes switch (default Off) that runs C0/C2/C6/F2/F4/F6 and code-patching codes through a PowerPC interpreter with per-code fault isolation; automatically turned off after a crash.",
                    "Macro (Settings > Controls > Macro, off by default): make up to 12 of your own on-screen buttons that press game buttons for you in order (for example aim + fire, or three knife slashes). Pick how long each press lasts, record your own touches for up to 10 s, and place them with Layout. Not available in Netplay and Speedrun Mode.",
                    "Game Vibration moved to Controls > Comfort (in both Android Settings and F10).",
                    "Sensitivity sliders (Touch, Gyro, Gamepad, Keyboard, and Mouse) now go up to 6x (25%–200%, then 3x, 4x, 5x, 6x).",
                    "Cheats: the Weapons and Items group is now called Inventory.",
                    "Fill Screen + Bars is removed from Aspect Ratio: it now uses Fill Screen.",
                    "Settings: the Textures tab is now Mods, with Game Mods, Texture Packs, Tools and HD Textures.",
                    "Mods folder (Settings > Mods > Game Mods): place Wii disc-file mod packs in RE4Wii/Mods/<pack>/, toggle and order them with priority arrows (changes apply after a restart). Files that do not match the Wii disc or exceed the game's fixed buffer are left out safely.",
                    "Mods folder now accepts packs inside a zip's wrapper folder (RE4Wii/Mods/<zip>/<pack>/): each sub-pack shows, toggles, and orders on its own.",
                    "Mods folder now converts GameCube/PC weapon .drs packs to Wii format at load time (keeping the Wii disc's REL code and sound while using the mod's models and textures), caching the result in Mods/.converted/ for faster starts.",
                    "Larger character mods (for example Leon Remake models) now load instead of being left out.",
                    "RE4 Remake Features in Settings > Mods (Off / On, default Off): turns on code features for an enabled RE4 Remake mod pack — D-pad Quick Change with quickslot.wav sound (tap to switch weapons, hold to put away; also works without mods via the Quick Change setting) and remake movement (stand, walk, run, back step with footsteps and no neck twist near enemies). Changes apply after a restart.",
                    "Real Widescreen (Settings > Display, off by default): in Fill Screen on phones wider than 16:9, widens the 3D world view instead of stretching it sideways, keeps the HUD and text undistorted with the life gauge in the bottom-right corner, and frames menus, Load/Save, scope and movies cleanly.",
                    "Easy QTE (Settings > Controls > Comfort and F10, on by default): now works with gamepads, keyboards, and mice as well as touch — any face/shoulder button, bound key, click, or tap answers a button prompt or mashes.",
                    "Scope & binoculars zoom on touch: while looking through any rifle scope, the infrared scope, or the binoculars, a right stick appears automatically for zoom in/out (up zooms in, down zooms out) while the left stick aims; D-pad no longer zooms.",
                    "Left stick starts walking right away on the smallest push past the dead zone (touch and gamepad), without changing aiming sensitivity or Auto Run.",
                    "Play As: switching characters in the story now checks the attache case once right after the switch for the stand-in's weapons and skips any that do not fit instead of retrying in later rooms.",
                    "Speedrun timer pauses during doors, room loads and the game's pause menu (Timer Pauses in Settings > Speedrun, both on by default, while the attache case, map and files keep running), records the game's raw clock in speedrun.csv, and adds Timer Start (New Game, Player Control, or Manual with Start/Reset Timer in F10)."},
                new String[] {
                    "Fixed the game not starting on phones where the Android/data folder can't be created (seen on an Infinix with Android 15): the game's data now goes to the app's internal storage there.",
                    "The game's code runs lighter: about 2-6% less CPU work per frame on a Snapdragon 730G test phone, and the sound mixer costs less too. Weaker phones hold 30 FPS more often and stay a little cooler.",
                    "30 FPS with V-Sync: pictures reach the screen on an even beat, so a picture that is a little late no longer makes the motion jerk.",
                    "PowerVR phones on Android 10 or older (Helio G25, G35, P35 such as the Infinix Hot series): the screen that stayed black may now show the game. If it is still black, please send the newest log.",
                    "Leaving the game during \"Loading shaders\" and coming back no longer leaves the screen black.",
                    "Bluetooth mice that send Enter with the left click (such as the \"BT5.2 Mouse\") no longer open the pause menu on every click.",
                    "Gyro Aim now works when aiming with a physical gamepad's R or L trigger even with Toggle Aim off.",
                    "Alternate Controls: the right stick now zooms the rifle scope and binoculars instead of being disabled while aiming.",
                    "The infrared scope no longer freezes for a moment the first time it is used: its shaders now come prepared with the app.",
                    "Invert Camera (touch) reverses only left and right: pushing up looks up again (1.2 also flipped up and down).",
                    "PowerVR Rogue phones (such as the OPPO CPH2209 with the GM9446): the attache case no longer splits into quadrants or shows lines through the middle of the screen.",
                    "PowerVR BXM phones (such as the moto g55 and Dimensity 7020 devices): prepared shaders are kept between starts again so later starts load in seconds, with fewer shaders held in memory at once and an automatic fallback after a crash.",
                    "60 FPS Full shows its in-between pictures again: on a busy GPU it dropped almost all of them and looked like 30 FPS (about 30 new pictures a second before, 50-58 now on a Snapdragon 730G), with less input delay.",
                    "Dynamic Resolution no longer drops the resolution for the short hitch when the attache case or a menu opens, and in rooms where a lower resolution does not make the GPU faster it goes back up instead of staying blurry.",
                    "Closing the app (swipe away or Force stop) during \"Preparing shaders\" no longer makes every later start prepare shaders one at a time; only a real crash does, and an update tries the fast way again (also in 1.x).",
                    "PowerVR BXM phones: when the shader cache is off after a crash, entering a room waits a moment for that room's shaders instead of showing it with objects missing.",
                    "PowerVR BXM phones (such as the Infinix X6726B): the game no longer closes after a few minutes of play with an out-of-GPU-memory error; the GPU gets a moment and the frame is sent again.",
                    "Gamepad Buttons: pressing a button to bind it no longer closes the window instead on gamepads that Android does not report as a gamepad (the A button pressed Cancel).",
                    "F10 with a mouse no longer freezes into \"not responding\" while the screen is being recorded or streamed.",
                    "Fixes taken from the Aurora and WiiCompiled projects: 1024-pixel textures, controller mappings no longer lost when one controller fails, safer save file (NAND) reads and writes, and shaders that are only saved once they compile.",
                    "Steady Aim also stops the aiming pose's breathing sway on the laser sight (the character still breathes normally, and shots stay lined up with the laser).",
                    "Fill Screen: selecting New Game no longer shrinks the menu, Load/Save screens now fill the screen too, and pre-rendered movies keep their 16:9 aspect without stretching.",
                    "Auto QTE keeps working when you press buttons along: while a prompt it answers is up, your own presses are ignored (a held button used to cancel its presses), and it presses a little faster.",
                    "Camera Distance is now Default / 1x / 2x / 3x (1x and 2x are the old 1.5x and 2x, 3x is new) and moves the shoulder camera farther back behind the player at the normal field of view instead of widening and raising it, keeping the distance steady (including while aiming) and pulling in smoothly near walls. A farther camera draws more of the world and costs more GPU.",
                    "Custom ISOs saved without the disc's encryption and hashes (made with Wiimm's tools, such as the Back To Hell mod) now open instead of failing at the start.",
                    "Play As: loading a save made with another character while Speedrun Mode is on (or Play As is off) now returns cleanly to Leon instead of breaking weapon icons in the attache case or going black when equipping a weapon.",
                    "Fog (Settings > Performance) now has Full / Light / Off instead of Disable Fog: Light removes the heavy drifting fog and dust layers while keeping softer distance haze so far areas do not turn dark.",
                    "Island colour-panel puzzle (room 3-07): matched panels keep their arrows with Fog set to Light or Off (scrolling arrows shared the effect class Fog turned off).",
                    "60 FPS (Full, Adaptive and Lite): Leon, enemies, weapons and animated scene objects now move at 60 FPS instead of stepping at 30 FPS, with steadier frame pacing and less input delay after loading a room; carrying or aiming the wooden Rifle also stays at 60 FPS (the infrared scope still holds 30 FPS).",
                    "60 FPS Lite: hair, limbs and moving enemies no longer split or double against the background, lighting and shadows no longer blink, and Lite settles faster after camera cuts.",
                    "Auto Aim: laser and camera now line up on the same point at any height (above or below Leon) across handguns, shotguns and machine guns (staying steady through full-auto bursts on the TMP, Chicago Typewriter and Matilda), prefers standing enemies up to 25 m (skipping traps and objects), and adds Lock Target (Body / Head in Hold mode; Tap always locks the head) and Lock Mode (Hold / Tap) in Settings > Cheats and F10. With Auto Aim on, Leon also turns faster while aiming with the stick held to one side."},
                new String[] {
                    "Adreno 710 phones on their own GPU driver can stay on a black or grey screen at the start. Install a Turnip driver (.zip) in Settings > GPU Driver and use the Vulkan renderer until this is fixed.",
                    "60 FPS adds a picture between two of the game's frames. Fast moves, fire and water can still look like 30 FPS there; 60 FPS Adaptive or 30 FPS look steadier."}),
        new Entry("1.2", "Fixes from the 1.1 reports", "2026-11-23",
                new String[] {},
                new String[] {
                    "Gamepads that worked in Check Gamepad but not in the game (clip-on USB pads such as the GameSir X3, pads that act as an Xbox controller) now move Leon.",
                    "Mouse and keyboard: a click in the game captures the mouse again (only the pointer arrow moved).",
                    "60 FPS Full holds a steady 30 while Leon holds the wooden Rifle or looks through the infrared scope: the rifle and his hand no longer shake or double, and the thermal picture no longer smears.",
                    "Adreno 7xx phones (Snapdragon 7+ Gen 3, 8 Gen 3 and similar) on their own GPU driver: items in the attache case and the Keys/Treasures tab show again.",
                    "Android 10: the clock and battery no longer stay over the game (1.1 still showed them on some phones).",
                    "Phones with a 90 Hz screen switch it to 60 Hz while playing: 30 and 60 FPS no longer stutter there.",
                    "Play As: the church scene where Ashley is freed no longer crashes when skipped (the scene shows Leon, as in Ada's fight with Krauser).",
                    "Play As: cutscenes with many models (the castle, Ada's fight with Krauser) no longer crash: the Play As character's parts no longer overflow the scene's file table.",
                    "Play As HUNK: the castle scene r209 no longer crashes when skipped (it shows Leon), and a scene that starts with the P.R.L. 412 in hand or with a part missing shows Leon instead of crashing.",
                    "Play As HUNK: the rifle scope, binoculars and the look down at an enemy see from his eyes again (they looked from his hips).",
                    "Play As Wesker: opening the attache case with the TMP in hand no longer goes black (he holds his Killer7 there instead).",
                    "Play As Krauser: pressing X in a rifle scope no longer leaves the scope stuck on screen.",
                    "Play As Ada: the TMP, Punisher, Blacktail, semi-auto rifle and Chicago Typewriter reload with her own move (they played a wrong move, with the camera close to her back).",
                    "Play As Ada and Krauser: a Ganado's grabs use their own moves instead of Leon's.",
                    "Mouse aim: the sight moves at the mouse's speed at once (the game's stick ramp-up made it feel heavy and late).",
                    "Adreno 7xx phones on an older GPU driver (Poco F5) and PowerVR phones prepare the shaders one at a time, and so does any phone whose \"Preparing shaders\" stopped before: slower, no crash.",
                    "Phones with an older PowerVR GPU (PowerVR Rogue, such as Helio G35/P35) keep their prepared shaders again: \"Loading shaders\" is long only at the first start.",
                    "Keyboard Keys: the mouse buttons can be given to any action (Left, Right or Middle Click in the key prompt); a button given there leaves its usual role.",
                    "Keyboard and mouse in Controller settings (F10): A, B, X and Y now do what their names say (they were swapped: the key set to B fired and the one set to A cancelled).",
                    "Keyboard: R reloads (a new Reload action in Keyboard Keys; it holds R and presses B for you), and C readies the knife as well as L.",
                    "Mouse: the wheel zooms the rifle scope and the binoculars.",
                    "Settings > Mouse and Keyboard: Controller Settings (F10) opens the F10 bar from the pause menu, for players without an F10 key or who did not know it.",
                    "Keyboard Keys saved in 1.1: the new Reload key stays off when R already does something else there.",
                    "Item Stack 31,999 (Cheats) is off by default: it was on for everyone, and with it two of the same herb stack instead of mixing. Turn it on again in Cheats if you want it.",
                    "Renderer OpenGL ES: the game no longer stays on \"Loading shaders 0 / ...\" forever; it starts at once and prepares the shaders while you play (the first minute or two can stutter a little).",
                    "Castle: a crash when enemies are loaded (after the Verdugo fight on the way to the TNT, and at Ashley's rescue) is guarded against: an enemy file that was marked ready before it was set up is now set up first.",
                    "Grey screen right after the start with V-Sync on (seen on Adreno 710 phones such as the moto g57 power): when the game clock has not moved after 3 seconds, the game stops waiting for the display for that session and goes on.",
                    "60 FPS: less input delay with keyboard, mouse and controller. Each picture now goes to the screen as early in its refresh as a 30 FPS picture does, about 10 ms sooner than before.",
                    "Infinite Health: the blade Plaga (Guadana) no longer kills you. Its slash only turned into the beheading when it took the last point of health, and health is now refilled right after every hit. The chainsaw and the neck grab stay instant deaths, as in the game.",
                    "PowerVR: no more \"Preparing shaders\" wait at the start (it took up to 15 minutes on every start on BXM GPUs). Shaders now compile while you play, and each room's own shaders come first, so a new room may miss a few objects for a moment the first time.",
                    "Dynamic Resolution also works in the title menu: on weaker GPUs (Mali-G52 and similar) at 2x it no longer drops to 15-20 FPS there.",
                    "60 FPS has four choices: Off, Lite, Adaptive and Full. Adaptive is Full that drops back to a steady 30 where the phone cannot keep up (what Full did in 1.1, and a 1.1 Full becomes Adaptive); Full and Lite now stay at 60."},
                new String[] {}),
        new Entry("1.1", "Smoother 30 and 60 FPS, fixes from the 1.0 reports", "2026-11-21",
                new String[] {
                    "Even Frame Pacing (Settings > Performance, off by default): each picture stays on screen for the same time (30 FPS on 60 and 90 Hz screens, 60 FPS on 120 Hz), so walking and turning the camera no longer judder. Controls can feel a little slower with it.",
                    "Aspect Ratio: 4:3 Full Screen stretches the original 4:3 picture to the whole screen.",
                    "60 FPS Full steps down to a steady 30 by itself on a phone that cannot keep 60 in a heavy area, and tries 60 again later.",
                    "Toggle Aim (Settings > Controls, off by default): press R once to aim and again to lower the weapon, no need to hold it (L for the knife too). The touch R or L button stays lit while it holds.",
                    "Toggle Run: press B once and Leon keeps running (the B button stays lit).",
                    "Mouse and keyboard: click the game to capture the mouse; right button aims, left fires, the mouse moves the sight while aiming and turns Leon otherwise.",
                    "Keyboard Keys: change the key of each action (Settings > Controls > Mouse and Keyboard).",
                    "Gamepad: Alternate Controls (LT aims, RT fires, right stick aims), Swap A/B and X/Y, Stick Dead Zone and Stick Range.",
                    "Gamepad: Swap Sticks, Invert Camera Y, and Right Stick Axes for pads whose right stick does nothing or moves the wrong way.",
                    "Check Gamepad tells you when a pad sends no analog sticks, and which Right Stick Axes to pick.",
                    "Auto Save is off by default (Settings > Save Data) and never saves while Play As is on.",
                    "Touch: tap the picture to answer a button prompt (Tap for QTE), Knife by Swipe, and Show Touch Controls Auto hides them while a gamepad is used."},
                new String[] {
                    "The main menu fills the screen with Fill Screen (Load, Options and Extras keep their own frame).",
                    "Fixed a crash when opening the bottle cap collection.",
                    "Android 10: the status bar no longer stays over the game.",
                    "Infinite Ammo now also keeps Ada's bowgun arrows.",
                    "Play As Ada: her face no longer disappears in Leon's QTEs (she keeps a calm face there).",
                    "Play As Ada reloads with her own moves instead of Leon's crouch, and Ada and Krauser kick with their own moves.",
                    "Play As Ada: the merchant sells the special weapons again.",
                    "Play As Ada: Leon's handguns use their own sound again instead of the Punisher's.",
                    "Steady Aim also stops the sniper scope's breathing sway, and shots go where the laser points.",
                    "Faster scope, binoculars and merchant on Mali GPUs.",
                    "Steadier frame rate on phones with two fast cores (Snapdragon 730G and similar): less CPU work each frame for sound, graphics and the game's math.",
                    "Inventory backgrounds and items show correctly on PowerVR phones and with custom GPU drivers.",
                    "Fixed a crash on Mali-G610 phones after the screen was switched off or the app was put away, and a black screen after it.",
                    "Fixed flickering on Adreno 5xx phones with V-Sync off, and a grey screen on phones whose display sends no vsync (moto g67).",
                    "Adreno 610: if the GPU stops in the village, the next start also turns on Dynamic Resolution.",
                    "PowerVR phones no longer close at every start after the first run (their shader cache is no longer kept).",
                    "Play As: the El Gigante fight no longer restarts its area.",
                    "The infrared scope shows enemies and their heat again (it was a flat purple).",
                    "Fixed a crash when opening the case as Ada in Play As.",
                    "Play As: fixed a crash as Krauser holding the Striker or another of Leon's weapons when an area starts (Verdugo's sewers).",
                    "The Mercenaries: Krauser keeps his bow and arrows (Play As took them out of the case).",
                    "Dynamic Resolution no longer drops to 50% on one heavy second; it needs two in a row.",
                    "Gamepad Buttons names what each button does in RE4 (it showed another game's actions).",
                    "Unlock All also unlocks the Professional clear reward (the merchant sells the P.R.L. 412 in a cleared game's next round) and the Wii's other clear rewards.",
                    "16:9 no longer squashes the picture flat: the game's top and bottom bars are cropped, so only the sides keep bars.",
                    "Auto QTE now answers every quick-time prompt: the castle's pillar run (L, R, L + R), B and Y prompts, and shaking off a grab (A with the stick). It no longer presses buttons in the pause menu."},
                new String[] {
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "The merchant after the chainsaw sisters is heavy on some Mali phones.",
                    "Going back from the main menu to the title movie can freeze on some phones.",
                    "Adreno 5xx phones on Android 10 are not supported: their Vulkan driver stops the game on its first screens.",
                    "Play As is experimental: grabs still use Leon's moves, some cutscenes show Leon's model, the camera comes close to Ada while she reloads, and Play As stays off in Separate Ways."}),
        new Entry("1.0", "The first release", "2026-11-20",
                new String[] {
                    "The main game and Separate Ways play with sound, saving and loading. The game's code is recompiled ahead of time: nothing is emulated on the phone.",
                    "60 FPS: Off, Lite (light on the GPU) or Full. The game keeps its own 30 fps timing, so Ashley, events and doors behave as on the Wii.",
                    "Runs on most phones: Low-End and Ultra Low presets, Display and Render Resolution, Dynamic Resolution, Frameskip, Draw Distance, and switches for effects, screen filters, shadows and fog.",
                    "Shaders are prepared before play, also from the testers' shader caches, so new areas stutter less.",
                    "Picture: Fill Screen without black bars, Camera Distance, Render Resolution up to 4×, Crosshair and Laser Color.",
                    "Touch controls in the Classic Controller layout, aiming with the laser, with a layout editor that moves, resizes or hides each control. The touch camera stays behind Leon (Locked) or works as the game's own.",
                    "Aim Sensitivity apart from Camera Sensitivity, Auto Run (push the stick forward to run), gyro aim, and scope and binocular zoom on the D-pad.",
                    "Gamepads with remappable buttons; Check Gamepad shows each button press.",
                    "Cheats: Infinite Ammo, Item Stack, Largest Attache Case, One-Shot Kills, Auto Aim, Steady Aim, Auto QTE and Special Weapons.",
                    "Play As (experimental): Ada, HUNK, Krauser or Wesker in Leon's story, in cutscenes and radio calls too, with their own finishers. Replay Cutscene shows the last cutscene again.",
                    "Speedrun Mode: the game's play time (IGT), real time (RTA) and chapter splits on screen.",
                    "Minimap, auto save of each room, and a copy of your save in RE4Wii/Saves/Auto that comes back by itself after a reinstall.",
                    "Settings in the game's own menu, Share Log for bug reports, custom GPU drivers (Turnip for Adreno, malisx2 for Mali), English and Indonesian.",
                    "Coming from the Beta: Settings > Save Data > Import, and pick RE4Wii-Beta/Saves/Auto/latest.zip."},
                new String[] {
                    "Crashes and freezes from the testers' reports are fixed, among them El Gigante, the castle entrance, the merchant in Separate Ways and closing the HOME Menu.",
                    "Steadier frame rate on phones with two fast cores (Snapdragon 730/732G), and no more short stutters after a room loads.",
                    "Hair and character shine show correctly on phones, and the blur screens (Del Lago, low health) no longer show a second copy of Leon."},
                new String[] {
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "On some Mali phones with 60 FPS Full, inventory items can appear and disappear.",
                    "Adreno 610: keep Render Resolution at 1× or lower in the castle.",
                    "Going back from the main menu to the title movie can freeze on some phones. If it happens, please send the log.",
                    "On some PowerVR phones (Samsung A04), the inventory background shows only in the top-right quarter.",
                    "Adreno 5xx phones on Android 10 are not supported: their Vulkan driver stops the game on its first screens.",
                    "Play As is experimental: some moves and screens still borrow Leon's, Krauser shows as Leon in the cutscene of Ada's fight with him, and Play As stays off in Separate Ways."}),
        new Entry("Final Beta 2", "Play As lit in cutscenes, tester crash fixes", "2026-11-19",
                new String[] {
                    "Auto Run (Settings > Controls): pushing the stick forward runs without holding B. Hold B to walk.",
                    "Aim Sensitivity (Settings > Controls): the sight's own speed for touch and gamepad, apart from Camera Sensitivity. Slow touch drags now move the sight finely; a quick drag still swings it fast."},
                new String[] {
                    "Play As: Ada, HUNK, Krauser and Wesker are lit like Leon in cutscenes (Krauser showed almost black in the injection scene).",
                    "Play As HUNK: opening the case with an incendiary grenade no longer freezes the game.",
                    "Play As Wesker: the Custom TMP no longer freezes the opening drive, and his TMP shows in the case.",
                    "Play As Krauser: holding the Striker no longer crashes the game after the case closes.",
                    "Play As is off in Separate Ways: the room no longer shows grey and the merchant no longer shows the Rocket Launcher as a TMP.",
                    "60 FPS works again after leaving the merchant (it stayed at 30).",
                    "Less CPU work while the game is in the background, so Android no longer closes it there (seen on an OPPO phone)."},
                new String[] {
                    "Play As Krauser: the cutscene of Ada's fight with Krauser shows Leon's model (Krauser's own model crashed there).",
                    "Inventory items can still appear and disappear on some Mali phones with 60 FPS Full. Please say whether it also happens with 60 FPS Off.",
                    "On an Adreno 610 phone the GPU stopped (device lost) on a castle room change at Render Resolution 1.5×. Use 1× or lower there.",
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "Going back from the main menu to the title movie can freeze on some phones (seen on a moto g57). If it happens, please send the log."}),
        new Entry("Final Beta","Play As fixes, smoother room loads, herb stacks", "2026-11-18",
                new String[] {},
                new String[] {
                    "Play As: Ada, HUNK, Krauser and Wesker can tell Ashley to wait or follow (X), as Leon does. With Ashley following, Krauser's X gives the command instead of the arm attack.",
                    "Camera Distance no longer raises and widens the view through the binoculars and the rifle scope.",
                    "Play As Krauser: the bow's arrows are endless, as in The Mercenaries.",
                    "Play As Wesker: his handgun silencer now comes with a New Game and with a switch to Wesker during the story.",
                    "Play As: Ada and Krauser crouch behind cover with Leon's moves (Ada sank half into the floor), and Krauser jumps over walls the same way.",
                    "Item Stack: dragging a herb onto a stack of herbs mixes them as the Combine command does (the dropped herb vanished and no mixed herb appeared).",
                    "Short stutters after a room loads are gone (the game's light checks read video memory the port had not mapped, and each first read stalled the game)."},
                new String[] {
                    "Inventory items can still appear and disappear on some Mali phones with 60 FPS Full. Please say whether it also happens with 60 FPS Off.",
                    "On an Adreno 610 phone the GPU stopped (device lost) on a castle room change at Render Resolution 1.5×. Use 1× or lower there.",
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "Going back from the main menu to the title movie can freeze on some phones (seen on a moto g57). If it happens, please send the log."}),
        new Entry("Beta 14", "New cheats, Item Stack works, scope zoom, castle crash fix", "2026-11-17",
                new String[] {
                    "Cheats tab sorted into Unlocks, Player, Weapons and Items, and Assist.",
                    "New cheat Play As (main story, experimental): Ada, HUNK, Krauser or Wesker plays Leon's story from the next room on, with Leon's case.",
                    "Play As: story cutscenes and the radio calls show the character you play (its own body, head and hands; Krauser's arm glow too), moved by Leon's motions and voice.",
                    "Play As: every character can finish off stunned Ganados on every stage (Wesker's and HUNK's finishers were missing outside the Mercenaries).",
                    "Cheats > Play As > Replay Cutscene: watch the last cutscene again without closing the game.",
                    "New cheat One-Shot Kills: any hit that hurts an enemy kills it.",
                    "Play As: a New Game started with Play As on gives the character its own Mercenaries start set (weapons tuned and loaded; Wesker's Handgun with his silencer). Switching in the middle of the story keeps your case and adds that character's weapons with some ammo where there is room.",
                    "New cheat Largest Attache Case: your case becomes the XL one at the next room.",
                    "Cheats > Item Stack 31,999 now also stacks on pickup: a picked-up item joins a stack of the same item (two green herbs make one stack of 2).",
                    "Touch controls: while aiming with a rifle scope, D-pad up and down zoom in and out. The same now works with the binoculars (touch and gamepad).",
                    "Fill Screen: the black bars no longer stay after loading a save.",
                    "New cheat, Steady Aim: the aiming pointer no longer shakes.",
                    "Auto Aim locks on the enemy's body for the whole aim, also when it falls or is stunned, and moves on to the next enemy when it dies.",
                    "More shaders are ready from the first start (from testers' shared caches), so fewer stutters in the castle.",
                    "Slightly faster game code: whole-number to decimal conversions and character skinning take fewer steps, and the speed profile is recorded again on the current code.",
                    "New defaults: Cheats > Item Stack is on, Display Resolution is 480p. A value you already picked stays."},
                new String[] {
                    "The first Beta 14 build closed right after starting the game on every phone. Fixed in this build: install it over the old one.",
                    "Performance > Disable Effects hid the harpoon laser in the Del Lago fight. Effects now stay on while you ride the boat.",
                    "Cheats > Item Stack did nothing in Beta 13: it now works.",
                    "Fixed a crash on entering the castle (room 300) seen on an OPPO phone with an Adreno 610.",
                    "The game's own Options > Brightness works again. Display > Brightness only overrides it when set away from 0.",
                    "Rifle scopes could not zoom with touch controls.",
                    "Play As: Ada no longer crashes at the first radio call, and Ada, Krauser and Wesker take out the radio before it, as Leon does."},
                new String[] {
                    "Inventory items can still appear and disappear on some Mali phones with 60 FPS Full. Please say whether it also happens with 60 FPS Off.",
                    "On an Adreno 610 phone the GPU stopped (device lost) on a castle room change at Render Resolution 1.5×. Use 1× or lower there.",
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "Going back from the main menu to the title movie can freeze on some phones (seen on a moto g57). If it happens, please send the log."}),
        new Entry("Beta 13", "Infinite grenades, Auto Aim without the scope", "2026-11-15",
                new String[] {
                    "Cheats > Item Stack 31,999: every item in the case stacks up to 31,999 (ammo, herbs, sprays, grenades). Two of the same item stack when combined, so two green herbs stack instead of mixing.",
                    "Performance: the Reduce options are now Disable Effects, Disable Screen Filters and Disable Shadows, and each turns its whole category off. Disable Fog also removes the drifting fog sheets (the ones that turned black).",
                    "Performance > Draw Distance (Full, Medium, Short): the game stops drawing far trees, houses and enemies sooner. Short is faster but things pop in.",
                    "Low-End and Ultra Low presets redone for RE4, and they now lock the settings they set (Render Resolution and the overlay stay free).",
                    "Display Resolution: new 540p. Render Resolution is back to fixed steps (Match screen, 0.5×, 0.75×, 1×, 540p, 1.5×, 2×, 3×, 4×) and applies at once; Display Resolution applies after Restart.",
                    "Touch camera: new Camera Mode (Controls > Camera). Locked, the default, keeps the camera behind Leon: a sideways drag turns him and the camera together, even standing still, and up or down looks up or down; the left stick still walks. Default is the game's own camera, the old drag that only looks aside.",
                    "Controls are sorted into Gamepad, Touch Controls, Camera and Gyro Aim.",
                    "Display > Crosshair (Off, + or Dot) and Crosshair Size: a sight where the laser hits while aiming, shown even when the laser line is hard to see.",
                    "Skip Boot is now on by default (Performance): the game starts past the strap screen and the title intro.",
                    "Cheats > Auto Aim no longer turns the rifle scope: scopes aim by hand again. The option's name says so."},
                new String[] {
                    "Cheats > Infinite Ammo now also keeps grenades (hand, incendiary, flash). Before, they ran out from the second throw on.",
                    "Cheats > Infinite Ammo now also works for a weapon with its stock attached (TMP, Red9): before, it lost rounds.",
                    "Frameskip Always with 60 FPS off no longer halves the picture rate to 15 fps: it now skips only frames that ran late, like Auto. With 60 FPS Lite it still leaves out every other inserted picture.",
                    "60 FPS Full: items in the inventory no longer blink (menus are shown without inserted pictures), and far scenery no longer leaves a light jagged band along the horizon while the camera turns.",
                    "Fixed a crash after a room change seen on an OPPO phone with a PowerVR GPU (a file closed twice).",
                    "The Load screen no longer stretches across the whole screen as it fades out after a load.",
                    "Touch controls: while aiming, the left stick moves the sight too (it did nothing before).",
                    "Disable Effects (also turned on by Ultra Low) no longer hides the laser sight.",
                    "Frameskip Auto at 30 fps no longer stutters: it leaves a picture out only when the GPU is what holds the game back, not when the game's own work runs late."},
                new String[] {
                    "Going back from the main menu to the title movie can freeze on some phones (seen on a moto g57). If it happens, please send the log, and say whether it still happens with GX Thread off.",
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "With 60 FPS Full, enemies can judder when the phone falls behind. Use 60 FPS Lite or Off if you see it.",
                    "On some PowerVR phones (Samsung A04) the inventory background shows only in the top-right quarter.",
                    "Some Mali phones can freeze while screen recording or streaming.",
                    "Phones that lower their CPU clock when warm (many Xiaomi/Redmi) can still slow down in the village after a while."}),
        new Entry("Beta 12", "Crash fix 12 s after start, less CPU work", "2026-11-15",
                new String[] {
                    "The game does less CPU work per frame in number conversions and floating-point math, so slow and warm phones keep a higher frame rate."},
                new String[] {
                    "On some phones (seen on Infinix with Android 14 and 16) the game closed about 12 seconds after starting. A bug in a diagnostic log line caused it. Fixed.",
                    "If the game freezes, the log now also records what the graphics thread was doing, to find the freeze when going back from the main menu to the title movie."},
                new String[] {
                    "Going back from the main menu to the title movie can freeze on some phones (seen on a moto g57). If it happens, please send the log, and say whether it still happens with GX Thread off.",
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "On some PowerVR phones (Samsung A04) the inventory background shows only in the top-right quarter.",
                    "Some Mali phones can freeze while screen recording or streaming.",
                    "Phones that lower their CPU clock when warm (many Xiaomi/Redmi) can still slow down in the village after a while."}),
        new Entry("Beta 11", "Faster shader loading, Frameskip with 60 FPS Lite, steadier village", "2026-11-15",
                new String[] {
                    "Shader loading is much faster: about 4 s instead of 45 s on a Snapdragon 730, because identical shaders are now made once and shared. Later starts show \"Loading shaders\" while they load.",
                    "Frameskip now also works with 60 FPS Lite: it leaves out only the inserted pictures (Auto: when the phone falls behind; Always: every other one, 45 fps). It stays off with 60 FPS Full."},
                new String[] {
                    "Phones with two fast cores and slower others (Snapdragon 730/732G, e.g. Redmi Note 10 Pro) dropped to 10-15 FPS in the village: the picture was prepared on the slow cores. It now runs on the fast cores next to the game, so 30 and 60 FPS hold much steadier there.",
                    "The touch buttons were redrawn in full every frame while a stick moved, taking CPU and GPU time from the game. Each button is now drawn once and reused.",
                    "With 60 FPS on, a crash could happen while running and turning the camera fast in the village (the GPU stopped). Fixed.",
                    "The game needs less CPU work per frame (fewer hand-overs to the graphics thread) and the download is smaller again (about 31 MB)."},
                new String[] {
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "On some PowerVR phones (Samsung A04) the inventory background shows only in the top-right quarter.",
                    "Some Mali phones can freeze while screen recording or streaming.",
                    "Phones that lower their CPU clock when warm (many Xiaomi/Redmi) can still slow down in the village after a while."}),
        new Entry("Beta 10", "60 FPS Lite, shaders ready at start, Frameskip, smaller download", "2026-11-15",
                new String[] {
                    "Settings > Performance > 60 FPS is now Off, Lite or Full. Lite redraws only what moves (Leon, Ashley, enemies, doors) and moves the rest of the picture with the camera: much lighter on the GPU than Full, for phones that could not hold 60 before. Full is the 60 FPS from Beta 8. Those who had 60 FPS on get Full.",
                    "Every switch in the settings is now an On / Off choice like the others, and Display and Performance are sorted into groups (Screen, Gameplay, Minimap, Overlay; Preset, Frame Rate, Resolution and Heat, Effects, System).",
                    "The first start after installing, updating or loading the game file waits on a loading screen until the shaders are ready, so the game no longer stutters while they compile in the first minutes. Later starts go straight in.",
                    "Cheats > Auto QTE: the button prompts in cutscenes and fights press themselves, dodges (A+B, L+R) and button mashing alike.",
                    "Settings > Performance > Frameskip: Off, Auto (skips a picture only when the phone falls behind) or Always (draws every other picture). For slow phones; the game itself keeps its full speed. It is off while 60 FPS is on. It sits right under Preset.",
                    "Skip Boot is now off by default: tick it in Settings > Performance to skip the strap screen.",
                    "The APK is less than half the size (about 48 MB instead of 115 MB). The first start after installing unpacks the game for a few seconds (\"Preparing the game...\"); later starts are as quick as before.",
                    "Cheats > Auto Aim also works with the rifle scope: the sight starts on the nearest enemy's head.",
                    "Share Logs also sends very large logs (the start and the end, where a crash is written) instead of leaving them out."},
                new String[] {
                    "After restarting the game, the touch buttons sometimes did nothing for up to three minutes (until the shaders were rebuilt in the background). They now work from the strap screen on.",
                    "Leaving the Load menu a second time (back to the title) gave a black screen: the game's sound shutdown waited forever.",
                    "Separate Ways still had black bars in some places (the village) with Fill Screen on.",
                    "Aiming with the touch controls went up when dragging down (and down when dragging up). The sight now follows the finger again.",
                    "Separate Ways went black and crashed with Camera Distance on: its scenes were too heavy for the GPU with the wider view. Camera Distance now keeps the normal view in Separate Ways.",
                    "More shaders are prepared ahead, now also from Mali phones, so fewer stutters the first time an area loads."},
                new String[] {
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "On some PowerVR phones (Samsung A04) the inventory background shows only in the top-right quarter.",
                    "Some Mali phones can freeze while screen recording or streaming."}),
        new Entry("Beta 9", "Shader cache, laser color, camera distance, speedrun timer", "2026-11-13",
                new String[] {
                    "Settings > Display > Laser Color: red (the game's), blue, yellow or green for the laser sight and its dot.",
                    "Settings > Display > Camera Distance: Default, 1.5x or 2x, a wider view behind Leon as if the camera stood farther back. Cutscenes, the scope and menus keep the normal view.",
                    "Settings > Display > Speedrun Mode (test): a timer in the top right with the game's play time (IGT), real time since New Game (RTA) and each chapter's time, saved to speedrun.csv and sent with Share Logs. Cheats and Stage Select are off while it is on.",
                    "Cheats > Auto Aim: aiming starts on the nearest enemy and follows it for a moment (the game's own lock-on option).",
                    "With 60 FPS on, the in-between picture also smooths moving textures (water, lava), fades and the light from torches and lamps, which used to step at 30.",
                    "Settings > System > Share Shader Cache: sends the list of shaders your phone has used. Testers, please send it: a later version can prepare them ahead and stutter less the first time an area loads.",
                    "Shaders are prepared ahead from the testers' shader caches, and the prepared shaders are kept: the first start after installing takes longer, later starts are much quicker and new areas stutter less."},
                new String[] {
                    "With 60 FPS on, a quick tap on the touch buttons could be lost, so the title menu cursor sometimes would not move.",
                    "Aiming with a touch drag or the gyro went up and down the wrong way: the game's Aim option Normal aims down with the stick up. The sight now follows the finger and the phone, whatever that option says.",
                    "Closing the HOME Menu could crash the game (its sound thread fell behind and the shutdown failed).",
                    "Separate Ways kept its black bars and a smaller picture with Fill Screen on."},
                new String[] {
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "On some PowerVR phones (Samsung A04) the inventory background shows only in the top-right quarter.",
                    "Some Mali phones can freeze while screen recording or streaming."}),
        new Entry("Beta 8", "Smooth 60 FPS", "2026-11-12",
                new String[] {
                    "60 FPS is rebuilt: the game keeps its own 30 fps and the phone draws a picture between two of its frames. Ashley, events, doors and timers behave exactly as at 30. It is off after this update; turn it on in Performance. It needs about twice the GPU work and drops back to 30 by itself when the phone cannot keep up.",
                    "Settings > Controls > Check Gamepad: lists the connected gamepads and shows each button press, to see whether the phone gets the gamepad at all."},
                new String[] {
                    "A second, see-through copy of Leon and the scene above the picture where the game blurs the screen (Del Lago, explosions, low health): the blur's frame copy was squeezed to 86% of its height.",
                    "A Bluetooth gamepad that did nothing in the game (its media-key half, such as \"GamePadPlus V3 Consumer Control\", took player 1): every connected gamepad now controls Leon."},
                new String[] {
                    "With 60 FPS on, smoke, fire, blood and the menus still move at 30.",
                    "On some PowerVR phones (Samsung A04) the inventory background shows only in the top-right quarter.",
                    "Some Mali phones can freeze while screen recording or streaming."}),
        new Entry("Beta 7", "Touch camera and Separate Ways merchant", "2026-11-12",
                new String[] {},
                new String[] {
                    "Touch camera works like a thumb on the stick: hold the finger off where it landed to keep turning, lift it to let go. It always turns the way the finger is held (Invert Camera no longer reverses it), swings further the further the finger goes, and Camera Sensitivity sets how far a drag swings it. It no longer swings back when the finger stops or looks at the ceiling during a sideways drag.",
                    "Crash when buying weapons in Separate Ways with a save from Beta 4: Leon's Special Weapons are taken out of Ada's merchant even with the cheat off."},
                new String[] {
                    "On some PowerVR phones (Samsung A04) the inventory background shows only in the top-right quarter.",
                    "With 60 FPS on, Ashley floats up and some events can get stuck (the Camp Key door).",
                    "Some Mali phones can freeze while screen recording or streaming."}),
        new Entry("Beta 6", "Puzzles, character shine and a safer 60 FPS", "2026-11-12",
                new String[] {
                    "The Ashley button shows two people.",
                    "60 FPS (Experimental) asks first: a warning lists its known problems, and the game restarts to turn it on."},
                new String[] {
                    "Reduce Effects no longer hides puzzle lights, switches and lasers: it pauses in every puzzle, terminal and laser room (the church symbols first).",
                    "Leon's, Ashley's and the Ganados' hair is no longer see-through or dark on phones: the graphics buffers were too small for RE4 and split every frame.",
                    "Fewer GPU submits a frame on every phone, from the same buffer fix.",
                    "Reduce Effects keeps the lit parts of models.",
                    "60 FPS is off after this update, even if it was on before."},
                new String[] {
                    "With 60 FPS on, Ashley floats up and some events can get stuck (the Camp Key door).",
                    "Some Mali phones can freeze while screen recording or streaming.",
                    "Item glows may still be hidden with Reduce Effects on."}),
        new Entry("Beta 5", "Fill Screen without Real Widescreen", "2026-11-12",
                new String[] {"While R or L is held, dragging anywhere aims."},
                new String[] {
                    "Real Widescreen is gone: the picture is stretched as a whole, so HUD and world line up.",
                    "Crash at El Gigante (chapter 1-3).",
                    "Freeze when buying weapons in Separate Ways: Special Weapons now stocks only Leon's merchant.",
                    "Fill Screen works again; the typewriter save screen and the merchant highlight show correctly."},
                new String[] {}),
        new Entry("Beta 3", "Minimap, auto save and cheats", "2026-11-12",
                new String[] {
                    "Minimap overlay.",
                    "Auto save of each room to FILE 20, with a warning on screen.",
                    "Cheats: infinite ammo and grenades, Special Weapons at the merchant, Max Money.",
                    "Gyro aim."},
                new String[] {
                    "Crashes in chapters 1-2 and 1-4.",
                    "Less CPU work per frame; GX Thread is on by default on phones with 4 or more cores.",
                    "The GPU % in the overlay is measured on the GPU."},
                new String[] {}),
        new Entry("Beta 1", "First beta", "2026-11-11",
                new String[] {
                    "Reduce Shadows, Reduce Screen Filters and Reduce Effects, in the Low-End presets.",
                    "Fill Screen without the black bars.",
                    "60 FPS (Experimental), back to 30 in cutscenes.",
                    "Classic Controller layout on the touch screen, so the game aims with the laser."},
                new String[] {"Soft reset no longer hangs."},
                new String[] {}),
        new Entry("0.0.1", "Resident Evil 4 Wii: first build", "2026-11-11",
                new String[] {"Boots RB4E08 and plays the main game on Windows."},
                new String[] {},
                new String[] {"The Android launcher still carries parts of the port it was copied from (save backup)."}),
    };

    /** The release shows its own notes from 1.0 on; the Beta keeps the Beta history too. */
    private static final Entry[] ENTRIES = BuildConfig.BETA ? betaEntries() : releaseEntries();

    /** The Beta's history: everything after the release's own notes. */
    private static Entry[] betaEntries() {
        for (int i = 0; i < ALL.length; ++i) {
            if (ALL[i].version.equals(BetaGate.RELEASE_VERSION)) return java.util.Arrays.copyOfRange(ALL, i + 1, ALL.length);
        }
        return ALL;
    }

    /** The release: its own notes, from 1.0 on (newer releases go above 1.0). */
    private static Entry[] releaseEntries() {
        for (int i = 0; i < ALL.length; ++i) {
            if (ALL[i].version.equals(BetaGate.RELEASE_VERSION)) return java.util.Arrays.copyOf(ALL, i + 1);
        }
        return ALL;
    }

    /** The build installed: its notes are shown once. */
    private static String build(Activity activity) {
        try {
            return activity.getPackageManager().getPackageInfo(activity.getPackageName(), 0).getLongVersionCode()
                    + ":" + ENTRIES[0].title;
        } catch (Exception e) {
            return ENTRIES[0].title;
        }
    }

    /** After an install or update: the screen, on the newest version, once. */
    static void showIfNew(Activity activity, AppSettings settings) {
        final String build = build(activity);
        if (build.equals(settings.notesSeen())) return;
        settings.setNotesSeen(build);
        showAll(activity);
    }

    /** As above, with `after` run once it is closed. False (and `after` not run) when nothing is new. */
    static boolean showIfNew(Activity activity, AppSettings settings, Runnable after) {
        final String build = build(activity);
        if (build.equals(settings.notesSeen())) return false;
        settings.setNotesSeen(build);
        final ReleaseNotes notes = new ReleaseNotes(activity);
        notes.dialog.setOnDismissListener(d -> after.run());
        notes.dialog.show();
        return true;
    }

    /** The full screen, on the newest version. */
    static void showAll(Activity activity) {
        new ReleaseNotes(activity).dialog.show();
    }

    // --- the screen (same layout and look as SettingsMenu) ---------------------------------------

    private final Activity activity;
    private final Dialog dialog;
    private final LinearLayout nav;
    private final LinearLayout rows;
    private final ScrollView rowsScroll;

    private ReleaseNotes(Activity activity) {
        this.activity = activity;

        // Upright page: the title, a sideways strip of versions, the chosen version's notes, Done in view.
        final TextView title = text(Tr.t("What's New"), 24, Color.WHITE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        final TextView installed = text(Tr.t("Installed: RE4 ") + Updater.displayVersion(activity), 12,
                LauncherActivity.MUTED);
        installed.setPadding(0, dp(2), 0, dp(10));
        nav = new LinearLayout(activity);
        nav.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < ENTRIES.length; ++i) {
            final int index = i;
            final LinearLayout item = new LinearLayout(activity);
            item.setOrientation(LinearLayout.VERTICAL);
            item.setPadding(dp(14), dp(8), dp(14), dp(8));
            item.setClickable(true);
            item.setOnClickListener(v -> showEntry(index));
            final TextView name = text(ENTRIES[i].version, 15, Color.WHITE);
            name.setTypeface(LauncherActivity.MEDIUM);
            item.addView(name);
            item.addView(text(i == 0 ? Tr.t("this version") : ENTRIES[i].date, 11, LauncherActivity.MUTED));
            final LinearLayout.LayoutParams itemParams = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
            if (i > 0) itemParams.leftMargin = dp(6);
            nav.addView(item, itemParams);
        }
        final HorizontalScrollView navScroll = new HorizontalScrollView(activity);
        navScroll.setHorizontalScrollBarEnabled(false);
        navScroll.addView(nav);

        rows = new LinearLayout(activity);
        rows.setOrientation(LinearLayout.VERTICAL);
        rows.setPadding(0, dp(14), 0, 0);
        rowsScroll = new ScrollView(activity);
        rowsScroll.setVerticalScrollBarEnabled(false);
        rowsScroll.addView(rows);

        final TextView done = text(Tr.t("Done"), 17, Color.WHITE);
        done.setTypeface(Typeface.DEFAULT_BOLD);
        done.setGravity(Gravity.CENTER);
        done.setPadding(0, dp(12), 0, dp(12));
        done.setBackground(rounded(LauncherActivity.ACCENT, dp(24)));

        final LinearLayout page = new LinearLayout(activity);
        page.setOrientation(LinearLayout.VERTICAL);
        page.setBackgroundColor(LauncherActivity.BACKGROUND);
        page.addView(title);
        page.addView(installed);
        page.addView(navScroll, matchWidth(0));
        page.addView(rowsScroll, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));
        page.addView(done, matchWidth(dp(10)));

        dialog = new Dialog(activity, android.R.style.Theme_DeviceDefault_NoActionBar_Fullscreen);
        dialog.setContentView(page);
        // Bars stay visible (like the launcher); the page keeps clear of them.
        SystemBars.edgeToEdge(dialog.getWindow());
        page.setOnApplyWindowInsetsListener((v, insets) -> {
            final android.graphics.Insets bars = SystemBars.bars(insets, false);
            v.setPadding(dp(16) + bars.left, dp(16) + bars.top, dp(16) + bars.right, dp(16) + bars.bottom);
            return SystemBars.consumed(insets);
        });
        done.setOnClickListener(v -> dialog.dismiss());
        showEntry(0);
    }


    private void showEntry(int index) {
        for (int i = 0; i < ENTRIES.length; ++i) {
            nav.getChildAt(i).setBackground(i == index ? rounded(LauncherActivity.RAISED, dp(16)) : null);
        }
        rows.removeAllViews();
        final Entry e = ENTRIES[index];
        final TextView heading = text(e.version, 22, Color.WHITE);
        heading.setTypeface(Typeface.DEFAULT_BOLD);
        rows.addView(heading);
        final TextView about = text(Tr.t(e.title) + " · " + e.date, 13, LauncherActivity.MUTED);
        about.setPadding(0, dp(2), 0, 0);
        rows.addView(about);
        group(Tr.t("Added"), "+", LauncherActivity.ACCENT, e.added);
        group(Tr.t("Fixed"), "✓", LauncherActivity.GREEN, e.fixed);
        group(Tr.t("Known issues"), "!", Sheet.WARNING_TEXT, e.known);
        rowsScroll.scrollTo(0, 0);
    }

    /** A label, then one card per change, each with its mark on the left. */
    private void group(String label, String mark, int markColor, String[] lines) {
        if (lines.length == 0) return;
        final TextView title = text(label, 13, LauncherActivity.MUTED);
        title.setTypeface(LauncherActivity.MEDIUM);
        rows.addView(title, matchWidth(dp(18)));
        for (String line : lines) {
            final LinearLayout card = new LinearLayout(activity);
            card.setOrientation(LinearLayout.HORIZONTAL);
            card.setGravity(Gravity.CENTER_VERTICAL);
            card.setPadding(dp(18), dp(14), dp(14), dp(14));
            card.setBackground(rounded(LauncherActivity.SURFACE, dp(18)));
            final TextView markView = text(mark, 16, markColor);
            markView.setTypeface(Typeface.DEFAULT_BOLD);
            markView.setGravity(Gravity.CENTER);
            card.addView(markView, new LinearLayout.LayoutParams(dp(22), LinearLayout.LayoutParams.WRAP_CONTENT));
            final TextView words = text(Tr.t(line), 15, Color.WHITE);
            final LinearLayout.LayoutParams wordsParams =
                    new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
            wordsParams.leftMargin = dp(10);
            card.addView(words, wordsParams);
            rows.addView(card, matchWidth(dp(8)));
        }
    }

    private TextView text(String value, int sp, int color) {
        final TextView view = new TextView(activity);
        view.setText(value);
        view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        view.setTextColor(color);
        return view;
    }

    private static GradientDrawable rounded(int color, int radius) {
        final GradientDrawable shape = new GradientDrawable();
        shape.setCornerRadius(radius);
        shape.setColor(color);
        return shape;
    }

    private static LinearLayout.LayoutParams matchWidth(int topMargin) {
        final LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = topMargin;
        return params;
    }

    private int dp(int value) {
        return Math.round(value * activity.getResources().getDisplayMetrics().density);
    }
}
