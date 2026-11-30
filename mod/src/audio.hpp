#pragma once

#include <fmod.hpp>
#include <fmod_dsp.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace vaapi_recorder {

/// Lock-free single-producer/single-consumer handoff from FMOD's audio thread
/// to the dedicated audio IPC worker.
///
/// The DSP callback never blocks: it publishes interleaved float PCM into a
/// 16-second ring. A separate worker drains it continuously, so a slow video
/// pipe can no longer make the reader request audio faster than FMOD produces
/// it (silence padding) or overflow the ring (dropped audio). The ring is only
/// a jitter absorber; the helper writes every received sample to /dev/shm.
class AudioQueue {
public:
    static constexpr uint32_t kRingSeconds = 16;

    bool reset(uint32_t sampleRate, uint32_t channels, std::string& error);
    /// Requests that the consumer drop pending samples. The consumer applies it
    /// at its next read, so only the consumer ever moves the read cursor.
    void clear();

    /// Writes `frames` interleaved frames (each frame has `channels` floats).
    void write(float const* interleaved, uint32_t frames);
    /// Copies up to `frames` interleaved frames. Returns the number copied;
    /// callers must never pad a short read with silence.
    uint32_t read(float* out, uint32_t frames);
    bool hasPending() const {
        return m_head.load(std::memory_order_acquire) !=
               m_tail.load(std::memory_order_acquire);
    }

    uint32_t sampleRate() const { return m_sampleRate; }
    uint32_t channels() const { return m_channels; }
    uint64_t producedFrames() const { return m_head.load(std::memory_order_acquire); }
    uint64_t consumedFrames() const { return m_tail.load(std::memory_order_acquire); }
    uint64_t droppedFrames() const { return m_dropped.load(std::memory_order_relaxed); }
    uint64_t peakPendingFrames() const { return m_peak.load(std::memory_order_relaxed); }

private:
    std::vector<float> m_data;
    uint32_t m_sampleRate = 0;
    uint32_t m_channels = 0;
    uint32_t m_capacity = 0;
    std::atomic<uint64_t> m_head{0};          // producer: next frame to write
    std::atomic<uint64_t> m_tail{0};          // consumer: next frame to read
    std::atomic<uint64_t> m_clearTarget{0};   // producer snapshots m_head here
    std::atomic<uint64_t> m_clearRequest{0};  // producer increments after target
    std::atomic<uint64_t> m_clearApplied{0};  // consumer acknowledges
    std::atomic<uint64_t> m_dropped{0};
    std::atomic<uint64_t> m_peak{0};
};

/// Installs a pass-through DSP on FMOD's master channel group. It copies audio
/// unchanged to the speakers and taps the final mix into a session's AudioQueue.
class AudioCapture {
public:
    static AudioCapture& get();

    /// Queries FMOD's software format, prepares `queue`, and attaches the DSP.
    bool start(AudioQueue* queue, uint32_t& sampleRate, uint32_t& channels,
               std::string& error);
    void stop();

private:
    AudioCapture() = default;

    static FMOD_RESULT F_CALL process(
        FMOD_DSP_STATE* dspState,
        unsigned int length,
        FMOD_DSP_BUFFER_ARRAY const* input,
        FMOD_DSP_BUFFER_ARRAY* output,
        FMOD_BOOL inputsIdle,
        FMOD_DSP_PROCESS_OPERATION operation
    );

    std::atomic<AudioQueue*> m_queue{nullptr};
    FMOD::System* m_system = nullptr;
    FMOD::ChannelGroup* m_master = nullptr;
    FMOD::DSP* m_dsp = nullptr;
};

} // namespace vaapi_recorder
