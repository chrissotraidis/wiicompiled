// "30 FPS races": every race runs in Mario Kart Wii's own 30 frames-per-second mode.
//
// Adapted from DriftDroid's frame_rate_lock.cpp (github.com/dorPXP/driftdroid, GPL-3.0), with the
// Retro Rewind call site for KartPad's pack 6.14.3.
//
// When a race scene starts, the game picks 30 FPS for three or four screens (and two screens
// online) and passes the answer to GameScene::setFramerate (0x8051AF84, r4 = 1 for 30 FPS). The
// game logic then takes two steps per drawn frame and the display shows each frame for two
// retraces, so the race plays at normal speed while drawing half as often. This option makes
// that answer "30 FPS" for every race, so a phone that cannot hold 60 plays at full speed
// instead of in slow motion. Only the race scene's own call is changed (by return address);
// menus and every other scene choose for themselves. Time Trial and ghost races (game modes 2
// and 5) keep 60, as Retro Rewind itself does, so recorded ghosts stay 60 FPS ghosts.
//
// Retro Rewind 6.14.3 decides again after the game: its FPSPatch routine calls
// setFramerate with the pack's own 30 FPS setting (returning to 0x81840B8C), and forces 60 in
// modes 2 and 5 when the scene kind (+0x28) is 2. That call is changed the same way, but only
// when the scene kind is 2 (a race): the routine also runs for Retro Rewind's menus (kind 1),
// which keep their own frame rate.

#include "abi_bridge.h"
#include "memory.h"

#include <aurora/gfx.h>

#include <atomic>
#include <cstdio>

namespace {

constexpr uint32_t kSetFramerateReturnInRaceScene = 0x80554274u;
constexpr uint32_t kSetFramerateReturnInRetroRewind = 0x81840B8Cu;
constexpr uint32_t kThirtyFramesPerSecond = 1u;
constexpr uint32_t kRacedataPointer = 0x809BD728u;  // Racedata::sInstance
constexpr uint32_t kGameModeOffset = 0xB70u;
constexpr uint32_t kSceneKindOffset = 0x28u;  // in the GameScene passed in r3
constexpr uint32_t kRaceSceneKind = 2u;      // 1 is a menu scene
// Raceinfo::sInstance: set while a race exists, cleared by Raceinfo::DestroyInstance (0x805320D4).
constexpr uint32_t kRaceinfoPointer = 0x809BD730u;
// Racedata's race scenario, first player's type: 0 is a local player, 1 a computer player (the
// title screen's demo race has only computer players).
constexpr uint32_t kFirstPlayerTypeOffset = 0x38u;
constexpr uint32_t kLocalPlayer = 0u;

// A guest pointer's target field, or fallback when either is outside mapped memory.
uint32_t ReadThroughPointer(uint32_t pointer, uint32_t offset, uint32_t fallback) {
    if (!Memory::Contains(pointer, 4)) {
        return fallback;
    }
    const uint32_t base = Memory::Read32(pointer);
    if (base == 0 || base > 0xFFFFFFFFu - offset || !Memory::Contains(base + offset, 4)) {
        return fallback;
    }
    return Memory::Read32(base + offset);
}

bool SixtyOnlyMode() {
    const uint32_t mode = ReadThroughPointer(kRacedataPointer, kGameModeOffset, 0xFFFFFFFFu);
    return mode == 2u || mode == 5u;
}

std::atomic<bool> g_enabled{false};

} // namespace

extern "C" __attribute__((visibility("default"))) void RuntimeSetThirtyFpsRaces(bool enabled) noexcept {
    g_enabled.store(enabled, std::memory_order_relaxed);
}

// The displayed frame rate while the player races a mode that 30 FPS Races changes (not Time
// Trials, ghost races or the title demo), or -1 otherwise. KartPad's Android app polls it to
// offer 30 FPS Races after a slow race. Reads guest memory from the caller's thread: two aligned
// words that the game only changes when a race starts or ends.
extern "C" __attribute__((visibility("default"))) float RuntimeRaceFramesPerSecond() noexcept {
    const bool racing = Memory::Contains(kRaceinfoPointer, 4) && Memory::Read32(kRaceinfoPointer) != 0;
    if (!racing || SixtyOnlyMode() ||
        ReadThroughPointer(kRacedataPointer, kFirstPlayerTypeOffset, 0xFFFFFFFFu) != kLocalPlayer) {
        return -1.0f;
    }
    AuroraPresentTiming timing{};
    aurora_get_present_timing(&timing);
    return timing.sampleCount == 0 ? -1.0f : static_cast<float>(timing.effectiveFramesPerSecond);
}

extern "C" __attribute__((visibility("default"))) void RuntimeFrameRateLockHook(CpuContext* ctx) {
    const bool enabled = g_enabled.load(std::memory_order_relaxed);
    const uint32_t requested = ctx->gpr[4];
    const uint32_t scene = ctx->gpr[3];
    const uint32_t scene_kind = (scene != 0 && scene <= 0xFFFFFFFFu - kSceneKindOffset &&
                                 Memory::Contains(scene + kSceneKindOffset, 4))
                                    ? Memory::Read32(scene + kSceneKindOffset)
                                    : 0xFFFFFFFFu;
    bool forced = false;
    // Retro Rewind's routine also runs for its menu scenes; only races are changed.
    if (enabled && scene_kind == kRaceSceneKind &&
        (ctx->lr == kSetFramerateReturnInRaceScene || ctx->lr == kSetFramerateReturnInRetroRewind) &&
        !SixtyOnlyMode()) {
        ctx->gpr[4] = kThirtyFramesPerSecond;
        forced = true;
    }
    // Scene changes only, so a handful of lines per race; lets a log show which frame rate each
    // scene ran at and whether this option chose it (#510).
    std::printf("[KartPadFrameRate] scene lr=0x%08X scene_kind=%u requested=%s option=%s result=%s\n",
                ctx->lr, scene_kind, requested == kThirtyFramesPerSecond ? "30" : "60",
                enabled ? "on" : "off", ctx->gpr[4] == kThirtyFramesPerSecond ? (forced ? "30_forced" : "30") : "60");
    std::fflush(stdout);
}

