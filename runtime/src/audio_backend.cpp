#include "audio_backend.h"

#include "runtime_log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_timer.h>
#include <TargetConditionals.h>

namespace {
void ConvertWiiAiStereoBE16ToLE16(const uint8_t* data, int16_t* dst, size_t frameCount) noexcept {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && \
    (defined(__clang__) || defined(__GNUC__))
    for (size_t frame = 0; frame < frameCount; ++frame) {
        uint32_t word = 0;
        std::memcpy(&word, data + frame * 4, sizeof(word));
        word = __builtin_bswap32(word);
        std::memcpy(dst + frame * 2, &word, sizeof(word));
    }
#else
    for (size_t frame = 0; frame < frameCount; ++frame) {
        const size_t rightOffset = frame * 4;
        const size_t leftOffset = rightOffset + 2;
        const uint16_t right = static_cast<uint16_t>(data[rightOffset]) << 8 |
                               static_cast<uint16_t>(data[rightOffset + 1]);
        const uint16_t left = static_cast<uint16_t>(data[leftOffset]) << 8 |
                              static_cast<uint16_t>(data[leftOffset + 1]);
        dst[frame * 2] = static_cast<int16_t>(left);
        dst[frame * 2 + 1] = static_cast<int16_t>(right);
    }
#endif
}

// File-local iOS/tvOS audio lifecycle & interruption recovery state (keeps audio_backend.h ABI stable).
std::atomic<bool> g_appleSuspended{false};
std::atomic<bool> g_applePendingSuspendClose{false};
std::atomic<bool> g_appleNeedsStreamReopen{false};
std::atomic<bool> g_appleNeedsSubsystemReset{false};
std::atomic<bool> g_appleResettingSubsystem{false};
bool g_appleEventWatchRegistered = false;
uint64_t g_appleNextReopenMs = 0;
uint64_t g_appleNextResetMs = 0;
constexpr uint64_t kAppleResetCooldownMs = 1000u;

struct AppleResettingAudioGuard {
    AppleResettingAudioGuard() {
        g_appleResettingSubsystem.store(true, std::memory_order_release);
    }
    ~AppleResettingAudioGuard() {
        g_appleResettingSubsystem.store(false, std::memory_order_release);
    }
};

bool SDLCALL HandleAppleAudioLifecycleEvent(void*, SDL_Event* event) {
    if (!event) return true;
    if (event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED) {
        if (event->adevice.recording ||
            g_appleResettingSubsystem.load(std::memory_order_acquire)) {
            return true;
        }
        g_appleNeedsSubsystemReset.store(true, std::memory_order_release);
    } else if (event->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        g_appleSuspended.store(true, std::memory_order_release);
        g_applePendingSuspendClose.store(true, std::memory_order_release);
    } else if (event->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        g_applePendingSuspendClose.store(false, std::memory_order_release);
        g_appleSuspended.store(false, std::memory_order_release);
        g_appleNeedsStreamReopen.store(true, std::memory_order_release);
    }
    return true;
}

bool OpenApplePlaybackStream(uint32_t sampleRate, uint32_t channels, float gain,
                             SDL_AudioStream*& outStream, SDL_AudioSpec& outSpec) {
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
#if TARGET_OS_IOS
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
#endif
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            RT_LOG(RT_TAG_AUDIO) << "SDL_InitSubSystem(SDL_INIT_AUDIO) failed: " << SDL_GetError() << std::endl;
            return false;
        }
    }
    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_S16LE;
    spec.channels = static_cast<int>(channels);
    spec.freq = static_cast<int>(sampleRate);

    SDL_AudioStream* stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (!stream) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_OpenAudioDeviceStream failed: " << SDL_GetError() << std::endl;
        return false;
    }
    if (!SDL_ResumeAudioStreamDevice(stream)) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_ResumeAudioStreamDevice failed: " << SDL_GetError() << std::endl;
        SDL_DestroyAudioStream(stream);
        return false;
    }
    if (!SDL_SetAudioStreamGain(stream, gain)) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_SetAudioStreamGain failed: " << SDL_GetError() << std::endl;
        SDL_DestroyAudioStream(stream);
        return false;
    }
    outStream = stream;
    outSpec = spec;
    return true;
}

