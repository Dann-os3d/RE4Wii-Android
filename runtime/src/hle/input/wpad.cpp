#include "frame_input.h"
#include "abi_bridge.h"
#include "hle_stubs.h"
#include "memory.h"
#include "hle/controller_status_contract.h"
#include "wii_remote_input.h"

#include <dolphin/pad.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_timer.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

void NandQueueIosCallback(uint32_t callbackPtr, int32_t result, uint32_t callbackArg);

namespace {

constexpr uint32_t kDefaultWorkMemSize = 0x20000;
constexpr uint8_t kDefaultDpdSensitivity = 3;
constexpr int32_t kStatusOk = 0;

struct WpadStubState {
    bool initSubRan = false;
    bool simpleSyncActive = false;
    uint32_t syncDeviceCallback = 0;
    uint32_t workMemSize = kDefaultWorkMemSize;
    uint8_t dpdSensitivity = kDefaultDpdSensitivity;
    WpadContract::State contract{};
};

WpadStubState g_state{};

void InvokeWpadCallback(uint32_t callback, uint32_t chan, int32_t result)
{
    if (callback == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callback)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = chan;
    cpu.gpr[4] = static_cast<uint32_t>(result);
    InvokeIndirectCpu(callback, &cpu);
}

int32_t InitializeWpadLibrary()
{
    g_state.contract.Initialize();
    // WPADIsMotorEnabled (0x801CC82C) reads s_motorMode at r13 - 24452 (0x8043EA9C), normally
    // populated by WPADInit from SCGetMotorMode(); mark motor enabled since WPADInit is HLE'd.
    Memory::Write32(0x8043EA9Cu, 1u);
    return kStatusOk;
}

// The async WPAD entry points all report their outcome to the guest callback and
// then return the same value.
int32_t CompleteWpadRequest(uint32_t chan, uint32_t callback, int32_t result)
{
    InvokeWpadCallback(callback, chan, result);
    return result;
}

} // namespace

extern "C" int32_t WPADGetStatus_HLE()
{
    // RVL::WPADGetStatus takes no channel arg; it reports global WUD library state.
    // Reading r3 here would leak a caller's stale register value into the result.
    return g_state.contract.GetLibraryStatus();
}

extern "C" uint32_t WPADGetDpdSensitivity_HLE()
{
    return static_cast<uint32_t>(g_state.dpdSensitivity);
}

extern "C" int32_t WPADInitSub_HLE()
{
    if (!g_state.initSubRan) {
        g_state.initSubRan = true;
        return InitializeWpadLibrary();
    }
    return kStatusOk;
}

extern "C" int32_t WPADInit_HLE()
{
    return InitializeWpadLibrary();
}
// RE4: WPADInit = 0x801CAA2C (called by KPADInit 0x8020BDEC; calls WUDInit 0x801D7240, then sets the
// sensor-bar GPIO bit at 0xCD0000C0). WPADGetStatus 0x801CAC90 tail-calls the hooked WUDGetStatus.
PPC_NATIVE_OVERRIDE(801CAA2C, WPADInit_HLE, int32_t, (), ());

extern "C" int32_t WUDGetStatus_HLE()
{
    return WpadContract::kStatusReady;
}
PPC_NATIVE_OVERRIDE(801D7858, WUDGetStatus_HLE, int32_t, (), ());

// WPADGetDataFormat reads the per-channel format set by WPADSetDataFormat. Can't reuse the
// translated SDK implementation: it dereferences Bluetooth control blocks that HLE'd WPADInit
// never constructs.
extern "C" int32_t WPADGetDataFormat_HLE(uint32_t chan)
{
    return g_state.contract.GetDataFormat(chan);
}

// WPADSetDataFormat: records the per-channel data format the game asked for.
extern "C" int32_t WPADSetDataFormat_HLE(uint32_t chan, int32_t format)
{
    return g_state.contract.SetDataFormat(chan, format);
}
PPC_NATIVE_OVERRIDE(801CC4BC, WPADSetDataFormat_HLE, int32_t, (uint32_t chan, int32_t format), (chan, format));

