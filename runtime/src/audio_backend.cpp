#include "audio_backend.h"

#include "runtime_log.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_timer.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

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

bool AudioBackend::OpenPlaybackStreamLocked(uint32_t sampleRate, uint32_t channels) {
#if defined(__ANDROID__)
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] SDL_InitSubSystem(SDL_INIT_AUDIO) failed: "
                                 << SDL_GetError() << std::endl;
            return false;
        }
    }
#endif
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

    if (!SDL_SetAudioStreamGain(stream, EffectiveGainLocked())) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_SetAudioStreamGain failed: " << SDL_GetError() << std::endl;
        SDL_DestroyAudioStream(stream);
        return false;
    }

    m_stream = stream;
    m_spec = spec;
    m_sampleRate = sampleRate;
    m_channels = channels;
    return true;
}

#if defined(__ANDROID__)
namespace {
std::atomic<bool> g_resettingAudioSubsystem{false};
std::atomic<bool> g_pendingBackgroundSuspend{false};
std::atomic<bool> g_pendingForegroundResume{false};
uint64_t g_nextSubsystemResetAttemptMs = 0;
constexpr uint64_t kSubsystemResetCooldownMs = 1000u;

struct ResettingAudioSubsystemGuard {
    ResettingAudioSubsystemGuard() {
        g_resettingAudioSubsystem.store(true, std::memory_order_release);
    }
    ~ResettingAudioSubsystemGuard() {
        g_resettingAudioSubsystem.store(false, std::memory_order_release);
    }
};
} // namespace

bool SDLCALL AudioBackend::HandleAndroidLifecycleEvent(void* userdata, SDL_Event* event) {
    if (userdata && event) {
        static_cast<AudioBackend*>(userdata)->OnAndroidLifecycleEvent(*event);
    }
    return true;
}

void AudioBackend::OnAndroidLifecycleEvent(const SDL_Event& event) {
    if (event.type == SDL_EVENT_AUDIO_DEVICE_REMOVED) {
        // Ignore capture/microphone devices and removals emitted while we are
        // intentionally tearing down or resetting the playback subsystem.
        if (event.adevice.recording ||
            g_resettingAudioSubsystem.load(std::memory_order_acquire)) {
            return;
        }
        // Lock-free: may fire synchronously from inside SDL audio teardown/open,
        // and still records topology changes (e.g. Bluetooth/USB-C unplug) while backgrounded.
        m_needsSubsystemReset.store(true, std::memory_order_release);
        return;
    }
    if (event.type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        m_suspendedForBackground.store(true, std::memory_order_release);
        g_pendingForegroundResume.store(false, std::memory_order_release);
        g_pendingBackgroundSuspend.store(true, std::memory_order_release);
        // Never block on m_mutex inside an SDL event watch callback: SDL holds its internal
        // event-watcher lock here, while the audio thread holds m_mutex across SDL audio calls.
        // Try-lock closes AAudio immediately in the common case without AB-BA deadlock risk;
        // if m_mutex is busy, the audio thread completes suspension on its next tick.
        std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
        if (lock.owns_lock()) {
            g_pendingBackgroundSuspend.store(false, std::memory_order_release);
            if (m_stream) {
                ResettingAudioSubsystemGuard guard;
                // Close AAudio cleanly before Android pauses the process so AudioServer
                // disconnect cannot leave SDL's default playback device in a permanent
                // zombie or stalled-semaphore state on resume (#633).
                SDL_DestroyAudioStream(m_stream);
                m_stream = nullptr;
                RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] suspended for background (playback stream closed)" << std::endl;
            }
        }
        return;
    }
    if (event.type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        // Lock-free handoff to EnsureAndroidStreamActiveLocked() on the audio thread.
        g_pendingBackgroundSuspend.store(false, std::memory_order_release);
        g_pendingForegroundResume.store(true, std::memory_order_release);
        m_suspendedForBackground.store(false, std::memory_order_release);
    }
}

