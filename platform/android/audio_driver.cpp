// AAudio backend for the XAudio2-shaped adapter in xaudio2.h. Port of
// platform/macos/audio_driver.mm: same voice/slot model, same downmix, same
// completion callbacks; only the host output API differs.
//
// AudioQueue owned the buffers and called back per finished buffer. AAudio is
// pull-based, so each voice keeps the same 16 submit slots as a FIFO and the
// stream's data callback drains them, firing OnBufferEnd when a slot empties.
#include "xaudio2.h"
#include "android_shim.h"
#include <aaudio/AAudio.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr int32_t kOutputChannels = 2;
constexpr uint32_t kSlotFrames = 256;
constexpr uint32_t kSlotCount = 16;

HRESULT aaudioStatus(aaudio_result_t result) {
    return result == AAUDIO_OK ? S_OK : HRESULT(0x80040000u | (uint32_t(-result) & 0xffffu));
}

// DARK_ANDROID_AUDIO_DEVICE_ID plays the role of DARK_MAC_AUDIO_DEVICE_UID:
// an explicit output device for tests. AAudio ids are integers from
// AudioManager.getDevices(); absent or 0 means the default route.
int32_t audioRequestedDevice() {
    const char *configured = std::getenv("DARK_ANDROID_AUDIO_DEVICE_ID");
    if (!configured)
        return AAUDIO_UNSPECIFIED;
    char *end = nullptr;
    const long id = std::strtol(configured, &end, 10);
    if (!*configured || *end || id <= 0)
        throw std::runtime_error("DARK_ANDROID_AUDIO_DEVICE_ID must be a positive AAudio device id");
    return int32_t(id);
}

struct BuilderDeleter {
    void operator()(AAudioStreamBuilder *b) const noexcept { AAudioStreamBuilder_delete(b); }
};

