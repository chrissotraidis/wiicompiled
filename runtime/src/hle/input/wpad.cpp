#include "hle_stubs.h"
#include "memory.h"
#include "hle/controller_status_contract.h"
#include "wii_remote_input.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#if defined(__ANDROID__)
#include <aurora/input.hpp>
#include "kartpad/android/controller_mapping.hpp"
#include "kartpad/android/gamepad_contract.h"
#endif

void NandQueueIosCallback(uint32_t callbackPtr, int32_t result, uint32_t callbackArg);
extern "C" bool KPAD_IsKeyboardChannelConnected(uint32_t chan);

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

#if defined(__ANDROID__)
// Input::WiiController::HasRumble (0x805228DC) is false for the Classic
// Controller type, so Mario Kart Wii never asks a Classic Controller to rumble,
// and Android controllers reach the game as Classic Controllers. Point that
// vtable slot at an existing translated "return true" (GameScene::vf_0x2c);
// KartPad's Rumble setting still gates WPADControlMotor. A native override at
// 0x805228DC would contradict the pack's generated indirect-dispatch table.
constexpr uint32_t kWiiControllerVtable = 0x808B2E90u;
constexpr uint32_t kWiiControllerHasRumble = 0x805228DCu;
constexpr uint32_t kTranslatedReturnTrue = 0x8051B798u;
bool g_classicRumbleEnabled = false;

void EnableClassicControllerRumble()
{
    if (g_classicRumbleEnabled || !Memory::Contains(kWiiControllerVtable, 0x80)) {
        return;
    }
    for (uint32_t slot = kWiiControllerVtable; slot < kWiiControllerVtable + 0x80; slot += 4) {
        if (Memory::Read32(slot) == kWiiControllerHasRumble) {
            Memory::Write32(slot, kTranslatedReturnTrue);
            g_classicRumbleEnabled = true;
            std::fprintf(stderr, "[input] Classic Controller rumble enabled (vtable slot 0x%08X)\n", slot);
            return;
        }
    }
}
#endif

void InvokeWpadCallback(uint32_t callback, uint32_t chan, int32_t result)
{
    if (callback == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callback)) {
        return;
    }
    CpuContext* active = g_currentCpuContext ? g_currentCpuContext : &GetPersistentCpuContext();
    CpuContext callbackCpu = *active;
    callbackCpu.gpr[3] = chan;
    callbackCpu.gpr[4] = static_cast<uint32_t>(result);
    CpuContextScope scope(&callbackCpu);
    InvokeIndirectCpu(callback, &callbackCpu);
}