bool AudioBackend::ResetAudioSubsystemLocked() {
    ResettingAudioSubsystemGuard guard;
    if (m_stream) {
        SDL_DestroyAudioStream(m_stream);
        m_stream = nullptr;
    }
    int refCount = 0;
    while (SDL_WasInit(SDL_INIT_AUDIO) != 0 && refCount < 8) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        ++refCount;
    }
    if (refCount == 0) {
        refCount = 1;
    }
    bool ok = true;
    for (int i = 0; i < refCount; ++i) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] SDL_InitSubSystem reset failed: " << SDL_GetError() << std::endl;
            ok = false;
            break;
        }
    }
    if (ok) {
        m_needsSubsystemReset.store(false, std::memory_order_release);
    }
    RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] reset audio subsystem after device removal (refcount="
                         << refCount << ", ok=" << (ok ? "true" : "false") << ")" << std::endl;
    return ok;
}

bool AudioBackend::EnsureAndroidStreamActiveLocked() {
    if (g_pendingBackgroundSuspend.exchange(false, std::memory_order_acq_rel) &&
        m_suspendedForBackground.load(std::memory_order_acquire)) {
        if (m_stream) {
            ResettingAudioSubsystemGuard guard;
            SDL_DestroyAudioStream(m_stream);
            m_stream = nullptr;
            RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] suspended for background (deferred stream close)" << std::endl;
        }
        return false;
    }
    if (m_suspendedForBackground.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_pendingForegroundResume.exchange(false, std::memory_order_acq_rel)) {
        m_nextReopenAttemptMs = 0;
        g_nextSubsystemResetAttemptMs = 0;
        if (m_stream) {
            // If backgrounding lost the try_to_lock race, AAudio may have stalled/disconnected
            // while paused; tear down the stale stream so it reopens cleanly (#633).
            ResettingAudioSubsystemGuard guard;
            SDL_DestroyAudioStream(m_stream);
            m_stream = nullptr;
            RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] foreground resume closed stale playback stream for reopen" << std::endl;
        }
    }
    const uint64_t now = SDL_GetTicks();
    if (m_needsSubsystemReset.load(std::memory_order_acquire)) {
        if (g_nextSubsystemResetAttemptMs != 0 && now < g_nextSubsystemResetAttemptMs) {
            return m_stream != nullptr;
        }
        m_needsSubsystemReset.store(false, std::memory_order_release);
        g_nextSubsystemResetAttemptMs = now + kSubsystemResetCooldownMs;
        if (!ResetAudioSubsystemLocked()) {
            m_needsSubsystemReset.store(true, std::memory_order_release);
            return false;
        }
    }
    if (m_stream) {
        return true;
    }
    if (m_nextReopenAttemptMs != 0 && now < m_nextReopenAttemptMs) {
        return false;
    }
    if (OpenPlaybackStreamLocked(m_sampleRate, m_channels)) {
        m_nextReopenAttemptMs = 0;
        RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] reopened playback stream: " << m_sampleRate
                             << " Hz, " << m_channels << " channels, gain=" << EffectiveGainLocked()
                             << std::endl;
        return true;
    }
    m_nextReopenAttemptMs = now + 250u;
    return false;
}
#endif

