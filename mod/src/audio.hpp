#pragma once

#include <fmod.hpp>
#include <fmod_dsp.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace vaapi_recorder {

/// Bounded handoff from FMOD's audio thread to the recorder IPC worker.
///
/// The DSP callback writes interleaved float PCM here; the worker reads the
/// exact number of samples belonging to each video frame. Neither side waits
/// on the other: overflow drops the oldest unread samples (keeping sync with
/// the current picture) and underrun is padded with
/// silence by the reader.
class AudioQueue {
public:
    bool reset(uint32_t sampleRate, uint32_t channels, std::string& error);
    void clear();

    /// Writes `frames` interleaved frames (each frame has `channels` floats).
    void write(float const* interleaved, uint32_t frames);
    /// Copies up to `frames` interleaved frames. Returns how many were present;
    /// the rest of `out` is filled with silence by the caller if needed.
    uint32_t read(float* out, uint32_t frames);

    uint32_t sampleRate() const { return m_sampleRate; }
    uint32_t channels() const { return m_channels; }
    uint64_t droppedFrames() const {
        return m_dropped.load(std::memory_order_relaxed);
    }

private:
    std::mutex m_mutex;
    std::vector<float> m_data;
    uint32_t m_sampleRate = 0;
    uint32_t m_channels = 0;
    uint32_t m_capacity = 0;
    uint32_t m_read = 0;
    uint32_t m_write = 0;
    uint32_t m_available = 0;
    std::atomic<uint64_t> m_dropped{0};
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