// Connect / extension callbacks. On the console WPAD calls the extension callback once the remote
// reports its attachment (WPAD_DEV_FREESTYLE for a Nunchuk); RE4 registers one per channel after a
// successful WPADProbe and waits for it before leaving its "Connect the Nunchuk" screen. The call is
// deferred to the next WPADProbe/KPADRead: RE4 stores its own "waiting" flag right after the
// registration returns, which an immediate call would precede.
namespace {
uint32_t g_connectCallback[WpadContract::kChannelCount] = {};
uint32_t g_extensionCallback[WpadContract::kChannelCount] = {};
bool g_extensionPending[WpadContract::kChannelCount] = {};
bool g_extensionFlushing = false;

uint32_t ExtensionType(uint32_t chan)
{
    const WiiRemoteInput::Kind kind = WiiRemoteInput::EffectiveKind(chan);
    if (kind == WiiRemoteInput::Kind::RemoteWithNunchuk) return 1u;
    if (kind == WiiRemoteInput::Kind::RemoteWithClassic) return 2u;
    return WpadContract::kExtensionCore;
}
} // namespace

void WpadFlushExtensionCallbacks()
{
    if (g_extensionFlushing) {
        return;
    }
    g_extensionFlushing = true;
    for (uint32_t chan = 0; chan < WpadContract::kChannelCount; ++chan) {
        if (!g_extensionPending[chan]) {
            continue;
        }
        g_extensionPending[chan] = false;
        if (WiiRemoteInput::IsRemoteChannel(chan)) {
            InvokeWpadCallback(g_extensionCallback[chan], chan, static_cast<int32_t>(ExtensionType(chan)));
        }
    }
    g_extensionFlushing = false;
}

extern "C" uint32_t WPADSetConnectCallback_HLE(uint32_t chan, uint32_t callback)
{
    if (chan >= WpadContract::kChannelCount) {
        return 0;
    }
    const uint32_t previous = g_connectCallback[chan];
    g_connectCallback[chan] = callback;
    return previous;
}
PPC_NATIVE_OVERRIDE(801CC3A4, WPADSetConnectCallback_HLE, uint32_t, (uint32_t chan, uint32_t callback), (chan, callback));

extern "C" uint32_t WPADSetExtensionCallback_HLE(uint32_t chan, uint32_t callback)
{
    if (chan >= WpadContract::kChannelCount) {
        return 0;
    }
    const uint32_t previous = g_extensionCallback[chan];
    g_extensionCallback[chan] = callback;
    g_extensionPending[chan] = callback != 0;
    return previous;
}
PPC_NATIVE_OVERRIDE(801CC40C, WPADSetExtensionCallback_HLE, uint32_t, (uint32_t chan, uint32_t callback), (chan, callback));

// WPADProbe: reports the extension type of a Bluetooth remote on `chan`, or no controller.
extern "C" int32_t WPADProbe_HLE(uint32_t chan, uint32_t typePtr)
{
    if (chan >= WpadContract::kChannelCount) {
        return WpadContract::kErrorBadChannel;
    }
    WpadFlushExtensionCallbacks();

    // Drive the rescan state machine here too: a reconnect probe can arrive
    // before the next PADRead, and only Poll() brings a dropped remote back.
    WiiRemoteInput::Poll();

    if (FrameInput::Active()) {
        // Deterministic mode: connections change only at frame boundaries, like the input itself.
        const FrameInput::Remote& remote = FrameInput::Get(chan);
        if (typePtr != 0) {
            uint32_t type = WpadContract::kExtensionCore;
            if (remote.connected && remote.kind == WiiRemoteInput::Kind::RemoteWithNunchuk) type = 1u;
            if (remote.connected && remote.kind == WiiRemoteInput::Kind::RemoteWithClassic) type = 2u;
            Memory::Write32(typePtr, type);
        }
        return remote.connected ? kStatusOk : WpadContract::kErrorNoController;
    }

    // A real Bluetooth remote: WPAD_DEV_CORE (0) for a bare remote,
    // WPAD_DEV_FREESTYLE (1) with a Nunchuk, WPAD_DEV_CLASSIC (2) with a Classic
    // Controller. The game reads the type from here (not from
    // KPADStatus.dev_type) to pick its control scheme, and re-reads it when it
    // changes, which is what makes an extension swap mid-game work like on the
    // console. EffectiveKind keeps the last type through SDL's re-creation of
    // the joystick after a swap.
    const WiiRemoteInput::Kind kind = WiiRemoteInput::EffectiveKind(chan);
    if (WiiRemoteInput::IsRemoteChannel(chan)) {
        if (typePtr != 0) {
            uint32_t type = WpadContract::kExtensionCore;
            if (kind == WiiRemoteInput::Kind::RemoteWithNunchuk) type = 1u;
            if (kind == WiiRemoteInput::Kind::RemoteWithClassic) type = 2u;
            Memory::Write32(typePtr, type);
        }
        return kStatusOk;
    }
    if (typePtr != 0) {
        Memory::Write32(typePtr, WpadContract::kExtensionCore);
    }
    return WpadContract::kErrorNoController;
}
PPC_NATIVE_OVERRIDE(801CC2B0, WPADProbe_HLE, int32_t, (uint32_t chan, uint32_t typePtr), (chan, typePtr));