bool ResetAppleAudioSubsystem(SDL_AudioStream*& stream) {
    AppleResettingAudioGuard guard;
    if (stream) {
        SDL_DestroyAudioStream(stream);
        stream = nullptr;
    }
    int refCount = 0;
    while (SDL_WasInit(SDL_INIT_AUDIO) != 0 && refCount < 8) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        ++refCount;
    }
    if (refCount == 0) refCount = 1;
#if TARGET_OS_IOS
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
#endif
    bool ok = true;
    for (int i = 0; i < refCount; ++i) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] SDL_InitSubSystem reset failed: " << SDL_GetError() << std::endl;
            ok = false;
            break;
        }
    }
    RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] reset Apple audio subsystem (refcount="
                         << refCount << ", ok=" << (ok ? "true" : "false") << ")" << std::endl;
    return ok;
}

bool EnsureAppleStreamActiveLocked(SDL_AudioStream*& stream, SDL_AudioSpec& spec,
                                   uint32_t sampleRate, uint32_t channels, float gain) {
    if (g_applePendingSuspendClose.exchange(false, std::memory_order_acq_rel) &&
        g_appleSuspended.load(std::memory_order_acquire)) {
        if (stream) {
            AppleResettingAudioGuard guard;
            SDL_DestroyAudioStream(stream);
            stream = nullptr;
            RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] suspended for iOS/tvOS interruption/background" << std::endl;
        }
        return false;
    }
    if (g_appleSuspended.load(std::memory_order_acquire)) {
        return false;
    }
    const uint64_t now = SDL_GetTicks();
    if (g_appleNeedsSubsystemReset.load(std::memory_order_acquire)) {
        if (g_appleNextResetMs != 0 && now < g_appleNextResetMs) {
            return stream != nullptr;
        }
        g_appleNeedsSubsystemReset.store(false, std::memory_order_release);
        g_appleNextResetMs = now + kAppleResetCooldownMs;
        if (!ResetAppleAudioSubsystem(stream)) {
            g_appleNeedsSubsystemReset.store(true, std::memory_order_release);
            return false;
        }
        g_appleNeedsStreamReopen.store(true, std::memory_order_release);
        g_appleNextReopenMs = 0;
    }
    if (g_appleNeedsStreamReopen.exchange(false, std::memory_order_acq_rel)) {
        if (stream) {
            AppleResettingAudioGuard guard;
            SDL_DestroyAudioStream(stream);
            stream = nullptr;
        }
        g_appleNextReopenMs = 0;
    }
    if (stream) {
        return true;
    }
    if (g_appleNextReopenMs != 0 && now < g_appleNextReopenMs) {
        return false;
    }
    if (OpenApplePlaybackStream(sampleRate, channels, gain, stream, spec)) {
        g_appleNextReopenMs = 0;
        RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] reopened Apple playback stream: " << sampleRate
                             << " Hz, " << channels << " channels, gain=" << gain << std::endl;
        return true;
    }
    g_appleNextReopenMs = now + 250u;
    return false;
}
} // namespace

extern "C" void KartPadIosAudioHandleInterruption(int began) {
    if (began != 0) {
        g_appleSuspended.store(true, std::memory_order_release);
        g_applePendingSuspendClose.store(true, std::memory_order_release);
    } else {
        g_applePendingSuspendClose.store(false, std::memory_order_release);
        g_appleSuspended.store(false, std::memory_order_release);
        g_appleNeedsStreamReopen.store(true, std::memory_order_release);
    }
}

extern "C" void KartPadIosAudioHandleRouteChange(void) {
    if (!g_appleSuspended.load(std::memory_order_acquire)) {
        g_appleNeedsStreamReopen.store(true, std::memory_order_release);
    }
}

