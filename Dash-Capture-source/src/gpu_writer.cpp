#include "gpu_writer.hpp"
#include "fragment_timing.hpp"

#include <codecapi.h>
#include <d3d11_4.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <oleauto.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <format>
#include <thread>

namespace dash {
namespace {

// The 25H2 pipeline supports this option. The 26100 SDK deployed here predates its declaration.
constexpr GUID onlyHardware{0xf9074427, 0xbf8b, 0x4f69, {0xbb, 0xaf, 0x52, 0x49, 0x69, 0x05, 0x6f, 0xb6}};

bool canRequireMatchingHardware() {
    using VersionFn = LONG (WINAPI*)(OSVERSIONINFOW*);
    auto getVersion = reinterpret_cast<VersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    OSVERSIONINFOW os{};
    os.dwOSVersionInfoSize = sizeof(os);
    return getVersion && !getVersion(&os) && os.dwBuildNumber >= 26200;
}

winrt::com_ptr<IMFTransform> videoEncoderTransform(IMFSinkWriter* sink, DWORD stream) {
    winrt::com_ptr<IMFSinkWriterEx> extended;
    if (FAILED(sink->QueryInterface(extended.put()))) return {};
    for (DWORD index = 0; index < 8; ++index) {
        GUID category{};
        winrt::com_ptr<IMFTransform> transform;
        if (FAILED(extended->GetTransformForStream(stream, index, &category, transform.put()))) return {};
        if (IsEqualGUID(category, MFT_CATEGORY_VIDEO_ENCODER)) return transform;
    }
    return {};
}

bool hasDirectHardwareTransform(IMFTransform* transform) {
    winrt::com_ptr<IMFAttributes> caps;
    UINT32 d3d = 0;
    MF_ATTRIBUTE_TYPE devicePath{};
    return transform && SUCCEEDED(transform->GetAttributes(caps.put())) && caps
        && SUCCEEDED(caps->GetItemType(MFT_ENUM_HARDWARE_URL_Attribute, &devicePath))
        && devicePath == MF_ATTRIBUTE_STRING
        && SUCCEEDED(caps->GetUINT32(MF_SA_D3D11_AWARE, &d3d)) && d3d;
}

bool lowLatencyVbrIsActive(IMFTransform* transform) {
    winrt::com_ptr<ICodecAPI> codec;
    if (!transform || FAILED(transform->QueryInterface(codec.put()))) return false;
    auto unsignedProperty = [&](GUID const& key) -> std::optional<ULONG> {
        VARIANT value{};
        auto result = codec->GetValue(&key, &value);
        std::optional<ULONG> property;
        if (SUCCEEDED(result) && value.vt == VT_UI4) property = value.ulVal;
        VariantClear(&value);
        return property;
    };
    return unsignedProperty(CODECAPI_AVEncCommonRateControlMode) == eAVEncCommonRateControlMode_PeakConstrainedVBR
        && unsignedProperty(CODECAPI_AVEncMPVDefaultBPictureCount).value_or(0) == 0;
}

void check(HRESULT result, std::string_view step) {
    if (FAILED(result)) throw std::runtime_error(std::format("{} (0x{:08x})", step, static_cast<uint32_t>(result)));
}

struct Foundation {
    Foundation() { winrt::check_hresult(MFStartup(MF_VERSION, MFSTARTUP_LITE)); }
    ~Foundation() { MFShutdown(); }
};

struct FragmentedSink {
    winrt::com_ptr<IMFMediaSink> sink;
    ~FragmentedSink() { if (sink) sink->Shutdown(); }
};

winrt::com_ptr<IMFMediaType> videoType(GUID subtype, int width, int height, int fps) {
    winrt::com_ptr<IMFMediaType> type;
    winrt::check_hresult(MFCreateMediaType(type.put()));
    winrt::check_hresult(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    winrt::check_hresult(type->SetGUID(MF_MT_SUBTYPE, subtype));
    winrt::check_hresult(MFSetAttributeSize(type.get(), MF_MT_FRAME_SIZE, width, height));
    winrt::check_hresult(MFSetAttributeRatio(type.get(), MF_MT_FRAME_RATE, fps, 1));
    winrt::check_hresult(MFSetAttributeRatio(type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    winrt::check_hresult(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    winrt::check_hresult(type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
    winrt::check_hresult(type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
    winrt::check_hresult(type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
    winrt::check_hresult(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));
    return type;
}

}

struct GpuVideoWriter::Impl {
    struct CapturedFrame {
        Frame frame;
        int64_t slot;
    };

    Foundation foundation;
    winrt::com_ptr<IMFDXGIDeviceManager> manager;
    winrt::com_ptr<IMFVideoSampleAllocatorEx> pool;
    winrt::com_ptr<IMFVideoSampleAllocatorEx> repeatPool;
    winrt::com_ptr<ID3D11DeviceContext> context;
    winrt::com_ptr<IMFMediaType> input;
    winrt::com_ptr<IMFAttributes> surfaces;
    FragmentedSink file;
    winrt::com_ptr<IMFSinkWriter> sink;
    std::shared_ptr<FrameTimeline> timeline;
    DWORD stream = 0;
    FrameClock clock;
    std::atomic_uint64_t count{0};
    uint64_t fresh = 0;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<CapturedFrame> pending;
    std::thread worker;
    std::exception_ptr failure;
    int64_t committed = 0;
    bool closing = false;
    bool cancel = false;
    bool adaptiveRate = false;

    Impl(ID3D11Device* device, std::filesystem::path const& output, Options const& options, int width, int height,
        bool fragmented, bool compact) : clock(options.fps) {
        device->GetImmediateContext(context.put());
        auto multithread = context.as<ID3D11Multithread>();
        multithread->SetMultithreadProtected(TRUE);
        UINT token = 0;
        winrt::check_hresult(MFCreateDXGIDeviceManager(&token, manager.put()));
        winrt::check_hresult(manager->ResetDevice(device, token));

        winrt::com_ptr<IMFAttributes> attrs;
        winrt::check_hresult(MFCreateAttributes(attrs.put(), 6));
        winrt::check_hresult(attrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, manager.get()));
        winrt::check_hresult(attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE));
        auto requireMatchingHardware = canRequireMatchingHardware();
        if (requireMatchingHardware) winrt::check_hresult(attrs->SetUINT32(onlyHardware, TRUE));
        winrt::check_hresult(attrs->SetUINT32(MF_LOW_LATENCY, TRUE));
        input = videoType(MFVideoFormat_NV12, width, height, options.fps);
        auto outputType = videoType(MFVideoFormat_H264, width, height, options.fps);
        auto rate = autoVideoRate(height, options.fps, options.compression);
        auto bitrate = options.videoMbps ? options.videoMbps * 1'000'000 : compact ? rate.target : rate.reference;
        winrt::check_hresult(outputType->SetUINT32(MF_MT_AVG_BITRATE, bitrate));
        if (compact) {
            winrt::check_hresult(outputType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High));
        }
        if (fragmented) {
            timeline = std::make_shared<FrameTimeline>(options.fps);
            static const bool supported = LoadLibraryExW(L"mf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) != nullptr;
            if (!supported) throw std::runtime_error("Media Foundation fragmented MP4 is unavailable.");
            winrt::com_ptr<IMFByteStream> streamFile;
            check(MFCreateFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_FAIL_IF_EXIST, MF_FILEFLAGS_NONE,
                output.c_str(), streamFile.put()), "Open recording video");
            check(MFCreateFMPEG4MediaSink(streamFile.get(), outputType.get(), nullptr, file.sink.put()), "Create fragmented MP4");
            check(MFCreateSinkWriterFromMediaSink(file.sink.get(), attrs.get(), sink.put()), "Create streaming GPU writer");
        } else {
            check(MFCreateSinkWriterFromURL(output.c_str(), nullptr, attrs.get(), sink.put()), "Create MP4 writer");
            check(sink->AddStream(outputType.get(), &stream), "Configure video output");
        }
        winrt::com_ptr<IMFAttributes> encoding;
        if (compact || options.keyframeSeconds) winrt::check_hresult(MFCreateAttributes(encoding.put(), 5));
        if (compact) {
            winrt::check_hresult(encoding->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR));
            winrt::check_hresult(encoding->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, rate.target));
            winrt::check_hresult(encoding->SetUINT32(CODECAPI_AVEncCommonMaxBitRate, rate.peak));
            winrt::check_hresult(encoding->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, 0));
        }
        if (options.keyframeSeconds) {
            winrt::check_hresult(encoding->SetUINT32(CODECAPI_AVEncMPVGOPSize, options.keyframeSeconds * options.fps));
        }
        auto configured = sink->SetInputMediaType(stream, input.get(), encoding.get());
        if (FAILED(configured) && options.keyframeSeconds) {
            encoding->DeleteItem(CODECAPI_AVEncMPVGOPSize);
            configured = sink->SetInputMediaType(stream, input.get(), compact ? encoding.get() : nullptr);
        }
        check(configured, "Configure hardware encoder");
        auto transform = videoEncoderTransform(sink.get(), stream);
        if (!requireMatchingHardware && !hasDirectHardwareTransform(transform.get())) {
            throw std::runtime_error("The Media Foundation encoder did not report GPU surface support.");
        }
        check(sink->BeginWriting(), "Start hardware encoder");
        adaptiveRate = compact && lowLatencyVbrIsActive(transform.get());
        if (compact && !adaptiveRate) throw std::runtime_error("The hardware encoder did not confirm low-latency VBR.");

        winrt::check_hresult(MFCreateAttributes(surfaces.put(), 2));
        winrt::check_hresult(surfaces->SetUINT32(MF_SA_D3D11_USAGE, D3D11_USAGE_DEFAULT));
        winrt::check_hresult(surfaces->SetUINT32(MF_SA_D3D11_BINDFLAGS, D3D11_BIND_RENDER_TARGET));
        pool = makePool(6, 8);
        worker = std::thread(&Impl::run, this);
    }

