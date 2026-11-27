#include "audio.hpp"
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace dash {
namespace {

struct Activation : winrt::implements<Activation, IActivateAudioInterfaceCompletionHandler> {
    Handle done = makeEvent(true);
    HRESULT result = E_FAIL;
    winrt::com_ptr<IAudioClient> client;

    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) noexcept final {
        winrt::com_ptr<IUnknown> activated;
        HRESULT activationResult = E_FAIL;
        result = operation->GetActivateResult(&activationResult, activated.put());
        if (SUCCEEDED(result)) result = activationResult;
        if (SUCCEEDED(result)) result = activated->QueryInterface(client.put());
        SetEvent(done.get());
        return S_OK;
    }
};

winrt::com_ptr<IAudioClient> gameAudio() {
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT value{};
    value.vt = VT_BLOB;
    value.blob.cbSize = sizeof(params);
    value.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    auto callback = winrt::make_self<Activation>();
    winrt::com_ptr<IActivateAudioInterfaceAsyncOperation> operation;
    winrt::check_hresult(ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &value, callback.get(), operation.put()));
    if (WaitForSingleObject(callback->done.get(), 5000) != WAIT_OBJECT_0) {
        throw std::runtime_error("Geometry Dash audio activation timed out.");
    }
    winrt::check_hresult(callback->result);
    return callback->client;
}

struct Apartment {
    Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    ~Apartment() { winrt::uninit_apartment(); }
};

winrt::com_ptr<IMMDeviceEnumerator> deviceEnumerator() {
    winrt::com_ptr<IMMDeviceEnumerator> devices;
    winrt::check_hresult(CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), devices.put_void()));
    return devices;
}

winrt::com_ptr<IAudioClient> openEndpoint(EDataFlow direction, std::string_view id = {}) {
    auto devices = deviceEnumerator();
    winrt::com_ptr<IMMDevice> device;
    if (id.empty()) {
        winrt::check_hresult(devices->GetDefaultAudioEndpoint(direction, eConsole, device.put()));
    } else {
        if (FAILED(devices->GetDevice(winrt::to_hstring(id).c_str(), device.put()))) {
            throw std::runtime_error("Selected microphone is unavailable. Choose another input.");
        }
        DWORD status = 0;
        EDataFlow flow = eAll;
        winrt::check_hresult(device->GetState(&status));
        winrt::check_hresult(device.as<IMMEndpoint>()->GetDataFlow(&flow));
        if (status != DEVICE_STATE_ACTIVE || flow != direction) {
            throw std::runtime_error("Selected microphone is unavailable. Choose another input.");
        }
    }
    winrt::com_ptr<IAudioClient> client;
    winrt::check_hresult(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void()));
    return client;
}

using WaveFormat = std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)>;

WaveFormat sharedFormat(IAudioClient* client) {
    WAVEFORMATEX* value = nullptr;
    winrt::check_hresult(client->GetMixFormat(&value));
    return WaveFormat(value, &CoTaskMemFree);
}

winrt::com_ptr<IAudioCaptureClient> openStream(IAudioClient* client, WAVEFORMATEX const* format,
    HANDLE ready, bool loopback) {
    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    if (loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    winrt::check_hresult(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, format, nullptr));
    winrt::check_hresult(client->SetEventHandle(ready));
    winrt::com_ptr<IAudioCaptureClient> capture;
    winrt::check_hresult(client->GetService(__uuidof(IAudioCaptureClient), capture.put_void()));
    return capture;
}

template<typename T>
T sample(BYTE const* data) {
    T value;
    std::memcpy(&value, data, sizeof(T));
    return value;
}

class MicSamples {
    WORD tag_;
    WORD bytes_;

public:
    explicit MicSamples(WAVEFORMATEX const& format)
        : tag_(format.wFormatTag), bytes_(format.wBitsPerSample / 8) {
        if (tag_ == WAVE_FORMAT_EXTENSIBLE &&
            format.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
            tag_ = static_cast<WORD>(reinterpret_cast<WAVEFORMATEXTENSIBLE const&>(format).SubFormat.Data1);
        }
        const auto bits = format.wBitsPerSample;
        const bool supported = (tag_ == WAVE_FORMAT_IEEE_FLOAT && bits == 32) ||
            (tag_ == WAVE_FORMAT_PCM && (bits == 8 || bits == 16 || bits == 24 || bits == 32));
        if (!supported || !format.nChannels || format.nBlockAlign != format.nChannels * bytes_) {
            throw std::runtime_error("The microphone uses an unsupported sample format.");
        }
    }