AudioBackend& AudioBackend::Instance() {
    static AudioBackend instance;
    return instance;
}

float AudioBackend::EffectiveGainLocked() const {
    return m_muted ? 0.0f : m_masterVolume;
}

void AudioBackend::ApplyGainLocked() {
    if (m_stream && !SDL_SetAudioStreamGain(m_stream, EffectiveGainLocked())) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_SetAudioStreamGain failed: " << SDL_GetError() << std::endl;
    }
}

void AudioBackend::SetMasterVolume(float volume) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_masterVolume = std::clamp(volume, 0.0f, 1.0f);
    ApplyGainLocked();
}

void AudioBackend::SetMuted(bool muted) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_muted = muted;
    ApplyGainLocked();
}

void AudioBackend::SetPausedForHost(bool paused) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_stream) return;
    if (paused) {
        SDL_PauseAudioStreamDevice(m_stream);
    } else {
        // Discard pre-menu queued audio before new guest frames start mixing.
        SDL_ClearAudioStream(m_stream);
        SDL_ResumeAudioStreamDevice(m_stream);
    }
}

bool AudioBackend::EnsureInitializedLocked(uint32_t sampleRate, uint32_t channels) {
    if (!g_appleEventWatchRegistered) {
        g_appleEventWatchRegistered = SDL_AddEventWatch(&HandleAppleAudioLifecycleEvent, nullptr);
    }
    if (g_appleSuspended.load(std::memory_order_acquire)) {
        if (g_applePendingSuspendClose.exchange(false, std::memory_order_acq_rel) && m_stream) {
            AppleResettingAudioGuard guard;
            SDL_DestroyAudioStream(m_stream);
            m_stream = nullptr;
        }
        m_sampleRate = sampleRate;
        m_channels = channels;
        m_initialized = true;
        return true;
    }
    if (m_initialized && m_sampleRate == sampleRate && m_channels == channels) {
        if (!m_stream || g_appleNeedsStreamReopen.load(std::memory_order_acquire) ||
            g_appleNeedsSubsystemReset.load(std::memory_order_acquire)) {
            EnsureAppleStreamActiveLocked(m_stream, m_spec, m_sampleRate, m_channels, EffectiveGainLocked());
        }
        return true;
    }

    if (m_stream) {
        AppleResettingAudioGuard guard;
        SDL_DestroyAudioStream(m_stream);
        m_stream = nullptr;
    }

#if TARGET_OS_IOS
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "512");
#endif

    if (SDL_WasInit(SDL_INIT_AUDIO) == 0 && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_InitSubSystem(SDL_INIT_AUDIO) failed: " << SDL_GetError() << std::endl;
        return false;
    }

    if (!OpenApplePlaybackStream(sampleRate, channels, EffectiveGainLocked(), m_stream, m_spec)) {
        return false;
    }

    m_sampleRate = sampleRate;
    m_channels = channels;
    m_initialized = true;
    RT_LOG(RT_TAG_AUDIO) << "host playback active: " << sampleRate << " Hz, "
                         << channels << " channels, gain=" << EffectiveGainLocked()
                         << std::endl;
    return true;
}

bool AudioBackend::Init(uint32_t sampleRate, uint32_t channels) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return EnsureInitializedLocked(sampleRate, channels);
}

