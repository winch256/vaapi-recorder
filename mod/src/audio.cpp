#include "audio.hpp"

#include <Geode/loader/Log.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>

#include <algorithm>
#include <cstring>
#include <fmod_errors.h>

namespace vaapi_recorder {

namespace {

std::string fmodError(char const* what, FMOD_RESULT result) {
    return std::string(what) + ": " + FMOD_ErrorString(result);
}

float sampleAt(FMOD_DSP_BUFFER_ARRAY const& input, uint32_t frame, uint32_t channel) {
    int firstChannel = 0;
    for (int buffer = 0; buffer < input.numbuffers; ++buffer) {
        const int channels = input.buffernumchannels[buffer];
        if (channels <= 0 || !input.buffers[buffer]) {
            firstChannel += std::max(0, channels);
            continue;
        }
        if (channel >= static_cast<uint32_t>(firstChannel) &&
            channel < static_cast<uint32_t>(firstChannel + channels)) {
            return input.buffers[buffer][static_cast<size_t>(frame) * channels +
                                        (channel - firstChannel)];
        }
        firstChannel += channels;
    }
    return 0.f;
}

void fillChunk(float* out, FMOD_DSP_BUFFER_ARRAY const& input, uint32_t offset,
               uint32_t frames, uint32_t channels) {
    int totalChannels = 0;
    for (int i = 0; i < input.numbuffers; ++i) {
        totalChannels += input.buffernumchannels[i];
    }

    for (uint32_t i = 0; i < frames; ++i) {
        const uint32_t frame = offset + i;
        const float left = sampleAt(input, frame, 0);
        const float right = totalChannels > 1 ? sampleAt(input, frame, 1) : left;
        if (channels >= 2) {
            out[i * 2] = left;
            out[i * 2 + 1] = right;
        } else {
            out[i] = left;
        }
    }
}

} // namespace

bool AudioQueue::reset(uint32_t sampleRate, uint32_t channels, std::string& error) {
    if (sampleRate < 8000 || sampleRate > 192000) {
        error = "unsupported FMOD sample rate: " + std::to_string(sampleRate);
        return false;
    }
    if (channels == 0 || channels > 2) {
        error = "unsupported FMOD channel count: " + std::to_string(channels);
        return false;
    }

    // Two seconds of stereo PCM absorbs scheduling jitter without blocking
    // either the audio callback or the IPC worker.
    const size_t capacity = static_cast<size_t>(sampleRate) * 2u;
    std::vector<float> data(capacity * channels, 0.f);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_data.swap(data);
        m_sampleRate = sampleRate;
        m_channels = channels;
        m_capacity = static_cast<uint32_t>(capacity);
        m_read = 0;
        m_write = 0;
        m_available = 0;
    }
    m_dropped.store(0, std::memory_order_release);
    return true;
}

void AudioQueue::clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_read = 0;
    m_write = 0;
    m_available = 0;
}

void AudioQueue::write(float const* interleaved, uint32_t frames) {
    if (!interleaved || frames == 0 || m_channels == 0 || m_capacity == 0) return;

    std::lock_guard<std::mutex> lock(m_mutex);

    uint32_t dropped = 0;
    if (frames > m_capacity) {
        // Keep only the newest part of an oversized callback block.
        dropped = frames - m_capacity;
        interleaved += static_cast<size_t>(dropped) * m_channels;
        frames = m_capacity;
    }
    if (frames > m_capacity - m_available) {
        // Drop the oldest unread samples. A short skip is preferable to a
        // growing lag: the worker then reads audio that matches the current
        // video frame instead of replaying stale sound.
        const uint32_t overflow = frames - (m_capacity - m_available);
        m_read = (m_read + overflow) % m_capacity;
        m_available -= overflow;
        dropped += overflow;
    }
    if (dropped) m_dropped.fetch_add(dropped, std::memory_order_relaxed);

    const uint32_t first = std::min(frames, m_capacity - m_write);
    const size_t channelCount = m_channels;
    std::memcpy(m_data.data() + static_cast<size_t>(m_write) * channelCount,
                interleaved, static_cast<size_t>(first) * channelCount * sizeof(float));
    if (frames > first) {
        std::memcpy(m_data.data(), interleaved + static_cast<size_t>(first) * channelCount,
                    static_cast<size_t>(frames - first) * channelCount * sizeof(float));
    }
    m_write = (m_write + frames) % m_capacity;
    m_available += frames;
}

uint32_t AudioQueue::read(float* out, uint32_t frames) {
    if (!out || frames == 0 || m_channels == 0 || m_capacity == 0) {
        if (out && frames) {
            std::memset(out, 0, static_cast<size_t>(frames) *
                                    std::max<uint32_t>(1, m_channels) * sizeof(float));
        }
        return 0;
    }

    uint32_t available = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        available = std::min(frames, m_available);
        const size_t channelCount = m_channels;

        const uint32_t first = std::min(available, m_capacity - m_read);
        std::memcpy(out, m_data.data() + static_cast<size_t>(m_read) * channelCount,
                    static_cast<size_t>(first) * channelCount * sizeof(float));
        if (available > first) {
            std::memcpy(out + static_cast<size_t>(first) * channelCount,
                        m_data.data(),
                        static_cast<size_t>(available - first) * channelCount * sizeof(float));
        }
        m_read = (m_read + available) % m_capacity;
        m_available -= available;
    }

    if (available < frames) {
        std::memset(out + static_cast<size_t>(available) * m_channels, 0,
                    static_cast<size_t>(frames - available) * m_channels * sizeof(float));
    }
    return available;
}