namespace {

std::atomic<bool> g_wpadRumbleEnabled{true};
std::array<std::atomic<uint32_t>, WpadContract::kChannelCount> g_motorState{};
// Channel 0 packed rumble state for Android polling: bits 0..3 = last 4 motor samples, bits 8..31 = sample counter.
std::atomic<uint32_t> g_rumblePacked{0};

#if !defined(__ANDROID__)
std::array<bool, WpadContract::kChannelCount> g_desktopMotorOn{};
std::array<uint64_t, WpadContract::kChannelCount> g_desktopMotorRefreshMs{};
constexpr uint16_t kDesktopRumbleLow = 0xA000;
constexpr uint16_t kDesktopRumbleHigh = 0xA000;
constexpr uint32_t kDesktopRumbleDurationMs = 250;
constexpr uint64_t kDesktopRumbleRefreshMs = 100;

SDL_Gamepad* GamepadForWpadChannel(uint32_t chan)
{
    const s32 index = PADGetIndexForPort(chan);
    if (index >= 0) {
        if (SDL_Gamepad* gp = PADGetSDLGamepadForIndex(static_cast<u32>(index))) {
            return gp;
        }
    }
    if (chan == 0) {
        // Player 1 merges any connected pad in VirtualRemote::Sample; fall back to the first open gamepad.
        for (u32 i = 0; i < PAD_MAX_CONTROLLERS; ++i) {
            if (SDL_Gamepad* gp = PADGetSDLGamepadForIndex(i)) {
                return gp;
            }
        }
    }
    return nullptr;
}

void ApplyDesktopRumble(uint32_t chan, bool on)
{
    if (chan >= WpadContract::kChannelCount) {
        return;
    }
    const uint64_t nowMs = SDL_GetTicks();
    const bool wasOn = g_desktopMotorOn[chan];
    if (on) {
        if (!wasOn || nowMs - g_desktopMotorRefreshMs[chan] >= kDesktopRumbleRefreshMs) {
            if (SDL_Gamepad* gp = GamepadForWpadChannel(chan)) {
                SDL_RumbleGamepad(gp, kDesktopRumbleLow, kDesktopRumbleHigh, kDesktopRumbleDurationMs);
            }
            g_desktopMotorOn[chan] = true;
            g_desktopMotorRefreshMs[chan] = nowMs;
        }
    } else if (wasOn) {
        if (SDL_Gamepad* gp = GamepadForWpadChannel(chan)) {
            SDL_RumbleGamepad(gp, 0, 0, 0);
        }
        g_desktopMotorOn[chan] = false;
        g_desktopMotorRefreshMs[chan] = 0;
    }
}
#endif

} // namespace

extern "C" void WPAD_HLE_StopAllMotors()
{
    for (uint32_t i = 0; i < WpadContract::kChannelCount; ++i) {
        g_motorState[i].store(0, std::memory_order_relaxed);
#if !defined(__ANDROID__)
        ApplyDesktopRumble(i, false);
#endif
    }
#if !defined(__ANDROID__)
    for (u32 i = 0; i < PAD_MAX_CONTROLLERS; ++i) {
        if (SDL_Gamepad* gp = PADGetSDLGamepadForIndex(i)) {
            SDL_RumbleGamepad(gp, 0, 0, 0);
        }
    }
#endif
}

extern "C" void WPAD_HLE_SetRumbleEnabled(bool enabled)
{
    g_wpadRumbleEnabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        WPAD_HLE_StopAllMotors();
    }
}

extern "C" uint32_t WPAD_HLE_GetRumbleState()
{
    return g_rumblePacked.load(std::memory_order_relaxed);
}