    float read(BYTE const* frame, size_t channel) const {
        auto data = frame + channel * bytes_;
        if (tag_ == WAVE_FORMAT_IEEE_FLOAT) {
            auto value = sample<float>(data);
            return std::isfinite(value) ? value : 0.f;
        }
        if (bytes_ == 1) return (static_cast<int>(*data) - 128) / 128.f;
        if (bytes_ == 2) return sample<int16_t>(data) / 32768.f;
        if (bytes_ == 3) {
            auto raw = data[0] | (data[1] << 8) | (data[2] << 16);
            if (raw & 0x800000) raw -= 0x1000000;
            return raw / 8388608.f;
        }
        return sample<int32_t>(data) / 2147483648.f;
    }
};

struct StereoFrame {
    float left = 0.f;
    float right = 0.f;
};

class MicPlayback {
    Handle ready_ = makeEvent();
    winrt::com_ptr<IAudioClient> client_;
    winrt::com_ptr<IAudioRenderClient> render_;
    UINT32 endpointFrames_ = 0;
    std::vector<StereoFrame> queue_;
    size_t read_ = 0;
    size_t size_ = 0;

public:
    explicit MicPlayback(DWORD rate) : queue_(std::max<DWORD>(1, rate / 20)) {
        try {
            client_ = openEndpoint(eRender);
            constexpr WORD stereoBytes = sizeof(StereoFrame);
            WAVEFORMATEX stereo{WAVE_FORMAT_IEEE_FLOAT, 2, rate, rate * stereoBytes, stereoBytes, 32, 0};
            constexpr DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
                | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            winrt::check_hresult(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &stereo, nullptr));
            winrt::check_hresult(client_->SetEventHandle(ready_.get()));
            winrt::check_hresult(client_->GetBufferSize(&endpointFrames_));
            winrt::check_hresult(client_->GetService(__uuidof(IAudioRenderClient), render_.put_void()));
            submit();
            winrt::check_hresult(client_->Start());
        } catch (winrt::hresult_error const& error) {
            throw std::runtime_error("Speaker output: " + winrt::to_string(error.message()));
        }
    }

    ~MicPlayback() { client_->Stop(); }
    HANDLE event() const { return ready_.get(); }

    void push(StereoFrame frame) {
        queue_[(read_ + size_) % queue_.size()] = frame;
        if (size_ == queue_.size()) read_ = (read_ + 1) % queue_.size();
        else ++size_;
    }

    void submit() {
        UINT32 padding = 0;
        winrt::check_hresult(client_->GetCurrentPadding(&padding));
        auto frames = endpointFrames_ - padding;
        if (!frames) return;
        BYTE* buffer = nullptr;
        winrt::check_hresult(render_->GetBuffer(frames, &buffer));
        auto toWrite = std::min<size_t>(frames, size_);
        if (toWrite) {
            auto out = reinterpret_cast<StereoFrame*>(buffer);
            auto first = std::min(toWrite, queue_.size() - read_);
            std::copy_n(queue_.data() + read_, first, out);
            std::copy_n(queue_.data(), toWrite - first, out + first);
            std::fill(out + toWrite, out + frames, StereoFrame{});
            read_ = (read_ + toWrite) % queue_.size();
            size_ -= toWrite;
        }
        winrt::check_hresult(render_->ReleaseBuffer(frames, toWrite ? 0 : AUDCLNT_BUFFERFLAGS_SILENT));
    }
};

template<typename T>
void writeValue(std::ofstream& stream, T const& value) {
    stream.write(reinterpret_cast<char const*>(&value), sizeof(value));
}

}

std::vector<InputDevice> listMicrophones() {
    // PKEY_Device_FriendlyName
    constexpr PROPERTYKEY friendlyName{{0xa45c254e, 0xdf1c, 0x4efd,
        {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    try {
        Apartment apartment;
        auto enumerator = deviceEnumerator();
        winrt::com_ptr<IMMDeviceCollection> endpoints;
        winrt::check_hresult(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, endpoints.put()));
        UINT count = 0;
        winrt::check_hresult(endpoints->GetCount(&count));
        std::vector<InputDevice> result;
        for (UINT i = 0; i < count; ++i) {
            winrt::com_ptr<IMMDevice> device;
            LPWSTR rawId = nullptr;
            if (FAILED(endpoints->Item(i, device.put())) || FAILED(device->GetId(&rawId))) continue;
            std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> id(rawId, &CoTaskMemFree);
            std::string name = "Microphone " + std::to_string(i + 1);
            winrt::com_ptr<IPropertyStore> store;
            if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, store.put()))) {
                struct Property {
                    PROPVARIANT value{};
                    ~Property() { PropVariantClear(&value); }
                } property;
                if (SUCCEEDED(store->GetValue(friendlyName, &property.value)) &&
                    property.value.vt == VT_LPWSTR && property.value.pwszVal && *property.value.pwszVal) {
                    name = winrt::to_string(property.value.pwszVal);
                }
            }
            result.push_back({winrt::to_string(id.get()), std::move(name)});
        }
        std::ranges::stable_sort(result, {}, &InputDevice::name);
        return result;
    } catch (winrt::hresult_error const& error) {
        throw std::runtime_error("Microphone list: " + winrt::to_string(error.message()));
    }
}