AudioCapture& AudioCapture::get() {
    static AudioCapture instance;
    return instance;
}

FMOD_RESULT F_CALL AudioCapture::process(FMOD_DSP_STATE* dspState, unsigned int length,
                                         FMOD_DSP_BUFFER_ARRAY const* input,
                                         FMOD_DSP_BUFFER_ARRAY* output,
                                         FMOD_BOOL, FMOD_DSP_PROCESS_OPERATION operation) {
    if (!input || !output) return FMOD_ERR_INVALID_PARAM;

    if (operation == FMOD_DSP_PROCESS_QUERY) {
        // Straight passthrough: keep FMOD's buffer layout unchanged.
        *output = *input;
        return FMOD_OK;
    }
    if (operation != FMOD_DSP_PROCESS_PERFORM) return FMOD_OK;

    const int buffers = std::min(input->numbuffers, output->numbuffers);
    for (int i = 0; i < buffers; ++i) {
        const float* in = input->buffers[i];
        float* out = output->buffers[i];
        if (!in || !out || in == out) continue;
        std::memcpy(out, in, static_cast<size_t>(length) *
                                 static_cast<size_t>(std::max(0, input->buffernumchannels[i])) *
                                 sizeof(float));
    }

    void* userdata = nullptr;
    if (dspState && dspState->functions && dspState->functions->getuserdata) {
        dspState->functions->getuserdata(dspState, &userdata);
    }
    auto* queue = static_cast<AudioQueue*>(userdata);
    if (!queue) queue = get().m_queue.load(std::memory_order_acquire);
    if (!queue || length == 0) return FMOD_OK;

    // A stack block keeps the audio callback allocation-free.
    constexpr uint32_t kChunkFrames = 256;
    float chunk[kChunkFrames * 2];
    for (uint32_t offset = 0; offset < length; offset += kChunkFrames) {
        const uint32_t frames = std::min(kChunkFrames, length - offset);
        fillChunk(chunk, *input, offset, frames, queue->channels());
        queue->write(chunk, frames);
    }
    return FMOD_OK;
}

bool AudioCapture::start(AudioQueue* queue, uint32_t& sampleRate, uint32_t& channels,
                         std::string& error) {
    stop();
    if (!queue) {
        error = "audio queue is unavailable";
        return false;
    }

    auto* engine = FMODAudioEngine::sharedEngine();
    if (!engine || !engine->m_system) {
        error = "FMOD audio engine is not initialized";
        return false;
    }

    int rate = 0;
    int rawSpeakers = 0;
    FMOD_SPEAKERMODE speakerMode = FMOD_SPEAKERMODE_STEREO;
    auto result = engine->m_system->getSoftwareFormat(&rate, &speakerMode, &rawSpeakers);
    if (result != FMOD_OK) {
        error = fmodError("getSoftwareFormat failed", result);
        return false;
    }
    if (rate < 8000 || rate > 192000) {
        error = "unsupported FMOD sample rate: " + std::to_string(rate);
        return false;
    }

    const uint32_t channelCount = rawSpeakers > 0
        ? std::min<uint32_t>(static_cast<uint32_t>(rawSpeakers), 2u)
        : 2u;
    if (!queue->reset(static_cast<uint32_t>(rate), channelCount, error)) return false;

    FMOD::ChannelGroup* master = nullptr;
    result = engine->m_system->getMasterChannelGroup(&master);
    if (result != FMOD_OK || !master) {
        error = result == FMOD_OK ? "FMOD master channel group is unavailable"
                                  : fmodError("getMasterChannelGroup failed", result);
        return false;
    }

    FMOD_DSP_DESCRIPTION description{};
    description.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
    std::strncpy(description.name, "VAAPI Recorder Tap", sizeof(description.name) - 1);
    description.version = 1;
    description.numinputbuffers = 1;
    description.numoutputbuffers = 1;
    description.process = &AudioCapture::process;
    description.userdata = queue;

    FMOD::DSP* dsp = nullptr;
    result = engine->m_system->createDSP(&description, &dsp);
    if (result != FMOD_OK || !dsp) {
        error = result == FMOD_OK ? "createDSP returned no DSP"
                                  : fmodError("createDSP failed", result);
        return false;
    }
    dsp->setUserData(queue);

    // Publish the queue before the DSP becomes active in the mix.
    m_queue.store(queue, std::memory_order_release);
    result = master->addDSP(FMOD_CHANNELCONTROL_DSP_TAIL, dsp);
    if (result != FMOD_OK) {
        m_queue.store(nullptr, std::memory_order_release);
        dsp->release();
        error = fmodError("addDSP failed", result);
        return false;
    }

    m_system = engine->m_system;
    m_master = master;
    m_dsp = dsp;
    sampleRate = static_cast<uint32_t>(rate);
    channels = channelCount;

    geode::log::info("Audio tap attached: {} Hz, {} channel(s), {} s ring",
                     sampleRate, channels, 2);
    return true;
}

void AudioCapture::stop() {
    m_queue.store(nullptr, std::memory_order_release);
    if (m_master && m_dsp) m_master->removeDSP(m_dsp);
    if (m_dsp) m_dsp->release();
    m_system = nullptr;
    m_master = nullptr;
    m_dsp = nullptr;
}

} // namespace vaapi_recorder