    ~Impl() {
        if (!worker.joinable()) return;
        {
            std::lock_guard lock(mutex);
            cancel = true;
        }
        changed.notify_one();
        worker.join();
    }

    winrt::com_ptr<IMFVideoSampleAllocatorEx> makePool(DWORD initial, DWORD max) {
        winrt::com_ptr<IMFVideoSampleAllocatorEx> allocator;
        winrt::check_hresult(MFCreateVideoSampleAllocatorEx(__uuidof(IMFVideoSampleAllocatorEx), allocator.put_void()));
        winrt::check_hresult(allocator->SetDirectXManager(manager.get()));
        check(allocator->InitializeSampleAllocatorEx(initial, max, surfaces.get(), input.get()), "Allocate GPU surfaces");
        return allocator;
    }

    static Frame acquire(IMFVideoSampleAllocatorEx* allocator) {
        Frame frame;
        auto hr = allocator->AllocateSample(frame.sample.put());
        if (hr == MF_E_SAMPLEALLOCATOR_EMPTY) return {};
        check(hr, "Acquire GPU sample");
        winrt::com_ptr<IMFMediaBuffer> buffer;
        check(frame.sample->GetBufferByIndex(0, buffer.put()), "Open GPU sample buffer");
        DWORD length = 0;
        check(buffer->GetMaxLength(&length), "Read GPU buffer size");
        check(buffer->SetCurrentLength(length), "Set GPU buffer size");
        auto dxgi = buffer.as<IMFDXGIBuffer>();
        check(dxgi->GetResource(__uuidof(ID3D11Texture2D), frame.texture.put_void()), "Get GPU texture");
        check(dxgi->GetSubresourceIndex(&frame.subresource), "Get GPU texture subresource");
        return frame;
    }