void AudioBackend::Shutdown() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (g_appleEventWatchRegistered) {
        SDL_RemoveEventWatch(&HandleAppleAudioLifecycleEvent, nullptr);
        g_appleEventWatchRegistered = false;
    }
    g_appleSuspended.store(false, std::memory_order_release);
    g_applePendingSuspendClose.store(false, std::memory_order_release);
    g_appleNeedsStreamReopen.store(false, std::memory_order_release);
    g_appleNeedsSubsystemReset.store(false, std::memory_order_release);
    g_appleResettingSubsystem.store(false, std::memory_order_release);
    g_appleNextReopenMs = 0;
    g_appleNextResetMs = 0;
    if (m_queueChecks != 0) {
        const int queued = m_stream ? SDL_GetAudioStreamQueued(m_stream) : -1;
        LogQueueTelemetryLocked(queued, true);
    }
    if (m_stream) {
        SDL_DestroyAudioStream(m_stream);
        m_stream = nullptr;
    }
    if (m_initialized) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    m_initialized = false;
    m_sampleRate = 0;
    m_channels = 0;
    m_reportedDroppedBlock = false;
    m_reportedAudibleBlock = false;
    m_queueChecks = 0;
    m_emptyQueueChecks = 0;
    m_droppedBlocks = 0;
    m_droppedBytes = 0;
    m_submittedBytes = 0;
    m_minQueuedBytes = -1;
    m_maxQueuedBytes = 0;
    m_convertBuffer.clear();
}

uint32_t AudioBackend::QueueLimitBytesLocked() const {
#if TARGET_OS_IOS
    constexpr uint32_t queueMs = 60;
#else
    constexpr uint32_t queueMs = 120;
#endif

    const uint64_t bytesPerSecond = static_cast<uint64_t>(m_spec.freq) *
                                    static_cast<uint64_t>(m_spec.channels) *
                                    sizeof(int16_t);
    return static_cast<uint32_t>((bytesPerSecond * queueMs) / 1000u);
}

bool AudioBackend::QueueHasCapacityLocked(int incomingBytes) {
    if (!m_stream) {
        return false;
    }
    const int queued = SDL_GetAudioStreamQueued(m_stream);
    if (queued < 0) {
        return true;
    }
    ++m_queueChecks;
    if (m_queueChecks > 1 && queued == 0) {
        ++m_emptyQueueChecks;
    }
    m_minQueuedBytes = m_minQueuedBytes < 0 ? queued : std::min(m_minQueuedBytes, queued);
    m_maxQueuedBytes = std::max(m_maxQueuedBytes, queued);
    const uint32_t maxQueued = QueueLimitBytesLocked();
    if (static_cast<uint64_t>(queued) + static_cast<uint64_t>(std::max(incomingBytes, 0)) > maxQueued) {
        // Match Dolphin's FIFO overflow behavior: preserve the continuous audio
        // already queued and discard the new block.  Clearing SDL's entire
        // stream creates an audible discontinuity (the severe crackle seen when
        // VI-batched DMA briefly outran playback).
        // A drop is audible; report the first one so it is not invisible.
        if (!m_reportedDroppedBlock) {
            m_reportedDroppedBlock = true;
            RT_LOG(RT_TAG_AUDIO) << "output queue full (" << queued << "/" << maxQueued
                      << " bytes); dropping blocks to preserve continuity" << std::endl;
        }
        ++m_droppedBlocks;
        m_droppedBytes += static_cast<uint64_t>(std::max(incomingBytes, 0));
        LogQueueTelemetryLocked(queued);
        return false;
    }
    LogQueueTelemetryLocked(queued);
    return true;
}

void AudioBackend::LogQueueTelemetryLocked(int queued, bool final) {
    constexpr uint64_t reportEveryChecks = 8192;
    if (!final && (m_queueChecks == 0 || (m_queueChecks % reportEveryChecks) != 0)) {
        return;
    }
    RT_LOG(RT_TAG_AUDIO) << (final ? "final " : "")
                         << "queue telemetry: checks=" << m_queueChecks
                         << ", empty-before-push=" << m_emptyQueueChecks
                         << ", dropped-blocks=" << m_droppedBlocks
                         << ", dropped-bytes=" << m_droppedBytes
                         << ", submitted-bytes=" << m_submittedBytes
                         << ", queued=" << queued
                         << ", observed-range=[" << m_minQueuedBytes << ","
                         << m_maxQueuedBytes << "] bytes, limit="
                         << QueueLimitBytesLocked() << " bytes" << std::endl;
}

