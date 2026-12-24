#include "hle_stubs.h"
#include "memory.h"

#include <algorithm>
#include <atomic>
#include "aurora_events.h"
#include "hle/gx/gx_dynamic_aspect.h"

#include <dolphin/vi.h>

// Advanced by GXCopyDisp (gx_copy.cpp), defined in gx_utils.cpp. Declared here
// rather than via gx_internal.h, which is private to the GX HLE sources.
extern "C" int g_gxFrameCount;

namespace {

bool g_widescreenConfigured = false;
int g_aspectMode = 0;
// Upstream's "Force 16:9" overlay toggle maps onto KartPad's 16:9 mode.
std::atomic_bool g_requestedForceAspect169{false};
uint32_t g_lastEggWidth43 = 0;
uint32_t g_lastEggWidth169 = 0;
int g_lastEggWidescreen = -1;

// EGG::Screen's static canvas records (PAL). See gx_dynamic_aspect.h for the
// record layout and the anamorphic presentation model.
constexpr uint32_t kEggScreenRecord43 = 0x802A3EE8u;
constexpr uint32_t kEggScreenRecord169 = 0x802A3EF4u;
constexpr uint32_t kEggActiveScreenPtr = 0x80386F14u;

constexpr uint32_t kEggScreenProjScaleX = 0x80386F20u;
constexpr uint32_t kEggScreenProjScaleY = 0x80386F24u;

constexpr uint32_t kEggScreenAspectHandler = 0x8023E53Cu;

constexpr uint32_t kMkwUpdateAllScreens = 0x805653D0u;
constexpr uint32_t kMkwGfxDrawList = 0x809C1830u;
constexpr uint32_t kSystemManagerInstance = 0x80386000u;
constexpr uint32_t kSystemManagerIsWideOffset = 0x58u;

// The draw list is an nw4r::ut::List: +0x00 head, +0x04 tail, +0x08 u16 count,
// +0x0A u16 link offset, with next = *(node + linkOffset + 4) (List_GetNext,
// 0x800AF180).
constexpr uint32_t kMkwGfxDrawListLinkOffset = 0x0Au;

constexpr uint32_t kMkwGfxOffscreenList = 0x809C183Cu;
constexpr uint32_t kMkwGfxOffscreenNodeScreenSlot = 0x10u;
constexpr uint32_t kEggScreenVTableOffset = 0x38u;
constexpr uint32_t kEggScreenVTable = 0x802A3F0Cu;
constexpr uint32_t kMkwScreenVTable = 0x808B4C20u;
constexpr uint32_t kEggScreenFlagsOffset = 0x34u;
constexpr uint16_t kEggScreenFlagFramebufferCanvas = 0x0008u;
constexpr uint16_t kEggScreenFlagKeepFrustumScale = 0x0040u;
constexpr uint32_t kMkwGfxNodeScreenSlots[] = {0x10u, 0x28u, 0x2Cu};

bool IsEggScreen(uint32_t address) {
    if (address == 0 || (address & 3u) != 0 || !Memory::Contains(address, 0x40u)) {
        return false;
    }
    const uint32_t vtable = Memory::Read32(address + kEggScreenVTableOffset);
    return vtable == kMkwScreenVTable || vtable == kEggScreenVTable;
}

void KeepFrustumScale(uint32_t screen) {
    if (!IsEggScreen(screen)) {
        return;
    }
    const uint16_t flags = Memory::Read16(screen + kEggScreenFlagsOffset);
    if ((flags & kEggScreenFlagKeepFrustumScale) != 0) {
        return;
    }
    Memory::Write16(screen + kEggScreenFlagsOffset,
                    static_cast<uint16_t>(flags | kEggScreenFlagKeepFrustumScale));
}

void KeepFrustumScaleOnFramebufferCanvasScreen(uint32_t screen) {
    if (!IsEggScreen(screen) ||
        (Memory::Read16(screen + kEggScreenFlagsOffset) &
         kEggScreenFlagFramebufferCanvas) == 0) {
        return;
    }
    KeepFrustumScale(screen);
}

// Walk one gfx-node list. On the on-screen list only screens that have already
// declared themselves framebuffer-canvas (bit 3) may be bypassed. On the
// offscreen list every screen is offscreen by construction, so no predicate is
// needed - and none would work anyway, because bit 3 is only set inside the
// bake itself.
void SweepGfxNodeList(uint32_t list, bool offscreenList) {
    if (!Memory::Contains(list, 0x0Cu)) {
        return;
    }
    const uint32_t linkOffset = Memory::Read16(list + kMkwGfxDrawListLinkOffset);
    // The on-screen walk also reads the menu node's parked-screen slots at
    // +0x28/+0x2C, which sit past the link words on small nodes.
    const uint32_t nodeSpan =
        std::max(linkOffset + 8u, offscreenList ? 0u : kMkwGfxNodeScreenSlots[2] + 4u);
    uint32_t node = Memory::Read32(list);
    for (int guard = 0; node != 0 && guard < 64; ++guard) {
        if (!Memory::Contains(node, nodeSpan)) {
            break;
        }
        if (offscreenList) {
            KeepFrustumScale(Memory::Read32(node + kMkwGfxOffscreenNodeScreenSlot));
        } else {
            for (const uint32_t slot : kMkwGfxNodeScreenSlots) {
                KeepFrustumScaleOnFramebufferCanvasScreen(Memory::Read32(node + slot));
            }
        }
        node = Memory::Read32(node + linkOffset + 4u);
    }
}

// Vertical expansion rides EGG::Screen's global scale, which any screen without bit 6 imports
// at projection-build time. MKW's offscreen passes only set bit 3 (fixed-size framebuffer canvas,
// record 2), so without this bypass they'd inherit the expansion and render vertically squashed.
// Re-arms every scene transition since the offscreen renderer is a per-scene singleton.
void AssertOffscreenScreenBypass() {
    SweepGfxNodeList(kMkwGfxDrawList, /*offscreenList=*/false);
    SweepGfxNodeList(kMkwGfxOffscreenList, /*offscreenList=*/true);
}

void WriteEggScreenRecord(uint32_t recordAddr, uint32_t width) {
    Memory::Write16(recordAddr, static_cast<uint16_t>(width));
    Memory::Write16(recordAddr + 0x02u,
                    static_cast<uint16_t>(MkwDynamicAspect::kEggScreenHeight));
    Memory::WriteFloat32(recordAddr + 0x04u, MkwDynamicAspect::EggHorizontalScale(width));
    Memory::WriteFloat32(recordAddr + 0x08u, 1.0f);
}

void ApplyEggScreenRecords(uint32_t surfaceWidth, uint32_t surfaceHeight, bool widescreen) {
    using namespace MkwDynamicAspect;
    const uint32_t width43 =
        widescreen ? EggRecordWidth(kEggRecordWidth43, surfaceWidth, surfaceHeight)
                   : kEggRecordWidth43;
    const uint32_t width169 =
        widescreen ? EggRecordWidth(kEggRecordWidth169, surfaceWidth, surfaceHeight)
                   : kEggRecordWidth169;
    WriteEggScreenRecord(kEggScreenRecord43, width43);
    WriteEggScreenRecord(kEggScreenRecord169, width169);
    Memory::WriteFloat32(kEggScreenProjScaleX, 1.0f);
    Memory::WriteFloat32(kEggScreenProjScaleY,
                         widescreen
                             ? VerticalExpansion(surfaceWidth, surfaceHeight)
                             : 1.0f);
    // Sync SystemManager->mIsWide (+0x58) so kMkwUpdateAllScreens switches EGG::Screen TV mode
    // (record 4:3 vs 16:9) live when toggling 4:3 <-> 16:9 / Fill Screen mid-session (#625).
    const uint32_t systemManager = Memory::Read32(kSystemManagerInstance);
    const uint32_t desiredWide = widescreen ? 1u : 0u;
    bool tvModeChanged = false;
    if (systemManager != 0 && (systemManager & 3u) == 0 &&
        systemManager <= UINT32_MAX - kSystemManagerIsWideOffset &&
        Memory::Contains(systemManager + kSystemManagerIsWideOffset, 4u)) {
        if (Memory::Read32(systemManager + kSystemManagerIsWideOffset) != desiredWide) {
            Memory::Write32(systemManager + kSystemManagerIsWideOffset, desiredWide);
            tvModeChanged = true;
        }
    }
    AssertOffscreenScreenBypass();
    const int widescreenState = widescreen ? 1 : 0;
    if (!tvModeChanged && width43 == g_lastEggWidth43 && width169 == g_lastEggWidth169 &&
        widescreenState == g_lastEggWidescreen) {
        return;
    }
    CpuContext callbackCpu = GetPersistentCpuContext();
    if (systemManager != 0 && Memory::Read32(kMkwGfxDrawList) != 0) {
        g_lastEggWidth43 = width43;
        g_lastEggWidth169 = width169;
        g_lastEggWidescreen = widescreenState;
        InvokeIndirectCpu(kMkwUpdateAllScreens, &callbackCpu);
        return;
    }
    if (Memory::Read32(kEggActiveScreenPtr) != 0) {
        g_lastEggWidth43 = width43;
        g_lastEggWidth169 = width169;
        g_lastEggWidescreen = widescreenState;
        InvokeIndirectCpu(kEggScreenAspectHandler, &callbackCpu);
    }
}

} // namespace