bool AudioBackend::EnsureInitializedLocked(uint32_t sampleRate, uint32_t channels) {
#if defined(__ANDROID__)
    if (!m_eventWatchRegistered) {
        m_eventWatchRegistered = SDL_AddEventWatch(&AudioBackend::HandleAndroidLifecycleEvent, this);
    }
    if (m_suspendedForBackground.load(std::memory_order_acquire)) {
        if (g_pendingBackgroundSuspend.exchange(false, std::memory_order_acq_rel) && m_stream) {
            ResettingAudioSubsystemGuard guard;
            SDL_DestroyAudioStream(m_stream);
            m_stream = nullptr;
            RT_LOG(RT_TAG_AUDIO) << "[KartPadAudio] suspended for background (deferred stream close)" << std::endl;
        }
        m_sampleRate = sampleRate;
        m_channels = channels;
        m_initialized = true;
        return true;
    }
    if (m_initialized && m_sampleRate == sampleRate && m_channels == channels) {
        if (!m_stream || m_needsSubsystemReset.load(std::memory_order_acquire) ||
            g_pendingForegroundResume.load(std::memory_order_acquire)) {
            EnsureAndroidStreamActiveLocked();
        }
        return true;
    }
#else
    if (m_initialized && m_sampleRate == sampleRate && m_channels == channels) {
        return true;
    }
#endif

    if (m_stream) {
#if defined(__ANDROID__)
        ResettingAudioSubsystemGuard guard;
#endif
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

    if (!OpenPlaybackStreamLocked(sampleRate, channels)) {
        return false;
    }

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
#if defined(__ANDROID__)
    if (m_eventWatchRegistered) {
        SDL_RemoveEventWatch(&AudioBackend::HandleAndroidLifecycleEvent, this);
        m_eventWatchRegistered = false;
    }
    m_suspendedForBackground.store(false, std::memory_order_release);
    g_pendingBackgroundSuspend.store(false, std::memory_order_release);
    g_pendingForegroundResume.store(false, std::memory_order_release);
    m_needsSubsystemReset.store(false, std::memory_order_release);
    m_nextReopenAttemptMs = 0;
    g_resettingAudioSubsystem.store(false, std::memory_order_release);
    g_nextSubsystemResetAttemptMs = 0;
#endif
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

namespace {
void ConvertWiiAiStereoBE16ToLE16(const uint8_t* data, int16_t* dst, size_t frameCount) noexcept {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && \
    (defined(__clang__) || defined(__GNUC__))
    // Wii AI stereo frames are [R_hi, R_lo, L_hi, L_lo]. Reversing the 4 bytes
    // yields little-endian [L_lo, L_hi, R_lo, R_hi] (left then right) in a
    // single REV32/bswap32 per stereo frame.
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
} // namespace

bool AudioBackend::PushWiiAiSamplesBE16(const uint8_t* data, size_t bytes) {
    if (!data || bytes == 0) {
        return false;
    }

    const size_t sampleCount = bytes / sizeof(int16_t);
    const size_t frameCount = sampleCount / 2;
    if (frameCount == 0) {
        return false;
    }

    // Convert stereo BE16 + R/L swap outside m_mutex so audio-thread lock hold
    // stays minimal and SDL event watches never stall on PCM conversion.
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
#if defined(__ANDROID__)
    if (m_initialized && (!m_stream || m_suspendedForBackground.load(std::memory_order_acquire) ||
                          g_pendingBackgroundSuspend.load(std::memory_order_acquire) ||
                          m_needsSubsystemReset.load(std::memory_order_acquire) ||
                          g_pendingForegroundResume.load(std::memory_order_acquire))) {
        if (!EnsureAndroidStreamActiveLocked()) {
            return true;
        }
    }
#endif
    if (!m_initialized || !m_stream) {
        return false;
    }

    const int lenBytes = static_cast<int>(stereoSamples * sizeof(int16_t));
    if (!QueueHasCapacityLocked(lenBytes)) {
        return true;
    }
    if (!SDL_PutAudioStreamData(m_stream, converted, lenBytes)) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_PutAudioStreamData failed: " << SDL_GetError() << std::endl;
#if defined(__ANDROID__)
        SDL_DestroyAudioStream(m_stream);
        m_stream = nullptr;
        m_needsSubsystemReset.store(true, std::memory_order_release);
        return true;
#else
        return false;
#endif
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
#if defined(__ANDROID__)
    if (m_initialized && (!m_stream || m_suspendedForBackground.load(std::memory_order_acquire) ||
                          g_pendingBackgroundSuspend.load(std::memory_order_acquire) ||
                          m_needsSubsystemReset.load(std::memory_order_acquire) ||
                          g_pendingForegroundResume.load(std::memory_order_acquire))) {
        if (!EnsureAndroidStreamActiveLocked()) {
            return true;
        }
    }
#endif
    if (!m_initialized || !m_stream) {
        return false;
    }

    const int lenBytes = static_cast<int>(sampleCount * sizeof(int16_t));
    if (!QueueHasCapacityLocked(lenBytes)) {
        return true;
    }
    if (!SDL_PutAudioStreamData(m_stream, samples, lenBytes)) {
        RT_LOG(RT_TAG_AUDIO) << "SDL_PutAudioStreamData failed: " << SDL_GetError() << std::endl;
#if defined(__ANDROID__)
        SDL_DestroyAudioStream(m_stream);
        m_stream = nullptr;
        m_needsSubsystemReset.store(true, std::memory_order_release);
        return true;
#else
        return false;
#endif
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