    Frame repeat(Frame const& source) {
        // Distinct input samples keep surfaces compatible with encoders that retain them asynchronously.
        if (!repeatPool) repeatPool = makePool(2, 8);
        auto frame = acquire(repeatPool.get());
        auto deadline = GetTickCount64() + 2000;
        while (!frame.sample && GetTickCount64() < deadline) {
            Sleep(1);
            frame = acquire(repeatPool.get());
        }
        if (!frame.sample) throw std::runtime_error("GPU encoder stalled while repeating a frame.");
        context->CopySubresourceRegion(frame.texture.get(), frame.subresource, 0, 0, 0,
            source.texture.get(), source.subresource, nullptr);
        context->Flush();
        return frame;
    }

    void run() noexcept {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            struct Apartment { ~Apartment() { winrt::uninit_apartment(); } } apartment;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            Frame current;
            bool used = false;
            int64_t next = 0;
            auto writeUntil = [&](int64_t end) {
                while (current.sample && next < end) {
                    auto sample = used ? repeat(current).sample : current.sample;
                    auto now = clock.time(next);
                    auto following = clock.time(next + 1);
                    check(sample->SetSampleTime(now), "Set GPU sample time");
                    check(sample->SetSampleDuration(following - now), "Set GPU sample duration");
                    if (timeline) timeline->append(following);
                    check(sink->WriteSample(stream, sample.get()), "Write GPU sample");
                    if (!used) ++fresh;
                    used = true;
                    ++next;
                    count.store(next, std::memory_order_relaxed);
                }
            };

            for (;;) {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&] { return cancel || closing || !pending.empty() || (current.sample && committed > next); });
                if (cancel) return;
                if (!pending.empty()) {
                    auto frame = std::move(pending.front());
                    pending.pop_front();
                    lock.unlock();
                    writeUntil(frame.slot);
                    current = std::move(frame.frame);
                    used = false;
                    continue;
                }
                auto limit = committed;
                auto done = closing;
                lock.unlock();
                writeUntil(limit);
                if (done) break;
            }
            if (next) check(sink->Finalize(), "Finalize GPU video");
        } catch (...) {
            std::lock_guard lock(mutex);
            failure = std::current_exception();
        }
    }
};