void AssertMkwOffscreenScreenBypass() {
    static int lastSweptFrame = -1;
    if (lastSweptFrame == g_gxFrameCount) {
        return;
    }
    lastSweptFrame = g_gxFrameCount;
    AssertOffscreenScreenBypass();
}

void UpdateMkwDynamicAspectSurface(uint32_t surfaceWidth, uint32_t surfaceHeight) {
    if (surfaceWidth == 0 || surfaceHeight == 0) {
        return;
    }
    const int aspectMode =
        g_requestedForceAspect169.load(std::memory_order_acquire) ? 1 : g_aspectMode;
    if (aspectMode == 2) {
        AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH);
        VIUnlockAspectRatio();
        ApplyEggScreenRecords(surfaceWidth, surfaceHeight, /*widescreen=*/true);
    } else if (aspectMode == 1) {
        AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);
        VILockAspectRatio(16, 9);
        ApplyEggScreenRecords(16, 9, /*widescreen=*/true);
    } else {
        AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);
        VILockAspectRatio(4, 3);
        ApplyEggScreenRecords(4, 3, /*widescreen=*/false);
    }
}

void ConfigureMkwDynamicAspect(bool widescreen, uint32_t surfaceWidth, uint32_t surfaceHeight) {
    ConfigureMkwMobileAspectMode(widescreen ? 2 : 0, surfaceWidth, surfaceHeight);
}

void SetMkwForceAspect169(bool enabled) {
    g_requestedForceAspect169.store(enabled, std::memory_order_release);
}

bool MkwForceAspect169Requested() {
    return g_requestedForceAspect169.load(std::memory_order_acquire);
}

void ConfigureMkwMobileAspectMode(int aspectMode, uint32_t surfaceWidth,
                                  uint32_t surfaceHeight) {
    g_aspectMode = std::clamp(aspectMode, 0, 2);
    const bool widescreen = g_aspectMode != 0;
    g_widescreenConfigured = widescreen;
    g_dynamicAspectRatioEnabled = g_aspectMode == 2;
    g_lastEggWidth43 = 0;
    g_lastEggWidth169 = 0;
    g_lastEggWidescreen = -1;
    UpdateMkwDynamicAspectSurface(surfaceWidth, surfaceHeight);
}