// Opens a stereo float output at `rate`. The callbacks may be null for the
// mastering-voice probe. AAudio resamples when the device rate differs because
// the rate is set explicitly, so a mismatch afterwards is a real failure.
AAudioStream *audioOpenStream(int32_t rate, int32_t device, AAudioStream_dataCallback data,
                              AAudioStream_errorCallback error, void *user, aaudio_result_t &result) {
    AAudioStreamBuilder *raw = nullptr;
    result = AAudio_createStreamBuilder(&raw);
    if (result != AAUDIO_OK)
        return nullptr;
    std::unique_ptr<AAudioStreamBuilder, BuilderDeleter> builder(raw);
    AAudioStreamBuilder_setDirection(raw, AAUDIO_DIRECTION_OUTPUT);
    if (device != AAUDIO_UNSPECIFIED)
        AAudioStreamBuilder_setDeviceId(raw, device);
    AAudioStreamBuilder_setSampleRate(raw, rate);
    AAudioStreamBuilder_setChannelCount(raw, kOutputChannels);
    AAudioStreamBuilder_setFormat(raw, AAUDIO_FORMAT_PCM_FLOAT);
    // Shared mode: exclusive MMAP streams are refused on many devices and
    // would block other apps; low-latency shared still gets the fast mixer.
    AAudioStreamBuilder_setSharingMode(raw, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(raw, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setUsage(raw, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(raw, AAUDIO_CONTENT_TYPE_MUSIC);
    if (data)
        AAudioStreamBuilder_setDataCallback(raw, data, user);
    if (error)
        AAudioStreamBuilder_setErrorCallback(raw, error, user);
    AAudioStream *stream = nullptr;
    result = AAudioStreamBuilder_openStream(raw, &stream);
    if (result != AAUDIO_OK)
        return nullptr;
    if (AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_FLOAT ||
        AAudioStream_getChannelCount(stream) != kOutputChannels || AAudioStream_getSampleRate(stream) != rate) {
        DarkAndroidLog("[Audio] AAudio opened format=%d channels=%d rate=%d, wanted float/2/%d",
                       int(AAudioStream_getFormat(stream)), int(AAudioStream_getChannelCount(stream)),
                       int(AAudioStream_getSampleRate(stream)), int(rate));
        AAudioStream_close(stream);
        result = AAUDIO_ERROR_DISCONNECTED;
        return nullptr;
    }
    return stream;
}
} // namespace

struct IXAudio2SourceVoice::Impl {
    struct Slot {
        std::array<float, kSlotFrames * kOutputChannels> samples{};
        void *context = nullptr;
        uint32_t frames = 0;
    };
    struct Done {
        void *context;
        uint32_t frames;
    };
    IXAudio2SourceVoice *owner = nullptr;
    IXAudio2VoiceCallback *callback = nullptr;
    IXAudio2MasteringVoice *master = nullptr;
    uint32_t channels = 6, rate = 48000;
    int32_t device = AAUDIO_UNSPECIFIED;
    float volume = 1;
    // Master gain is read on the AAudio thread; AudioQueue applied it as a
    // queue parameter instead.
    std::atomic<float> masterGain{1};

    // FIFO of submitted buffers, guarded by `mutex`. The data callback holds
    // it only for the copy, never across guest callbacks.
    std::mutex mutex;
    std::array<Slot, kSlotCount> slots{};
    uint32_t head = 0, count = 0, headOffset = 0;

    std::atomic<uint32_t> queued{0};
    std::atomic<uint64_t> played{0};
    std::atomic<bool> destroyed{false};
    std::atomic<uint64_t> xruns{0};

    // Stream lifetime, guarded by `streamMutex` (never taken on the AAudio thread).
    std::mutex streamMutex;
    AAudioStream *stream = nullptr;
    bool started = false;

    // AAudio forbids closing a stream from its own error callback, so a
    // disconnect (headphones, BT, USB DAC) is handed to this worker to reopen.
    std::thread worker;
    std::mutex workerMutex;
    std::condition_variable workerWake;
    bool reopenRequested = false, workerStop = false;

    static aaudio_data_callback_result_t render(AAudioStream *, void *user, void *audio, int32_t frames) {
        auto &p = *static_cast<Impl *>(user);
        auto *out = static_cast<float *>(audio);
        std::array<Done, kSlotCount> done{};
        uint32_t doneCount = 0;
        uint32_t written = 0;
        const float gain = p.masterGain.load(std::memory_order_relaxed);
        {
            std::lock_guard lock(p.mutex);
            while (written < uint32_t(frames) && p.count) {
                auto &slot = p.slots[p.head];
                const uint32_t take = std::min(slot.frames - p.headOffset, uint32_t(frames) - written);
                const float *src = slot.samples.data() + size_t(p.headOffset) * kOutputChannels;
                float *dst = out + size_t(written) * kOutputChannels;
                for (uint32_t i = 0; i < take * kOutputChannels; ++i)
                    dst[i] = src[i] * gain;
                written += take;
                p.headOffset += take;
                if (p.headOffset == slot.frames) {
                    done[doneCount++] = {slot.context, slot.frames};
                    p.head = (p.head + 1) % kSlotCount;
                    --p.count;
                    p.headOffset = 0;
                }
            }
        }
        // Starvation plays silence. AudioQueue did the same and reported
        // nothing, so OnVoiceProcessingPassStart keeps its 0 argument below.
        if (written < uint32_t(frames))
            std::memset(out + size_t(written) * kOutputChannels, 0,
                        size_t(uint32_t(frames) - written) * kOutputChannels * sizeof(float));
        for (uint32_t i = 0; i < doneCount; ++i) {
            p.played.fetch_add(done[i].frames);
            p.queued.fetch_sub(1);
            if (!p.destroyed && p.callback) {
                p.callback->OnBufferEnd(done[i].context);
                p.callback->OnVoiceProcessingPassStart(0);
                p.callback->OnVoiceProcessingPassEnd();
            }
        }
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    static void error(AAudioStream *, void *user, aaudio_result_t result) {
        auto &p = *static_cast<Impl *>(user);
        if (p.destroyed)
            return;
        DarkAndroidLog("[Audio] AAudio stream error %d (%s)", int(result), AAudio_convertResultToText(result));
        {
            std::lock_guard lock(p.workerMutex);
            p.reopenRequested = true;
        }
        p.workerWake.notify_one();
    }

    aaudio_result_t open() {
        aaudio_result_t result = AAUDIO_OK;
        stream = audioOpenStream(int32_t(rate), device, &Impl::render, &Impl::error, this, result);
        if (!stream)
            return result;
        // Two bursts of device buffering: the 16-slot FIFO above already holds
        // the runtime's prefill, so extra device latency only adds delay.
        const int32_t burst = AAudioStream_getFramesPerBurst(stream);
        if (burst > 0)
            AAudioStream_setBufferSizeInFrames(stream, burst * 2);
        return AAUDIO_OK;
    }
    void closeStream() noexcept {
        if (!stream)
            return;
        AAudioStream_requestStop(stream);
        const int32_t x = AAudioStream_getXRunCount(stream);
        if (x > 0)
            xruns.fetch_add(uint64_t(x));
        const aaudio_result_t result = AAudioStream_close(stream);
        stream = nullptr;
        if (result != AAUDIO_OK)
            DarkAndroidLog("[Audio] AAudioStream_close failed: %d", int(result));
    }
    void reopenLoop() {
        std::unique_lock lock(workerMutex);
        for (;;) {
            workerWake.wait(lock, [&] { return reopenRequested || workerStop; });
            if (workerStop)
                return;
            reopenRequested = false;
            lock.unlock();
            aaudio_result_t result = AAUDIO_OK;
            {
                std::lock_guard streamLock(streamMutex);
                closeStream();
                // The route may take a moment to settle after an unplug.
                for (int attempt = 0; attempt < 5 && !destroyed; ++attempt) {
                    result = open();
                    if (result == AAUDIO_OK)
                        break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100 << attempt));
                }
                if (result == AAUDIO_OK && started)
                    result = AAudioStream_requestStart(stream);
            }
            DarkAndroidLog("[Audio] AAudio stream reopened after disconnect: %d", int(result));
            if (result != AAUDIO_OK && !destroyed && callback)
                callback->OnVoiceError(nullptr, aaudioStatus(result));
            lock.lock();
        }
    }
    void dispose() noexcept {
        if (destroyed.exchange(true))
            return;
        {
            std::lock_guard lock(workerMutex);
            workerStop = true;
        }
        workerWake.notify_one();
        if (worker.joinable())
            worker.join();
        std::lock_guard lock(streamMutex);
        closeStream();
    }
    ~Impl() { dispose(); }
};

IXAudio2SourceVoice::IXAudio2SourceVoice(const WAVEFORMATEX &format, IXAudio2VoiceCallback *callback,
                                         IXAudio2MasteringVoice *master)
    : impl(std::make_unique<Impl>()) {
    impl->owner = this;
    impl->callback = callback;
    impl->master = master;
    impl->channels = format.nChannels;
    impl->rate = format.nSamplesPerSec;
    impl->device = audioRequestedDevice();
    impl->masterGain = master->volume;
    const aaudio_result_t result = impl->open();
    if (result != AAUDIO_OK)
        throw std::runtime_error(std::string("AAudio stream open failed: ") + AAudio_convertResultToText(result));
    if (impl->device != AAUDIO_UNSPECIFIED)
        DarkAndroidLog("[AudioDevice] requested=%d selected=%d explicit=1", int(impl->device),
                       int(AAudioStream_getDeviceId(impl->stream)));
    impl->worker = std::thread([p = impl.get()] { p->reopenLoop(); });
    master->voices.push_back(this);
}
IXAudio2SourceVoice::~IXAudio2SourceVoice() {
    impl->dispose();
    if (impl->master)
        std::erase(impl->master->voices, this);
}
HRESULT IXAudio2SourceVoice::Start(UINT32) {
    std::lock_guard lock(impl->streamMutex);
    impl->started = true;
    return impl->stream ? aaudioStatus(AAudioStream_requestStart(impl->stream)) : S_OK;
}
HRESULT IXAudio2SourceVoice::Stop(UINT32) {
    // AudioQueuePause: keep queued buffers for the next Start.
    std::lock_guard lock(impl->streamMutex);
    impl->started = false;
    return impl->stream ? aaudioStatus(AAudioStream_requestPause(impl->stream)) : S_OK;
}
HRESULT IXAudio2SourceVoice::FlushSourceBuffers() {
    // AudioQueueStop(immediate): drop queued buffers without completion callbacks.
    aaudio_result_t result = AAUDIO_OK;
    {
        std::lock_guard lock(impl->streamMutex);
        impl->started = false;
        if (impl->stream)
            result = AAudioStream_requestStop(impl->stream);
    }
    {
        std::lock_guard lock(impl->mutex);
        impl->head = impl->count = impl->headOffset = 0;
        impl->queued = 0;
    }
    return aaudioStatus(result);
}
void IXAudio2SourceVoice::DestroyVoice() { delete this; }
HRESULT IXAudio2SourceVoice::SubmitSourceBuffer(const XAUDIO2_BUFFER *input) {
    if (!input || !input->pAudioData || !impl->channels || input->AudioBytes % (impl->channels * 4))
        return E_INVALIDARG;
    const uint32_t frames = input->AudioBytes / (impl->channels * 4);
    // A zero-length slot would never drain in render(); the runtime always
    // submits kAudioFramesPerSubmit, so treat empty buffers as invalid.
    if (!frames || frames > kSlotFrames)
        return E_INVALIDARG;
    std::lock_guard lock(impl->mutex);
    if (impl->count == kSlotCount)
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    auto &slot = impl->slots[(impl->head + impl->count) % kSlotCount];
    // Same 5.1 -> stereo fold-down as the AudioQueue path; GetOutputMatrix
    // below reports it so the runtime's headroom stays consistent.
    auto *src = reinterpret_cast<const float *>(input->pAudioData);
    auto *dst = slot.samples.data();
    for (uint32_t f = 0; f < frames; ++f) {
        float left = src[f * impl->channels], right = impl->channels > 1 ? src[f * impl->channels + 1] : left;
        if (impl->channels == 6) {
            left += .70710678f * src[f * 6 + 2] + .70710678f * src[f * 6 + 4];
            right += .70710678f * src[f * 6 + 2] + .70710678f * src[f * 6 + 5];
        }
        dst[f * 2] = left * impl->volume;
        dst[f * 2 + 1] = right * impl->volume;
    }
    slot.frames = frames;
    slot.context = input->pContext;
    ++impl->count;
    impl->queued.fetch_add(1);
    return S_OK;
}
HRESULT IXAudio2SourceVoice::SetVolume(float v) {
    impl->volume = v;
    return S_OK;
}
void IXAudio2SourceVoice::GetVolume(float *v) { *v = impl->volume; }
void IXAudio2SourceVoice::GetState(XAUDIO2_VOICE_STATE *v) {
    *v = {nullptr, impl->queued.load(), impl->played.load()};
}
void IXAudio2SourceVoice::GetVoiceDetails(XAUDIO2_VOICE_DETAILS *v) {
    *v = {0, 0, impl->channels, impl->rate};
}
void IXAudio2SourceVoice::GetOutputMatrix(IXAudio2MasteringVoice *, UINT32 source, UINT32 destination,
                                          float *matrix) {
    std::fill(matrix, matrix + source * destination, 0.f);
    if (destination != 2)
        return;
    for (UINT32 c = 0; c < source; ++c) {
        matrix[c] = c == 0 ? 1 : c == 2 ? .70710678f : c == 4 ? .70710678f : 0;
        matrix[source + c] = c == 1 ? 1 : c == 2 ? .70710678f : c == 5 ? .70710678f : 0;
    }
}
void IXAudio2SourceVoice::GetChannelVolumes(UINT32 n, float *volumes) {
    std::fill(volumes, volumes + n, 1.f);
}
void IXAudio2SourceVoice::GetFrequencyRatio(float *r) { *r = 1; }
HRESULT IXAudio2MasteringVoice::SetVolume(float v) {
    volume = v;
    for (auto *voice : voices)
        voice->impl->masterGain.store(v, std::memory_order_relaxed);
    return S_OK;
}
void IXAudio2MasteringVoice::GetVolume(float *v) { *v = volume; }
void IXAudio2MasteringVoice::GetVoiceDetails(XAUDIO2_VOICE_DETAILS *v) { *v = {0, 0, 2, 48000}; }
HRESULT IXAudio2MasteringVoice::GetChannelMask(DWORD *mask) {
    *mask = 3;
    return S_OK;
}
void IXAudio2MasteringVoice::DestroyVoice() { delete this; }
HRESULT IXAudio2::CreateMasteringVoice(IXAudio2MasteringVoice **out) {
    // AudioQueue always succeeded here. Probe AAudio once so a device with no
    // usable output returns ERROR_NOT_FOUND, which makes the shared driver
    // fall back to its paced silent sink instead of failing registration.
    try {
        aaudio_result_t result = AAUDIO_OK;
        AAudioStream *probe = audioOpenStream(48000, audioRequestedDevice(), nullptr, nullptr, nullptr, result);
        if (!probe) {
            DarkAndroidLog("[Audio] No AAudio output (%s)", AAudio_convertResultToText(result));
            *out = nullptr;
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }
        AAudioStream_close(probe);
    } catch (const std::exception &error) {
        DarkAndroidLog("[Audio] %s", error.what());
        *out = nullptr;
        return E_INVALIDARG;
    }
    master = new IXAudio2MasteringVoice;
    *out = master;
    return S_OK;
}
HRESULT IXAudio2::CreateSourceVoice(IXAudio2SourceVoice **out, const WAVEFORMATEX *f, UINT32, float,
                                    IXAudio2VoiceCallback *cb) {
    try {
        *out = new IXAudio2SourceVoice(*f, cb, master);
        return S_OK;
    } catch (const std::exception &error) {
        DarkAndroidLog("[Audio] %s", error.what());
        return E_FAIL;
    }
}
void IXAudio2::GetPerformanceData(XAUDIO2_PERFORMANCE_DATA *out) {
    // AudioQueue reported nothing here; AAudio's underrun count is the
    // closest match to XAudio2's engine glitches.
    uint64_t glitches = 0;
    if (master)
        for (auto *voice : master->voices) {
            auto &p = *voice->impl;
            glitches += p.xruns.load();
            std::lock_guard lock(p.streamMutex);
            if (p.stream) {
                const int32_t x = AAudioStream_getXRunCount(p.stream);
                if (x > 0)
                    glitches += uint64_t(x);
            }
        }
    *out = {UINT32(std::min<uint64_t>(glitches, UINT32_MAX))};
}
void IXAudio2::Release() { delete this; }
HRESULT XAudio2Create(IXAudio2 **out, UINT32, UINT32) {
    *out = new IXAudio2;
    return S_OK;
}

// Reuse the runtime's proven guest callback, prefill, cancellation and queue
// ownership logic; only its host audio API is supplied by AAudio above.
#include "../../runtime/native/audio_driver.cpp"