bool GpuVideoWriter::available() {
    static bool const supported = [] {
        // Delay-loaded libraries are optional on Windows installations without Media Foundation.
        return LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)
            && LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }();
    return supported;
}

GpuVideoWriter::GpuVideoWriter(ID3D11Device* device, std::filesystem::path const& output, Options const& options,
    int width, int height, bool fragmented, bool compact) : impl_(std::make_unique<Impl>(device, output, options,
        width, height, fragmented, compact)) {}

GpuVideoWriter::~GpuVideoWriter() = default;

bool GpuVideoWriter::adaptiveRate() const { return impl_->adaptiveRate; }

GpuVideoWriter::Frame GpuVideoWriter::acquire() {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->failure) std::rethrow_exception(impl_->failure);
    }
    return Impl::acquire(impl_->pool.get());
}

void GpuVideoWriter::submit(Frame frame, int64_t time) {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->failure) std::rethrow_exception(impl_->failure);
        auto slot = impl_->clock.slot(time);
        if (!impl_->pending.empty() && impl_->pending.back().slot == slot) impl_->pending.back().frame = std::move(frame);
        else impl_->pending.push_back({std::move(frame), slot});
    }
    impl_->changed.notify_one();
}

void GpuVideoWriter::advance(int64_t elapsed) {
    auto committed = impl_->clock.committed(elapsed);
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->failure) std::rethrow_exception(impl_->failure);
        if (committed <= impl_->committed) return;
        impl_->committed = committed;
    }
    impl_->changed.notify_one();
}

void GpuVideoWriter::finish(int64_t end) {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->closing = true;
        impl_->committed = std::max<int64_t>(1, impl_->clock.count(end));
    }
    impl_->changed.notify_one();
    impl_->worker.join();
    if (impl_->failure) std::rethrow_exception(impl_->failure);
}

uint64_t GpuVideoWriter::frames() const { return impl_->count.load(std::memory_order_relaxed); }

uint64_t GpuVideoWriter::freshFrames() const { return impl_->fresh; }

std::shared_ptr<FrameTimeline const> GpuVideoWriter::timeline() const { return impl_->timeline; }

}