void testMicrophone(HANDLE stop, std::string_view device, std::atomic_int const& volume,
    std::function<void(float)> onPeak) {
    try {
        Apartment apartment;
        auto ready = makeEvent();
        auto client = openEndpoint(eCapture, device);
        auto format = sharedFormat(client.get());
        MicSamples samples(*format);
        auto capture = openStream(client.get(), format.get(), ready.get(), false);
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return;
        MicPlayback speaker(format->nSamplesPerSec);
        winrt::check_hresult(client->Start());
        struct StopClient { IAudioClient* client; ~StopClient() { client->Stop(); } } guard{client.get()};
        auto deadline = GetTickCount64() + 15000;
        HANDLE events[] = {stop, ready.get(), speaker.event()};
        while (GetTickCount64() < deadline) {
            auto wait = WaitForMultipleObjects(3, events, FALSE, 40);
            if (wait == WAIT_OBJECT_0) break;
            if (wait == WAIT_FAILED) throw std::runtime_error("Could not wait for microphone or speaker.");
            float peak = 0.f;
            bool received = false;
            auto gain = std::clamp(volume.load(), 0, 200) / 100.f;
            for (int i = 0; i < 12; ++i) {
                UINT32 frames = 0;
                winrt::check_hresult(capture->GetNextPacketSize(&frames));
                if (!frames) break;
                BYTE* data = nullptr;
                DWORD flags = 0;
                winrt::check_hresult(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr));
                received = received || frames != 0;
                const bool silent = !data || (flags & AUDCLNT_BUFFERFLAGS_SILENT);
                for (UINT32 frame = 0; frame < frames; ++frame) {
                    StereoFrame out;
                    if (!silent) {
                        auto input = data + static_cast<size_t>(frame) * format->nBlockAlign;
                        out.left = std::clamp(samples.read(input, 0) * gain, -1.f, 1.f);
                        out.right = format->nChannels == 1 ? out.left :
                            std::clamp(samples.read(input, 1) * gain, -1.f, 1.f);
                        peak = std::max({peak, std::abs(out.left), std::abs(out.right)});
                    }
                    speaker.push(out);
                }
                winrt::check_hresult(capture->ReleaseBuffer(frames));
            }
            if (received) onPeak(peak);
            try {
                speaker.submit();
            } catch (winrt::hresult_error const& error) {
                throw std::runtime_error("Speaker output: " + winrt::to_string(error.message()));
            }
        }
    } catch (winrt::hresult_error const& error) {
        throw std::runtime_error("Microphone: " + winrt::to_string(error.message()));
    }
}

AudioTrack::AudioTrack(std::filesystem::path const& path, bool mic, std::string_view device) {
    WAVEFORMATEX pcm{};
    pcm.wFormatTag = WAVE_FORMAT_PCM;
    pcm.nChannels = 2;
    pcm.nSamplesPerSec = 44100;
    pcm.wBitsPerSample = 16;
    pcm.nBlockAlign = 4;
    pcm.nAvgBytesPerSec = pcm.nSamplesPerSec * pcm.nBlockAlign;
    WAVEFORMATEX* format = &pcm;
    WaveFormat mix{nullptr, &CoTaskMemFree};
    try {
        client_ = mic ? openEndpoint(eCapture, device) : gameAudio();
        if (mic) {
            mix = sharedFormat(client_.get());
            format = mix.get();
        }
        capture_ = openStream(client_.get(), format, ready_.get(), !mic);
    } catch (winrt::hresult_error const& error) {
        throw std::runtime_error(std::string(mic ? "Microphone: " : "Geometry Dash audio: ") +
            winrt::to_string(error.message()));
    }

    rate_ = format->nSamplesPerSec;
    block_ = format->nBlockAlign;
    zeros_.assign(8192 * block_, format->wBitsPerSample == 8 ? static_cast<char>(0x80) : 0);
    wave_.exceptions(std::ios::failbit | std::ios::badbit);
    wave_.open(path, std::ios::binary | std::ios::trunc);
    wave_.write("RIFF", 4);
    writeValue(wave_, uint32_t{0});
    wave_.write("WAVEfmt ", 8);
    auto bytes = format->wFormatTag == WAVE_FORMAT_PCM ? uint32_t{16}
        : static_cast<uint32_t>(sizeof(WAVEFORMATEX) + format->cbSize);
    writeValue(wave_, bytes);
    wave_.write(reinterpret_cast<char const*>(format), bytes);
    if (bytes % 2) wave_.put(0);
    wave_.write("data", 4);
    sizeOffset_ = wave_.tellp();
    writeValue(wave_, uint32_t{0});
    wave_.flush();
}