extern "C" void WPADControlMotor_HLE(uint32_t chan, uint32_t command)
{
    if (chan >= WpadContract::kChannelCount) {
        return;
    }
    const uint32_t on = (command != 0) ? 1u : 0u;
    const uint32_t prev = g_motorState[chan].exchange(on, std::memory_order_relaxed);

    static const bool s_logMotor = []() {
        const char* v = std::getenv("RE4_WPAD_MOTOR_LOG");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    if (s_logMotor && (on != 0 || prev != 0)) {
        static std::atomic<int> s_motorLogCount{0};
        const int n = s_motorLogCount.fetch_add(1, std::memory_order_relaxed);
        if (n < 20) {
            std::fprintf(stderr, "[wpad] WPADControlMotor_HLE #%d chan=%u command=%u (prev=%u)\n",
                         n + 1, chan, command, prev);
        }
    }

    if (chan == 0) {
        const uint32_t oldPacked = g_rumblePacked.load(std::memory_order_relaxed);
        const uint32_t bits = ((oldPacked & 0x7u) << 1) | on;
        const uint32_t count = ((oldPacked >> 8) + 1u) & 0x00FFFFFFu;
        g_rumblePacked.store((count << 8) | bits, std::memory_order_relaxed);
    }

#if !defined(__ANDROID__)
    const bool allow = g_wpadRumbleEnabled.load(std::memory_order_relaxed);
    ApplyDesktopRumble(chan, allow && on != 0);
#endif
}
PPC_NATIVE_OVERRIDE(801CC72C, WPADControlMotor_HLE, void, (uint32_t chan, uint32_t command), (chan, command));

// The game's per-frame vibration update (0x8012B44C) stops all rumble when the controller type
// (r13 - 26660 = 0x8043E1FC) is 2 (Classic Controller: no motor on a real Wii) and only drives
// WPADControlMotor when it is 1 (Wii Remote). We always play with the Classic Controller, so the
// type reads as 1 for this one call; nothing else in the function looks at it.
extern "C" void func_8012B44C(CpuContext* ctx);
extern "C" void WpadVibMove_8012B44C(CpuContext* ctx)
{
    constexpr uint32_t kControllerType = 0x8043E1FCu;
    const uint32_t type = Memory::Read32(kControllerType);
    const bool swap = type == 2u && g_wpadRumbleEnabled.load(std::memory_order_relaxed);
    if (swap) {
        Memory::Write32(kControllerType, 1u);
    }
    func_8012B44C(ctx);
    if (swap) {
        Memory::Write32(kControllerType, type);
    }
}
REGISTER_NATIVE_FUNCTION_AS(0x8012B44C, WpadVibMove_8012B44C, "WpadVibMove_8012B44C");

extern "C" int32_t WPADGetInfoAsync_HLE(uint32_t chan, uint32_t infoPtr, uint32_t callback)
{
    if (chan >= WpadContract::kChannelCount) {
        return CompleteWpadRequest(chan, callback, WpadContract::kErrorBadChannel);
    }

    (void)infoPtr;
    return CompleteWpadRequest(chan, callback, WpadContract::kErrorNoController);
}

extern "C" int32_t WPADControlLed_HLE(uint32_t chan, uint32_t ledMask, uint32_t callback)
{
    if (chan >= WpadContract::kChannelCount) {
        return CompleteWpadRequest(chan, callback, WpadContract::kErrorBadChannel);
    }
    (void)ledMask;
    return CompleteWpadRequest(chan, callback, WpadContract::kErrorNoController);
}

extern "C" int32_t WPADStartSimpleSync_HLE()
{
    if (g_state.simpleSyncActive) {
        return 0;
    }
    g_state.simpleSyncActive = true;
    return 1;
}

// due to multiplayer controller screen hle this to avoid startsyncdevice to return fail every frame
// causing you to get softlocked in the game
extern "C" int32_t WPADStopSimpleSync_HLE()
{
    if (g_state.simpleSyncActive) {
        g_state.simpleSyncActive = false;
        const uint32_t callback = g_state.syncDeviceCallback;
        if (callback != 0 && TranslatedFunctionRegistry::FindByAddressPtr(callback)) {
            NandQueueIosCallback(callback, 1, 0); // callback(WUD_SYNC_DONE, devicesSynced=0)
        }
    }
    return 1;
}

extern "C" uint32_t WPADSetSyncDeviceCallback_HLE(uint32_t callback)
{
    const uint32_t previous = g_state.syncDeviceCallback;
    g_state.syncDeviceCallback = callback;
    return previous;
}
