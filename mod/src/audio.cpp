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

    // A dedicated worker drains this ring continuously, so this only has to
    // absorb a few hundred ms of IPC scheduling jitter. Sixteen seconds is a
    // generous safety margin while still being only a few MiB of RAM.
    const size_t capacity = static_cast<size_t>(sampleRate) * kRingSeconds;
    std::vector<float> data(capacity * channels, 0.f);
    m_data.swap(data);
    m_sampleRate = sampleRate;
    m_channels = channels;
    m_capacity = static_cast<uint32_t>(capacity);
    m_head.store(0, std::memory_order_release);
    m_tail.store(0, std::memory_order_release);
    m_clearTarget.store(0, std::memory_order_release);
    m_clearRequest.store(0, std::memory_order_release);
    m_clearApplied.store(0, std::memory_order_release);
    m_dropped.store(0, std::memory_order_release);
    m_peak.store(0, std::memory_order_release);
    return true;
}

void AudioQueue::clear() {
    // Snapshot the producer position now. Only the consumer moves m_tail, but
    // the producer owns m_head, so this marks the exact sample where a new
    // attempt begins without discarding audio published after the clear.
    m_clearTarget.store(m_head.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
    m_clearRequest.fetch_add(1, std::memory_order_release);
}

void AudioQueue::write(float const* interleaved, uint32_t frames) {
    if (!interleaved || frames == 0 || m_channels == 0 || m_capacity == 0) return;

    const uint64_t tail = m_tail.load(std::memory_order_acquire);
    const uint64_t head = m_head.load(std::memory_order_relaxed);
    const uint64_t pending = head - tail;
    const uint32_t room = pending < m_capacity
        ? static_cast<uint32_t>(m_capacity - pending) : 0u;
    const uint32_t accepted = std::min(frames, room);
    if (accepted < frames) {
        m_dropped.fetch_add(frames - accepted, std::memory_order_relaxed);
    }
    if (accepted == 0) return;

    const uint32_t position = static_cast<uint32_t>(head % m_capacity);
    const uint32_t first = std::min(accepted, m_capacity - position);
    const size_t channels = m_channels;
    const float* source = interleaved;
    float* destination = m_data.data() + static_cast<size_t>(position) * channels;
    std::memcpy(destination, source, static_cast<size_t>(first) * channels * sizeof(float));
    if (accepted > first) {
        std::memcpy(m_data.data(), source + static_cast<size_t>(first) * channels,
                    static_cast<size_t>(accepted - first) * channels * sizeof(float));
    }
    m_head.store(head + accepted, std::memory_order_release);

    const uint64_t newPending = (head + accepted) - m_tail.load(std::memory_order_acquire);
    uint64_t peak = m_peak.load(std::memory_order_relaxed);
    while (newPending > peak &&
           !m_peak.compare_exchange_weak(peak, newPending, std::memory_order_relaxed)) {}
}

uint32_t AudioQueue::read(float* out, uint32_t frames) {
    if (!out || frames == 0 || m_channels == 0 || m_capacity == 0) return 0;

    const uint64_t requestedClear = m_clearRequest.load(std::memory_order_acquire);
    if (requestedClear != m_clearApplied.load(std::memory_order_relaxed)) {
        // Drop only what was published before the clear was requested. Using
        // the producer's snapshot keeps samples that arrived after the first
        // video frame (or after a respawn) instead of losing a few ms here.
        m_tail.store(m_clearTarget.load(std::memory_order_relaxed),
                     std::memory_order_release);
        m_clearApplied.store(requestedClear, std::memory_order_release);
    }

    const uint64_t tail = m_tail.load(std::memory_order_acquire);
    const uint64_t head = m_head.load(std::memory_order_acquire);
    const uint32_t available = static_cast<uint32_t>(
        std::min<uint64_t>(frames, head - tail));
    if (available == 0) return 0;

    const uint32_t position = static_cast<uint32_t>(tail % m_capacity);
    const uint32_t first = std::min(available, m_capacity - position);
    const size_t channels = m_channels;
    std::memcpy(out, m_data.data() + static_cast<size_t>(position) * channels,
                static_cast<size_t>(first) * channels * sizeof(float));
    if (available > first) {
        std::memcpy(out + static_cast<size_t>(first) * channels, m_data.data(),
                    static_cast<size_t>(available - first) * channels * sizeof(float));
    }
    m_tail.store(tail + available, std::memory_order_release);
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

    geode::log::info("Audio tap attached: {} Hz, {} channel(s), {} s lock-free ring",
                     sampleRate, channels, AudioQueue::kRingSeconds);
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