int32_t InitializeWpadLibrary()
{
    g_state.contract.Initialize();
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
PPC_NATIVE_OVERRIDE(801BF64C, WPADGetStatus_HLE, int32_t, (), ());

extern "C" uint32_t WPADGetDpdSensitivity_HLE()
{
    return static_cast<uint32_t>(g_state.dpdSensitivity);
}
PPC_NATIVE_OVERRIDE(801C329C, WPADGetDpdSensitivity_HLE, uint32_t, (), ());

extern "C" int32_t WPADInitSub_HLE()
{
    if (!g_state.initSubRan) {
        g_state.initSubRan = true;
        return InitializeWpadLibrary();
    }
    return kStatusOk;
}
PPC_NATIVE_OVERRIDE(801BF3B4, WPADInitSub_HLE, int32_t, (), ());

extern "C" int32_t WPADInit_HLE()
{
    return InitializeWpadLibrary();
}
PPC_NATIVE_OVERRIDE(801BF5C4, WPADInit_HLE, int32_t, (), ());

extern "C" int32_t WUDGetStatus_HLE()
{
    return WpadContract::kStatusReady;
}
PPC_NATIVE_OVERRIDE(801CDB84, WUDGetStatus_HLE, int32_t, (), ());

// WPADGetDataFormat: the format KPAD runs the attached extension in (WPAD_FMT_*_ACC_DPD).
// WPADClampStick keys off it. Can't reuse the translated SDK implementation: it dereferences
// Bluetooth control blocks that HLE'd WPADInit never constructs.
extern "C" int32_t WPADGetDataFormat_HLE(uint32_t chan)
{
    const int32_t status = g_state.contract.GetDataFormat(chan);
    if (status < 0) {
        return status;
    }
    switch (WiiRemoteInput::EffectiveKind(chan)) {
    case WiiRemoteInput::Kind::RemoteWithNunchuk: return 5;
    case WiiRemoteInput::Kind::RemoteWithClassic: return 8;
    default: return 2;
    }
}
PPC_NATIVE_OVERRIDE(801C0B54, WPADGetDataFormat_HLE, int32_t, (uint32_t chan), (chan));

// WPADSetDataFormat: records the per-channel data format the game asked for.
extern "C" int32_t WPADSetDataFormat_HLE(uint32_t chan, int32_t format)
{
    if (chan >= WpadContract::kChannelCount) {
        return WpadContract::kErrorBadChannel;
    }
    if (!g_state.contract.IsInitialized()) {
        return WpadContract::kErrorNotReady;
    }
    (void)format;
    return (WiiRemoteInput::IsRemoteChannel(chan) || KPAD_IsKeyboardChannelConnected(chan))
               ? kStatusOk
               : WpadContract::kErrorNoController;
}
PPC_NATIVE_OVERRIDE(801C0B9C, WPADSetDataFormat_HLE, int32_t, (uint32_t chan, int32_t format), (chan, format));

// WPADProbe: reports the extension type of a Bluetooth remote on `chan`, or no controller.
extern "C" int32_t WPADProbe_HLE(uint32_t chan, uint32_t typePtr)
{
#if defined(__ANDROID__)
    EnableClassicControllerRumble();
#endif
    if (chan >= WpadContract::kChannelCount) {
        return WpadContract::kErrorBadChannel;
    }

    // Drive the rescan state machine here too: a reconnect probe can arrive
    // before the next PADRead, and only Poll() brings a dropped remote back.
    WiiRemoteInput::Poll();

    // A real Bluetooth remote: WPAD_DEV_CORE (0) for a bare remote,
    // WPAD_DEV_FREESTYLE (1) with a Nunchuk, WPAD_DEV_CLASSIC (2) with a Classic
    // Controller. The game reads the type from here (not from
    // KPADStatus.dev_type) to pick its control scheme, and re-reads it when it
    // changes, which is what makes an extension swap mid-game work like on the
    // console. EffectiveKind keeps the last type through SDL's re-creation of
    // the joystick after a swap.
    const WiiRemoteInput::Kind kind = WiiRemoteInput::EffectiveKind(chan);
    if (WiiRemoteInput::IsRemoteChannel(chan)) {
        if (typePtr != 0 && Memory::Contains(typePtr, 4)) {
            uint32_t type = WpadContract::kExtensionCore;
            if (kind == WiiRemoteInput::Kind::RemoteWithNunchuk) type = 1u;
            if (kind == WiiRemoteInput::Kind::RemoteWithClassic) type = 2u;
            Memory::Write32(typePtr, type);
        }
        return kStatusOk;
    }
    if (typePtr != 0 && Memory::Contains(typePtr, 4)) {
        Memory::Write32(typePtr, WpadContract::kExtensionClassic);
    }
    return KPAD_IsKeyboardChannelConnected(chan) ? kStatusOk :
                                                  WpadContract::kErrorNoController;
}
PPC_NATIVE_OVERRIDE(801C0990, WPADProbe_HLE, int32_t, (uint32_t chan, uint32_t typePtr), (chan, typePtr));

extern "C" void WPADControlMotor_HLE(uint32_t chan, uint32_t command)
{
#if defined(__ANDROID__)
    const float strength = kartpad::android::ControllerRumbleStrength();
    const bool requested = kartpad::android::WpadMotorCommandEnablesRumble(command) &&
                           kartpad::android::ControllerRumbleEnabled() && strength > 0.0f;
    const bool rumbled = aurora::input::set_standard_gamepad_rumble(chan, chan == 0, requested, strength);
    if (chan == 0) {
        kartpad::android::SetDeviceRumble(kartpad::android::DeviceRumbleActive(
            requested, rumbled, aurora::input::standard_gamepad_connected(0, true)));
    }
#else
    (void)chan;
    (void)command;
#endif
}
PPC_NATIVE_OVERRIDE(801C0EC4, WPADControlMotor_HLE, void, (uint32_t chan, uint32_t command), (chan, command));

extern "C" int32_t WPADGetInfoAsync_HLE(uint32_t chan, uint32_t infoPtr, uint32_t callback)
{
    if (chan >= WpadContract::kChannelCount) {
        return CompleteWpadRequest(chan, callback, WpadContract::kErrorBadChannel);
    }

    if (!WiiRemoteInput::IsRemoteChannel(chan) && !KPAD_IsKeyboardChannelConnected(chan)) {
        return CompleteWpadRequest(chan, callback, WpadContract::kErrorNoController);
    }
    if (infoPtr != 0 && Memory::Contains(infoPtr, 24)) {
        // WPADInfo is 24 bytes in the Revolution SDK. A zeroed core-remote
        // report with a full battery is sufficient for the menu connection path.
        if (void* ptr = Memory::GetPointer(infoPtr, 24)) {
            std::memset(ptr, 0, 24);
            Memory::Write32(infoPtr, 4);
        }
    }
    return CompleteWpadRequest(chan, callback, kStatusOk);
}
PPC_NATIVE_OVERRIDE(801C0CA4, WPADGetInfoAsync_HLE, int32_t,
         (uint32_t chan, uint32_t infoPtr, uint32_t callback), (chan, infoPtr, callback));

extern "C" int32_t WPADControlLed_HLE(uint32_t chan, uint32_t ledMask, uint32_t callback)
{
    if (chan >= WpadContract::kChannelCount) {
        return CompleteWpadRequest(chan, callback, WpadContract::kErrorBadChannel);
    }
    (void)ledMask;
    return CompleteWpadRequest(
        chan, callback,
        (WiiRemoteInput::IsRemoteChannel(chan) || KPAD_IsKeyboardChannelConnected(chan))
            ? kStatusOk
            : WpadContract::kErrorNoController);
}
PPC_NATIVE_OVERRIDE(801C0FF8, WPADControlLed_HLE, int32_t,
         (uint32_t chan, uint32_t ledMask, uint32_t callback), (chan, ledMask, callback));

extern "C" int32_t WPADStartSimpleSync_HLE()
{
    if (g_state.simpleSyncActive) {
        return 0;
    }
    g_state.simpleSyncActive = true;
    return 1;
}
PPC_NATIVE_OVERRIDE(801BF634, WPADStartSimpleSync_HLE, int32_t, (), ()); // WUDStartSyncSimple
PPC_NATIVE_OVERRIDE(801BF638, WPADStartSimpleSync_HLE, int32_t, (), ()); // WPADStartSimpleSync (HBM)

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
PPC_NATIVE_OVERRIDE(801BF63C, WPADStopSimpleSync_HLE, int32_t, (), ());

extern "C" uint32_t WPADSetSyncDeviceCallback_HLE(uint32_t callback)
{
    const uint32_t previous = g_state.syncDeviceCallback;
    g_state.syncDeviceCallback = callback;
    return previous;
}
PPC_NATIVE_OVERRIDE(801BF640, WPADSetSyncDeviceCallback_HLE, uint32_t, (uint32_t callback), (callback));