bool AudioBackend::PushWiiAiSamplesBE16(const uint8_t* data, size_t bytes) {
    if (!data || bytes == 0) {
        return false;
    }

    const size_t sampleCount = bytes / sizeof(int16_t);
    const size_t frameCount = sampleCount / 2;
    if (frameCount == 0) {
        return false;
    }

    std::array<int16_t, 2048> stackBuffer{};
    std::vector<int16_t> heapBuffer;
    int16_t* converted = stackBuffer.data();
    const size_t stereoSamples = frameCount * 2;
    if (stereoSamples > stackBuffer.size()) {
        heapBuffer.resize(stereoSamples);
        converted = heapBuffer.data();
    }
    ConvertWiiAiStereoBE16ToLE16(data, converted, frameCount);

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized) {
        if (!EnsureAppleStreamActiveLocked(m_stream, m_spec, m_sampleRate, m_channels, EffectiveGainLocked())) {
            return true;
        }
    }
    if (!m_initialized || !m_stream) {
        return false;
    }

    const int lenBytes = static_cast<int>(stereoSamples * sizeof(int16_t));
    if (!QueueHasCapacityLocked(lenBytes)) {
        return true;
    }
    if (!SDL_PutAudioStreamData(m_stream, converted, lenBytes)) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_PutAudioStreamData failed: " << SDL_GetError() << std::endl;
        AppleResettingAudioGuard guard;
        SDL_DestroyAudioStream(m_stream);
        m_stream = nullptr;
        g_appleNeedsSubsystemReset.store(true, std::memory_order_release);
        return true;
    }
    m_submittedBytes += static_cast<uint64_t>(lenBytes);
    if (!m_reportedAudibleBlock) {
        const auto peak = std::max_element(
            converted, converted + stereoSamples,
            [](int16_t a, int16_t b) { return std::abs(static_cast<int>(a)) < std::abs(static_cast<int>(b)); });
        if (peak != converted + stereoSamples && *peak != 0) {
            m_reportedAudibleBlock = true;
            RT_LOG(RT_TAG_AUDIO) << "non-silent PCM reached host playback: peak="
                                 << std::abs(static_cast<int>(*peak))
                                 << ", queued=" << SDL_GetAudioStreamQueued(m_stream)
                                 << " bytes" << std::endl;
        }
    }

    return true;
}

bool AudioBackend::PushSamplesLE16(const int16_t* samples, size_t sampleCount) {
    if (!samples || sampleCount == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized) {
        if (!EnsureAppleStreamActiveLocked(m_stream, m_spec, m_sampleRate, m_channels, EffectiveGainLocked())) {
            return true;
        }
    }
    if (!m_initialized || !m_stream) {
        return false;
    }

    const int lenBytes = static_cast<int>(sampleCount * sizeof(int16_t));
    if (!QueueHasCapacityLocked(lenBytes)) {
        return true;
    }
    if (!SDL_PutAudioStreamData(m_stream, samples, lenBytes)) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_PutAudioStreamData failed: " << SDL_GetError() << std::endl;
        AppleResettingAudioGuard guard;
        SDL_DestroyAudioStream(m_stream);
        m_stream = nullptr;
        g_appleNeedsSubsystemReset.store(true, std::memory_order_release);
        return true;
    }
    m_submittedBytes += static_cast<uint64_t>(lenBytes);
    if (!m_reportedAudibleBlock) {
        int peak = 0;
        for (size_t i = 0; i < sampleCount; ++i) {
            peak = std::max(peak, std::abs(static_cast<int>(samples[i])));
        }
        if (peak != 0) {
            m_reportedAudibleBlock = true;
            RT_LOG(RT_TAG_AUDIO) << "non-silent PCM reached host playback: peak="
                                 << peak << ", queued="
                                 << SDL_GetAudioStreamQueued(m_stream) << " bytes"
                                 << std::endl;
        }
    }

    return true;
}