AudioTrack::~AudioTrack() {
    try { finish(); } catch (...) {}
}

void AudioTrack::start() {
    winrt::check_hresult(client_->Start());
    running_ = true;
}

void AudioTrack::writeFrames(BYTE const* data, UINT64 frames) {
    if ((samples_ + frames) * block_ > 0xffff0000ULL) {
        throw std::runtime_error("Audio reached its per-recording file size limit.");
    }
    wave_.write(reinterpret_cast<char const*>(data), static_cast<std::streamsize>(frames * block_));
    samples_ += frames;
}

void AudioTrack::writeSilence(UINT64 frames) {
    while (frames) {
        auto batch = std::min<UINT64>(frames, 8192);
        writeFrames(reinterpret_cast<BYTE const*>(zeros_.data()), batch);
        frames -= batch;
    }
}

void AudioTrack::drain(int64_t epoch, int64_t end) {
    auto limit = end > 0 ? static_cast<UINT64>(end) * rate_ / 10'000'000 : UINT64_MAX;
    // Limit each pass so a busy audio device cannot delay video or the stop signal.
    for (int batch = 0; batch < 32; ++batch) {
        if (samples_ >= limit) return;
        UINT32 pending = 0;
        winrt::check_hresult(capture_->GetNextPacketSize(&pending));
        if (!pending) return;
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 timestamp = 0;
        winrt::check_hresult(capture_->GetBuffer(&data, &frames, &flags, nullptr, &timestamp));
        try {
            // WASAPI and window capture use the same QPC clock, in 100 ns units.
            int64_t start = static_cast<int64_t>(samples_);
            if (timestamp && !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)
                && std::abs(static_cast<int64_t>(timestamp) - clock100ns()) < 50'000'000) {
                auto timedStart = (static_cast<int64_t>(timestamp) - epoch) * rate_ / 10'000'000;
                if (!samples_ || flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY
                    || std::abs(timedStart - start) > static_cast<int64_t>(rate_ / 50)) {
                    start = timedStart;
                }
            }
            auto skip = std::clamp<int64_t>(static_cast<int64_t>(samples_) - start, 0, frames);
            if (start > static_cast<int64_t>(samples_)) writeSilence(std::min(static_cast<UINT64>(start), limit) - samples_);
            if (frames > skip) {
                auto count = std::min<UINT64>(frames - skip, limit - samples_);
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) writeSilence(count);
                else if (count) writeFrames(data + skip * block_, count);
            }
        } catch (...) {
            capture_->ReleaseBuffer(frames);
            throw;
        }
        winrt::check_hresult(capture_->ReleaseBuffer(frames));
    }
}

void AudioTrack::padTo(int64_t elapsed) {
    if (elapsed <= 0) return;
    auto target = static_cast<UINT64>(elapsed) * rate_ / 10'000'000;
    if (target > samples_) writeSilence(target - samples_);
}

void AudioTrack::padSilence(int64_t epoch) {
    // Loopback can stop reporting packets entirely while the game is silent.
    // Allow late packets to arrive before filling the confirmed gap.
    padTo(clock100ns() - epoch - 2'500'000);
}

void AudioTrack::finish() {
    if (running_) {
        client_->Stop();
        running_ = false;
    }
    if (!wave_.is_open()) return;
    // Keep the streaming PCM data frame-aligned without a trailing RIFF pad byte.
    if (!samples_ || (samples_ * block_) % 2) writeSilence(1);
    auto bytes = static_cast<uint32_t>(samples_ * block_);
    auto riffBytes = static_cast<uint32_t>(wave_.tellp() - std::streamoff{8});
    wave_.seekp(4);
    writeValue(wave_, riffBytes);
    wave_.seekp(sizeOffset_);
    writeValue(wave_, bytes);
    wave_.close();
}

}
