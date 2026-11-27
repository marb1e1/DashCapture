#include "recorder.hpp"
#include "audio.hpp"
#include "frame_clock.hpp"
#include "frame_stream.hpp"
#include "gpu_writer.hpp"
#include "overlay_renderer.hpp"
#include "stream_feed.hpp"

#include <d3d11.h>
#include <d3d11_1.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cctype>
#include <cmath>
#include <cstring>
#include <deque>
#include <exception>
#include <format>
#include <mutex>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

namespace dash {

void CaptureSession::start(int64_t epoch) {
    std::lock_guard lock(markerMutex_);
    markers_.clear();
    epoch_.store(epoch);
}

void CaptureSession::stop() {
    std::lock_guard lock(markerMutex_);
    epoch_.store(0);
}

int64_t CaptureSession::elapsed(int64_t now) const {
    auto epoch = epoch_.load();
    return epoch ? std::max<int64_t>(0, now - epoch) : 0;
}

size_t CaptureSession::mark(int64_t now) {
    std::lock_guard lock(markerMutex_);
    auto time = elapsed(now);
    if (!time || markers_.size() >= 999 || (!markers_.empty() && time - markers_.back() < 2'500'000)) return 0;
    markers_.push_back(time);
    return markers_.size();
}

size_t CaptureSession::saveMarkers(std::filesystem::path const& path, int64_t duration) {
    auto timestamp = [](int64_t ms) {
        return std::format("{:02}:{:02}:{:02},{:03}", ms / 3'600'000, ms / 60'000 % 60, ms / 1000 % 60, ms % 1000);
    };
    std::lock_guard lock(markerMutex_);
    std::string text;
    size_t count = 0;
    for (size_t i = 0; i < markers_.size(); ++i) {
        auto start = markers_[i] / 10'000;
        auto next = i + 1 < markers_.size() ? markers_[i + 1] / 10'000 : duration / 10'000;
        auto end = std::min({start + 1'500, next, duration / 10'000});
        if (end <= start) break;
        text += std::format("{}\r\n{} --> {}\r\nMarker {}\r\n\r\n",
            count + 1, timestamp(start), timestamp(end), count + 1);
        ++count;
    }
    if (text.empty()) return 0;
    Handle file{CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (!file) throw std::runtime_error("Could not create the marker subtitle file.");
    DWORD written = 0;
    auto complete = WriteFile(file.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
    file.reset();
    if (!complete) {
        DeleteFileW(path.c_str());
        throw std::runtime_error("Could not save the marker subtitle file.");
    }
    return count;
}

namespace {

using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using TextureAccess = ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
namespace fs = std::filesystem;
using Args = std::vector<std::wstring>;

bool signaled(HANDLE event) {
    return WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
}

// Quote arguments for the Windows C runtime, including embedded quotes and trailing slashes.
std::wstring quote(std::wstring const& value) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (auto c : value) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L'"';
}

class Ffmpeg {
    Handle process_;
public:
    Handle input;

    Ffmpeg(fs::path const& exe, Args const& args, fs::path const& log = {}, bool pipe = false) {
        SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        Handle read;
        if (pipe) {
            HANDLE reader = nullptr;
            HANDLE writer = nullptr;
            if (!CreatePipe(&reader, &writer, &inherit, 4 * 1024 * 1024) &&
                !CreatePipe(&reader, &writer, &inherit, 256 * 1024)) {
                throw std::runtime_error("Could not open the encoder pipe.");
            }
            read.reset(reader);
            input.reset(writer);
            if (!SetHandleInformation(input.get(), HANDLE_FLAG_INHERIT, 0)) {
                throw std::runtime_error("Could not configure the encoder pipe.");
            }
        } else {
            read.reset(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                &inherit, OPEN_EXISTING, 0, nullptr));
        }
        Handle output{CreateFileW(log.empty() ? L"NUL" : log.c_str(),
            log.empty() ? GENERIC_WRITE : FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, log.empty() ? OPEN_EXISTING : OPEN_ALWAYS, 0, nullptr)};
        if (!read || !output) throw std::runtime_error("Could not open the encoder log.");

        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<std::byte> memory(bytes);
        auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
        if (!InitializeProcThreadAttributeList(attrs, 1, 0, &bytes)) {
            throw std::runtime_error("Could not configure the encoder process.");
        }
        std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>, decltype(&DeleteProcThreadAttributeList)>
            attributes(attrs, &DeleteProcThreadAttributeList);
        HANDLE shared[] = {read.get(), output.get()};
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                shared, sizeof(shared), nullptr, nullptr)) {
            throw std::runtime_error("Could not pass handles to the encoder process.");
        }

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = read.get();
        startup.StartupInfo.hStdOutput = output.get();
        startup.StartupInfo.hStdError = output.get();
        startup.lpAttributeList = attrs;
        PROCESS_INFORMATION process{};
        auto command = quote(exe.native()) + L" -hide_banner -loglevel error -nostdin -n";
        for (auto const& arg : args) command += L" " + quote(arg);
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT,
                nullptr, exe.parent_path().c_str(), &startup.StartupInfo, &process)) {
            throw std::runtime_error("Could not run the installed FFmpeg.");
        }
        process_.reset(process.hProcess);
        CloseHandle(process.hThread);
    }

    ~Ffmpeg() { terminate(); }
    void terminate() const {
        if (process_ && !signaled(process_.get())) TerminateProcess(process_.get(), 1);
    }
    bool done() const { return signaled(process_.get()); }
    bool wait(DWORD milliseconds) const {
        if (WaitForSingleObject(process_.get(), milliseconds) != WAIT_OBJECT_0) return false;
        DWORD status = 1;
        return GetExitCodeProcess(process_.get(), &status) && status == 0;
    }
};

struct EncoderChoice {
    std::wstring implementation;
    std::string label;
    int height;
    int fps;
    Encoder backend;
    std::optional<UINT> adapterIndex = {};
    bool adaptiveRate = false;
    std::string adapterTrace;
};

enum class AdapterRole { Other, Unknown, Game };

struct Adapter {
    winrt::com_ptr<IDXGIAdapter1> device;
    uint32_t vendor;
    std::string name;
    bool display;
    UINT index;
    LUID luid;
    AdapterRole role = AdapterRole::Unknown;
    UINT deviceId = 0;
};

bool sameLuid(LUID a, LUID b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; }

struct CaptureGpu {
    std::string name = "unknown adapter";
    AdapterRole role = AdapterRole::Unknown;
    INT requested = -2;
    INT applied = 0;
    HRESULT setResult = E_FAIL;
    HRESULT readResult = E_FAIL;

    std::string status() const {
        auto relation = role == AdapterRole::Other ? "separate from game" :
            role == AdapterRole::Game ? "shared with game" : "game adapter relationship unknown";
        auto priority = SUCCEEDED(readResult) ? std::to_string(applied) :
            std::format("unavailable (0x{:08x})", static_cast<uint32_t>(readResult));
        auto failure = FAILED(setResult) ? std::format(", set failed (0x{:08x})", static_cast<uint32_t>(setResult)) : "";
        return std::format("Capture GPU: {} ({}), DXGI thread priority requested {}, read back {}{}",
            name, relation, requested, priority, failure);
    }
};

CaptureGpu setCaptureGpuPriority(IDXGIDevice* device, std::span<Adapter const> adapters) {
    CaptureGpu gpu;
    winrt::com_ptr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(device->GetAdapter(adapter.put())) && SUCCEEDED(adapter->GetDesc(&desc))) {
        gpu.name = winrt::to_string(winrt::hstring(desc.Description));
        auto found = std::ranges::find_if(adapters, [&](auto const& a) { return sameLuid(a.luid, desc.AdapterLuid); });
        if (found != adapters.end()) gpu.role = found->role;
    }
    // Lower the capture context's priority when it competes with game rendering.
    gpu.requested = gpu.role == AdapterRole::Other ? -1 : -2;
    gpu.setResult = device->SetGPUThreadPriority(gpu.requested);
    gpu.readResult = device->GetGPUThreadPriority(&gpu.applied);
    return gpu;
}

std::string normalizedGpuName(std::string_view name) {
    std::string clean;
    clean.reserve(name.size());
    for (unsigned char c : name) if (std::isalnum(c)) clean.push_back(static_cast<char>(std::tolower(c)));
    return clean;
}

void rankCaptureAdapters(Options const& options, std::vector<Adapter>& adapters) {
    auto game = adapters.end();
    std::string_view evidence;
    if (options.gameGpuLuid) {
        game = std::ranges::find_if(adapters, [&](auto const& a) { return sameLuid(a.luid, *options.gameGpuLuid); });
        if (game != adapters.end()) evidence = "OpenGL adapter LUID";
    }
    if (!options.gameGpuLuid) {
        auto renderer = normalizedGpuName(options.gameGpuRenderer);
        size_t best = 0;
        for (auto it = adapters.begin(); it != adapters.end(); ++it) {
            if (options.gameGpuVendor && options.gameGpuVendor != it->vendor) continue;
            auto name = normalizedGpuName(it->name);
            if (name.empty() || !renderer.contains(name)) continue;
            if (name.size() > best) {
                best = name.size();
                game = it;
            } else if (name.size() == best) game = adapters.end();
        }
        if (game != adapters.end()) evidence = "OpenGL renderer name";
    }
    if (game == adapters.end() && !options.gameGpuLuid && options.gameGpuVendor) {
        auto matches = [&](Adapter const& a) { return a.vendor == options.gameGpuVendor; };
        if (std::ranges::count_if(adapters, matches) == 1) {
            game = std::ranges::find_if(adapters, matches);
            evidence = "only adapter from the OpenGL vendor";
        }
    }
    for (auto it = adapters.begin(); it != adapters.end(); ++it) {
        it->role = AdapterRole::Unknown;
        if (game != adapters.end()) it->role = it == game ? AdapterRole::Game : AdapterRole::Other;
        else if (options.gameGpuLuid || (options.gameGpuVendor && it->vendor != options.gameGpuVendor)) it->role = AdapterRole::Other;
    }
    if (options.onGpuInfo) {
        auto renderer = options.gameGpuRenderer.empty() ? "unavailable" : options.gameGpuRenderer;
        auto status = game != adapters.end()
            ? std::format("Game GPU: {} ({}; renderer: {})", game->name, evidence, renderer)
            : options.gameGpuLuid ? std::format("Game GPU LUID unavailable in DXGI (OpenGL renderer: {})", renderer)
                                  : std::format("Game GPU not uniquely matched (OpenGL renderer: {})", renderer);
        options.onGpuInfo(std::move(status));
    }
    std::stable_sort(adapters.begin(), adapters.end(), [](auto const& a, auto const& b) {
        if (a.role != b.role) return a.role < b.role;
        // Use monitor attachment only as a tie-breaker when the renderer is unknown.
        return a.role == AdapterRole::Unknown && !a.display && b.display;
    });
}

std::vector<Adapter> captureAdapters(Options const& options) {
    std::vector<Adapter> adapters;
    winrt::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void()))) return adapters;
    auto monitor = MonitorFromWindow(options.window, MONITOR_DEFAULTTONEAREST);
    for (UINT index = 0; ; ++index) {
        winrt::com_ptr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(index, adapter.put()))) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        bool display = false;
        for (UINT outputIndex = 0; ; ++outputIndex) {
            winrt::com_ptr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(outputIndex, output.put()))) break;
            DXGI_OUTPUT_DESC outputDesc{};
            if (SUCCEEDED(output->GetDesc(&outputDesc)) && outputDesc.Monitor == monitor) {
                display = true;
                break;
            }
        }
        adapters.push_back({std::move(adapter), desc.VendorId, winrt::to_string(winrt::hstring(desc.Description)),
            display, index, desc.AdapterLuid, AdapterRole::Unknown, desc.DeviceId});
    }
    rankCaptureAdapters(options, adapters);
    return adapters;
}

uint32_t encoderVendor(Encoder encoder) {
    switch (encoder) {
        case Encoder::Nvidia: return 0x10de;
        case Encoder::Intel: return 0x8086;
        case Encoder::AMD: return 0x1002;
        default: return 0;
    }
}

std::string codecLabel(Codec codec) {
    if (codec == Codec::AV1) return "AV1";
    if (codec == Codec::HEVC) return "HEVC";
    return "H.264";
}

struct VideoSize { int width, height; };

VideoSize fitVideo(int width, int height, int limit) {
    auto outHeight = std::min(height, limit) & ~1;
    auto outWidth = static_cast<int>(static_cast<int64_t>(width) * outHeight / height) & ~1;
    auto maxWidth = limit * 16 / 9 & ~1;
    if (outWidth > maxWidth) {
        outHeight = static_cast<int>(static_cast<int64_t>(height) * maxWidth / width) & ~1;
        outWidth = maxWidth;
    }
    return {std::max(2, outWidth), std::max(2, outHeight)};
}

Args encoderDeviceArgs(EncoderChoice const& choice) {
    if (!choice.adapterIndex) return {};
    Args args{L"-init_hw_device", std::format(L"d3d11va=dash_dxgi:{}", *choice.adapterIndex)};
    if (choice.backend == Encoder::Intel) {
        args.insert(args.end(), {L"-init_hw_device", L"qsv=dash_qsv@dash_dxgi", L"-filter_hw_device", L"dash_qsv"});
    } else {
        args.insert(args.end(), {L"-filter_hw_device", L"dash_dxgi"});
    }
    return args;
}

Args encoderArgs(EncoderChoice const& choice, int requestedBitrate, int actualHeight,
    Compression compression = Compression::Balanced) {
    Args args{L"-c:v", choice.implementation,
        L"-pix_fmt", choice.backend == Encoder::CPU ? L"yuv420p" : L"nv12"};
    if (!choice.adaptiveRate || requestedBitrate) {
        auto mbps = requestedBitrate ? requestedBitrate : automaticVideoMbps(actualHeight, choice.fps);
        args.insert(args.end(), {L"-b:v", std::to_wstring(mbps) + L"M"});
    } else {
        auto rate = autoVideoRate(actualHeight, choice.fps, compression);
        // NVENC's target-quality VBR uses its peak, rather than an average, as the size limit.
        auto nvencPeak = compression == Compression::Smaller ? 80 : compression == Compression::Detail ? 110 : 93;
        auto peak = choice.backend == Encoder::Nvidia ? rate.reference / 100 * nvencPeak : rate.peak;
        auto target = rate.reference / 100 * (compression == Compression::Smaller ? 80 : compression == Compression::Detail ? 105 : 92);
        auto qualityOffset = compression == Compression::Smaller ? 3 : compression == Compression::Detail ? -2 : 0;
        args.insert(args.end(), {L"-maxrate", std::to_wstring(peak), L"-bufsize", std::to_wstring(peak)});
        switch (choice.backend) {
            case Encoder::Nvidia:
                args.insert(args.end(), {L"-rc", L"vbr", L"-cq", std::to_wstring(19 + qualityOffset), L"-b:v", L"0"});
                break;
            case Encoder::Intel:
                args.insert(args.end(), {L"-global_quality", std::to_wstring(18 + qualityOffset), L"-b:v", std::to_wstring(target)});
                break;
            case Encoder::AMD:
                args.insert(args.end(), {L"-rc", L"qvbr", L"-qvbr_quality_level", std::to_wstring(19 + qualityOffset), L"-b:v", std::to_wstring(target)});
                break;
            case Encoder::CPU:
                args.insert(args.end(), {L"-crf", std::to_wstring(18 + qualityOffset)});
                break;
            default: break;
        }
    }
    if (choice.backend == Encoder::CPU) {
        args.insert(args.end(), {L"-preset", L"ultrafast", L"-threads", L"2", L"-bf", L"0"});
    } else if (choice.backend == Encoder::Nvidia) {
        args.insert(args.end(), {L"-preset", L"p2", L"-tune", L"ll", L"-rc-lookahead", L"0", L"-bf", L"0"});
    } else {
        args.insert(args.end(), {L"-bf", L"0"});
    }
    return args;
}

EncoderChoice makeEncoderChoice(Options const& options, Encoder backend, Adapter const* adapter = nullptr) {
    std::wstring prefix = options.codec == Codec::AV1 ? L"av1" : options.codec == Codec::HEVC ? L"hevc" : L"h264";
    auto smallCpu = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) <= 4;
    std::array choices{
        EncoderChoice{prefix + L"_nvenc", "NVIDIA NVENC", options.height, options.fps, Encoder::Nvidia},
        EncoderChoice{prefix + L"_qsv", "Intel Quick Sync", options.height, options.fps, Encoder::Intel},
        EncoderChoice{prefix + L"_amf", "AMD AMF", options.height, options.fps, Encoder::AMD},
        EncoderChoice{L"libx264", "CPU", std::min(options.height, smallCpu ? 540 : 720),
            std::min(options.fps, smallCpu ? 24 : 30), Encoder::CPU}
    };
    auto choice = *std::ranges::find(choices, backend, &EncoderChoice::backend);
    if (adapter) {
        choice.label += " (" + adapter->name + ")";
        choice.adapterIndex = adapter->index;
        choice.adapterTrace = std::format("Using device {:04x}:{:04x} (", adapter->vendor, adapter->deviceId);
    }
    choice.adaptiveRate = !options.videoMbps;
    return choice;
}

std::optional<EncoderChoice> probeEncoder(Options const& options, HANDLE stop, fs::path const& log, EncoderChoice choice) {
    RECT client{};
    auto size = VideoSize{choice.height * 16 / 9 & ~1, choice.height};
    if (GetClientRect(options.window, &client) && client.right > 1 && client.bottom > 1) {
        size = fitVideo(client.right, client.bottom, choice.height);
    }
    auto source = std::format(L"color=c=black:s={}x{}:r={}", size.width, size.height, choice.fps);
    // Test the driver with this frame size, device and rate control, including VFR timestamps.
    auto works = [&] {
        if (signaled(stop)) return false;
        Args args;
        std::error_code error;
        auto logOffset = fs::file_size(log, error);
        if (choice.adapterIndex) args.insert(args.end(), {L"-loglevel", L"verbose", L"-nostats"});
        auto device = encoderDeviceArgs(choice);
        args.insert(args.end(), device.begin(), device.end());
        args.insert(args.end(), {L"-f", L"lavfi", L"-i", source, L"-frames:v", L"2", L"-an",
            L"-fps_mode", L"cfr", L"-enc_time_base", std::format(L"1:{}", choice.fps)});
        auto settings = encoderArgs(choice, options.videoMbps, size.height, options.compression);
        args.insert(args.end(), settings.begin(), settings.end());
        args.insert(args.end(), {L"-g", std::to_wstring(choice.fps * (options.keyframeSeconds ? options.keyframeSeconds : 2)),
            L"-f", L"null", L"-"});
        Ffmpeg probe(options.ffmpeg, args, log);
        for (int i = 0; i < 50 && !probe.done(); ++i) {
            if (WaitForSingleObject(stop, 100) == WAIT_OBJECT_0) return false;
        }
        if (!probe.wait(0)) return false;
        if (!choice.adapterIndex) return true;

        // An invalid DXGI index can silently open the default GPU. Confirm the adapter FFmpeg opened.
        std::ifstream trace(log, std::ios::binary);
        if (!error) trace.seekg(static_cast<std::streamoff>(logOffset));
        for (std::string line; std::getline(trace, line);) {
            if (line.contains("[D3D11VA @") && line.contains(choice.adapterTrace)) return true;
        }
        return false;
    };
    if (works()) return choice;
    if (choice.adaptiveRate) {
        choice.adaptiveRate = false;
        if (works()) return choice;
    }
    return {};
}

constexpr std::array hardwareEncoders{Encoder::Nvidia, Encoder::Intel, Encoder::AMD};

std::optional<EncoderChoice> probePinnedEncoder(Options const& options, HANDLE stop, fs::path const& log,
    std::span<Adapter const> adapters) {
    for (auto const& adapter : adapters) {
        if (signaled(stop)) break;
        auto backend = std::ranges::find_if(hardwareEncoders, [&](auto encoder) {
            return adapter.vendor == encoderVendor(encoder);
        });
        if (backend == hardwareEncoders.end() || (options.encoder != Encoder::Auto && options.encoder != *backend)) continue;
        if (auto choice = probeEncoder(options, stop, log, makeEncoderChoice(options, *backend, &adapter))) return choice;
    }
    return {};
}

EncoderChoice chooseEncoder(Options const& options, HANDLE stop, fs::path const& log,
    std::vector<Adapter> const& adapters, size_t alreadyProbed = 0) {
    if (signaled(stop)) return {};
    if (options.encoder == Encoder::CPU && options.codec != Codec::H264) {
        throw std::runtime_error("CPU encoding supports H.264. Choose a hardware encoder for HEVC or AV1.");
    }
    if (auto choice = probePinnedEncoder(options, stop, log, std::span(adapters).subspan(alreadyProbed))) return *choice;

    // An older FFmpeg build or driver may require its own device initialization.
    auto tryDefault = [&](Encoder backend) {
        return probeEncoder(options, stop, log, makeEncoderChoice(options, backend));
    };
    if (options.encoder != Encoder::Auto) {
        if (auto choice = tryDefault(options.encoder)) return *choice;
    } else {
        auto remaining = hardwareEncoders;
        for (auto const& adapter : adapters) {
            auto backend = std::ranges::find_if(remaining, [&](auto encoder) {
                return adapter.vendor == encoderVendor(encoder);
            });
            if (backend == remaining.end()) continue;
            if (auto choice = tryDefault(*backend)) return *choice;
            *backend = Encoder::Auto;
        }
        if (adapters.empty()) {
            for (auto backend : remaining) if (auto choice = tryDefault(backend)) return *choice;
        }
        if (options.codec == Codec::H264) {
            if (auto choice = tryDefault(Encoder::CPU)) return *choice;
        }
    }
    if (signaled(stop)) return {};
    throw std::runtime_error(codecLabel(options.codec) + " could not start with this encoder. Try Auto or H.264.");
}

class VideoWriter {
    struct Frame {
        std::vector<char> pixels;
        int64_t time = 0;
    };

    Ffmpeg ff_;
    std::vector<Frame> frames_;
    std::deque<size_t> ready_;
    std::vector<uint8_t> available_;
    std::atomic<size_t> freeFrames_{0};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::thread thread_;
    bool ending_ = false;
    int64_t committed_ = 0;
    FrameClock clock_;
    int heartbeatFrames_;
    std::vector<char> header_, packet_, cluster_;

    void send(std::vector<char> const& bytes) {
        DWORD size = static_cast<DWORD>(bytes.size());
        DWORD written = 0;
        if (!WriteFile(ff_.input.get(), bytes.data(), size, &written, nullptr) || written != size) {
            throw std::runtime_error("FFmpeg stopped accepting video frames.");
        }
    }

    void write(Frame const& frame, int64_t slot) {
        startedWrite.store(clock100ns());
        FrameStream::packet(packet_, cluster_, (clock_.time(slot) + 500) / 1000, frame.pixels.size());
        send(packet_);
        send(frame.pixels);
        startedWrite.store(0);
    }

    void run() noexcept {
        try {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            startedWrite.store(clock100ns());
            send(header_);
            startedWrite.store(0);
            int64_t latest = -1;
            size_t previous = frames_.size();
            for (;;) {
                std::unique_lock lock(mutex_);
                changed_.wait(lock, [&] {
                    return ending_ || !ready_.empty() || (latest >= 0 && committed_ - 1 - latest >= heartbeatFrames_);
                });
                if (ready_.empty()) {
                    auto tail = committed_ - 1;
                    auto end = ending_;
                    lock.unlock();
                    // Sparse heartbeat packets let FFmpeg fill silent intervals as they occur.
                    if (previous < frames_.size() && tail > latest) {
                        write(frames_[previous], tail);
                        latest = tail;
                    }
                    if (end) break;
                    continue;
                }
                auto index = ready_.front();
                ready_.pop_front();
                lock.unlock();

                auto const& current = frames_[index];
                latest = previous == frames_.size() ? 0 : std::max(latest + 1, clock_.slot(current.time));
                write(current, latest);
                ++writtenFrames;
                if (previous < frames_.size()) {
                    std::lock_guard reuse(mutex_);
                    available_[previous] = true;
                    ++freeFrames_;
                }
                previous = index;
            }
        } catch (...) {
            failed.store(true);
        }
        ff_.input.reset();
    }

public:
    std::atomic_bool failed{false};
    std::atomic<int64_t> startedWrite{0};
    int64_t writtenFrames = 0;
    uint64_t rejected = 0;

    VideoWriter(Options const& options, EncoderChoice const& choice, fs::path const& file,
        fs::path const& log, int width, int height, bool nv12)
        : ff_(options.ffmpeg, [&] {
            auto [outW, outH] = fitVideo(width, height, choice.height);
            auto args = encoderDeviceArgs(choice);
            args.insert(args.end(), {L"-filter_threads", L"1", L"-f", L"matroska", L"-i", L"pipe:0", L"-an",
                L"-fps_mode", L"cfr", L"-enc_time_base", std::format(L"1:{}", choice.fps)});
            std::wstring filter;
            if (outW != width || outH != height) {
                filter = std::format(L"scale={}:{}:flags=fast_bilinear,setsar=1,", outW, outH);
            }
            filter += std::format(L"fps=fps={}:start_time=0:round=near", choice.fps);
            args.insert(args.end(), {L"-vf", std::move(filter)});
            if (nv12) {
                args.insert(args.end(), {L"-colorspace", L"bt709", L"-color_range", L"tv"});
            }
            auto settings = encoderArgs(choice, options.videoMbps, outH, options.compression);
            args.insert(args.end(), settings.begin(), settings.end());
            args.insert(args.end(), {L"-movflags", L"+frag_keyframe+empty_moov+default_base_moof",
                L"-g", std::to_wstring(choice.fps * (options.keyframeSeconds ? options.keyframeSeconds : 2)),
                L"-video_track_timescale", std::to_wstring(videoTimescale),
                L"-flush_packets", L"1", L"-f", L"mp4", file.native()});
            return args;
        }(), log, true), clock_(choice.fps), heartbeatFrames_(std::max(2, choice.fps / 8)),
          header_(FrameStream::header(width, height, choice.fps, nv12)) {
        auto pixels = static_cast<size_t>(width) * height;
        auto bytes = nv12 ? pixels * 3 / 2 : pixels * 4;
        auto count = std::clamp<size_t>((72 * 1024 * 1024) / bytes, 2, 8);
        frames_.resize(count);
        available_.assign(count, true);
        freeFrames_ = count;
        for (auto& frame : frames_) frame.pixels.resize(bytes);
        packet_.reserve(32);
        cluster_.reserve(32);
        thread_ = std::thread(&VideoWriter::run, this);
    }

    ~VideoWriter() {
        if (!thread_.joinable()) return;
        ff_.terminate();
        {
            std::lock_guard lock(mutex_);
            ending_ = true;
        }
        changed_.notify_one();
        thread_.join();
    }

    bool canAccept(size_t pending) const { return freeFrames_.load() > pending; }

    void submit(int64_t time, D3D11_MAPPED_SUBRESOURCE const& map, size_t row, int height) {
        size_t index;
        {
            std::lock_guard lock(mutex_);
            auto free = std::find(available_.begin(), available_.end(), uint8_t{1});
            if (free == available_.end()) {
                ++rejected;
                return;
            }
            index = static_cast<size_t>(free - available_.begin());
            *free = false;
            --freeFrames_;
        }
        auto& frame = frames_[index];
        frame.time = time;
        auto src = static_cast<char const*>(map.pData);
        if (map.RowPitch == row) {
            std::memcpy(frame.pixels.data(), src, row * height);
        } else {
            for (int y = 0; y < height; ++y) {
                std::memcpy(frame.pixels.data() + y * row, src + static_cast<size_t>(y) * map.RowPitch, row);
            }
        }
        {
            std::lock_guard lock(mutex_);
            ready_.push_back(index);
        }
        changed_.notify_one();
    }

    void finish(int64_t end) {
        {
            std::lock_guard lock(mutex_);
            ending_ = true;
            committed_ = std::max<int64_t>(1, clock_.count(end));
        }
        changed_.notify_one();
        if (WaitForSingleObject(thread_.native_handle(), 12000) != WAIT_OBJECT_0) {
            ff_.terminate();
        }
        thread_.join();
        if (failed || !ff_.wait(12000)) throw std::runtime_error("FFmpeg could not finish the video.");
    }

    void advance(int64_t elapsed) {
        auto committed = clock_.committed(elapsed);
        {
            std::lock_guard lock(mutex_);
            if (committed <= committed_) return;
            committed_ = committed;
        }
        changed_.notify_one();
    }
};

class VideoConverter {
    winrt::com_ptr<ID3D11VideoContext1> context_;
    winrt::com_ptr<ID3D11VideoProcessor> processor_;
    winrt::com_ptr<ID3D11VideoProcessorInputView> inputView_;
    winrt::com_ptr<ID3D11VideoProcessorOutputView> outputView_;
    winrt::com_ptr<ID3D11Texture2D> input_;
    winrt::com_ptr<ID3D11Texture2D> output_;
    winrt::com_ptr<ID3D11RenderTargetView> overlayTarget_;

public:
    VideoConverter(ID3D11Device* device, ID3D11DeviceContext* context, int inW, int inH, int outW, int outH, int fps,
        bool overlays) {
        winrt::com_ptr<ID3D11VideoDevice> video;
        winrt::check_hresult(device->QueryInterface(video.put()));
        winrt::check_hresult(context->QueryInterface(context_.put()));
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = content.OutputFrameRate = {static_cast<UINT>(fps), 1};
        content.InputWidth = inW;
        content.InputHeight = inH;
        content.OutputWidth = outW;
        content.OutputHeight = outH;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        winrt::com_ptr<ID3D11VideoProcessorEnumerator> caps;
        winrt::check_hresult(video->CreateVideoProcessorEnumerator(&content, caps.put()));
        auto conversion = caps.as<ID3D11VideoProcessorEnumerator1>();
        BOOL supported = FALSE;
        winrt::check_hresult(conversion->CheckVideoProcessorFormatConversion(
            DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
            DXGI_FORMAT_NV12, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, &supported));
        if (!supported) throw std::runtime_error("NV12 conversion unavailable.");
        winrt::check_hresult(video->CreateVideoProcessor(caps.get(), 0, processor_.put()));

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = inW;
        desc.Height = inH;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        if (overlays) desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, input_.put()));
        if (overlays) winrt::check_hresult(device->CreateRenderTargetView(input_.get(), nullptr, overlayTarget_.put()));
        desc.Width = outW;
        desc.Height = outH;
        desc.Format = DXGI_FORMAT_NV12;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, output_.put()));
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inDesc{};
        inDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outDesc{};
        outDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        winrt::check_hresult(video->CreateVideoProcessorInputView(input_.get(), caps.get(), &inDesc, inputView_.put()));
        winrt::check_hresult(video->CreateVideoProcessorOutputView(output_.get(), caps.get(), &outDesc, outputView_.put()));

        RECT source{0, 0, inW, inH};
        RECT target{0, 0, outW, outH};
        context_->VideoProcessorSetStreamSourceRect(processor_.get(), 0, TRUE, &source);
        context_->VideoProcessorSetStreamDestRect(processor_.get(), 0, TRUE, &target);
        context_->VideoProcessorSetOutputTargetRect(processor_.get(), TRUE, &target);
        context_->VideoProcessorSetStreamAutoProcessingMode(processor_.get(), 0, FALSE);
        context_->VideoProcessorSetStreamColorSpace1(processor_.get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        context_->VideoProcessorSetOutputColorSpace1(processor_.get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
    }

    void copy(ID3D11DeviceContext* context, ID3D11Texture2D* source, D3D11_BOX const& region,
        ID3D11Texture2D* dst, OverlayRenderer* overlays, UINT subresource = 0) {
        context->CopySubresourceRegion(input_.get(), 0, 0, 0, 0, source, 0, &region);
        if (overlays) overlays->draw(overlayTarget_.get());
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = inputView_.get();
        winrt::check_hresult(context_->VideoProcessorBlt(processor_.get(), outputView_.get(), 0, 1, &stream));
        context->CopySubresourceRegion(dst, subresource, 0, 0, 0, output_.get(), 0, nullptr);
    }
};

int64_t captureInterval(HWND window, int fps) {
    MONITORINFOEXW monitor{};
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    auto interval = 9'000'000LL / (fps * 2);
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) &&
        EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
        mode.dmDisplayFrequency >= static_cast<DWORD>(fps)) {
        // Prefer the smallest whole number of display refreshes that still feeds the target FPS.
        // Leave half a refresh of slack for compositor timing variation.
        auto refreshes = mode.dmDisplayFrequency / fps;
        interval = std::max(interval, 5'000'000LL * (2 * refreshes - 1) / mode.dmDisplayFrequency);
    }
    return interval;
}

class BgraDownscale {
    winrt::com_ptr<ID3D11Texture2D> levels_;
    winrt::com_ptr<ID3D11ShaderResourceView> view_;
    UINT mip_;
public:
    int width;
    int height;

    BgraDownscale(ID3D11Device* device, int sourceWidth, int sourceHeight, UINT mip)
        : mip_(mip), width((sourceWidth >> mip) & ~1), height((sourceHeight >> mip) & ~1) {
        D3D11_TEXTURE2D_DESC texture{};
        texture.Width = sourceWidth;
        texture.Height = sourceHeight;
        texture.MipLevels = mip + 1;
        texture.ArraySize = texture.SampleDesc.Count = 1;
        texture.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        texture.Usage = D3D11_USAGE_DEFAULT;
        texture.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        texture.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        winrt::check_hresult(device->CreateTexture2D(&texture, nullptr, levels_.put()));
        winrt::check_hresult(device->CreateShaderResourceView(levels_.get(), nullptr, view_.put()));
    }

    void copy(ID3D11DeviceContext* context, ID3D11Texture2D* source, D3D11_BOX const& region, ID3D11Texture2D* dst) {
        context->CopySubresourceRegion(levels_.get(), 0, 0, 0, 0, source, 0, &region);
        context->GenerateMips(view_.get());
        D3D11_BOX area{0, 0, 0, static_cast<UINT>(width), static_cast<UINT>(height), 1};
        context->CopySubresourceRegion(dst, 0, 0, 0, 0, levels_.get(), mip_, &area);
    }
};

class WindowCapture {
    struct Staging {
        winrt::com_ptr<ID3D11Texture2D> texture;
        int64_t time = -1;
    };
    std::shared_ptr<Handle> signal_ = std::make_shared<Handle>(makeEvent());
    winrt::com_ptr<ID3D11Device> device_;
    winrt::com_ptr<ID3D11DeviceContext> context_;
    std::unique_ptr<VideoConverter> converter_;
    std::unique_ptr<BgraDownscale> downscale_;
    std::unique_ptr<OverlayRenderer> overlays_;
    winrt::com_ptr<ID3D11Texture2D> bgraCanvas_;
    winrt::com_ptr<ID3D11RenderTargetView> bgraTarget_;
    OverlayInputs const* overlayInputs_;
    std::atomic_bool const* levelActive_;
    Direct3D11CaptureFramePool pool_{nullptr};
    GraphicsCaptureSession session_{nullptr};
    Direct3D11CaptureFramePool::FrameArrived_revoker arrival_;
    std::array<Staging, 5> staging_;
    std::deque<size_t> pending_;
    winrt::Windows::Graphics::SizeInt32 size_{};
    D3D11_BOX region_{};
    int64_t lastSlot_ = -1;
    int clientWidth_ = 0;
    int clientHeight_ = 0;
    HWND window_;
    bool includeCursor_;
    int maxHeight_;
    CaptureGpu gpu_;

    void paceCapture(int fps) {
        try {
            session_.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{captureInterval(window_, fps)});
        } catch (winrt::hresult_error const&) {
            // Older capture APIs leave pacing to the compositor.
        }
    }

    void prepareBgraReadback() {
        auto [outW, outH] = fitVideo(clientWidth_, clientHeight_, maxHeight_);
        UINT mip = 0;
        while ((clientWidth_ >> (mip + 1)) >= outW &&
               (clientHeight_ >> (mip + 1)) >= outH) ++mip;
        UINT support = 0;
        if (!mip || FAILED(device_->CheckFormatSupport(DXGI_FORMAT_B8G8R8A8_UNORM, &support)) ||
            !(support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN)) return;
        try {
            downscale_ = std::make_unique<BgraDownscale>(device_.get(), clientWidth_, clientHeight_, mip);
            width = downscale_->width;
            height = downscale_->height;
        } catch (winrt::hresult_error const&) {
            // The readback path can still send full-size BGRA to FFmpeg.
        }
    }

    std::optional<POINT> cursorPosition() const {
        if (!includeCursor_ || (levelActive_ && levelActive_->load(std::memory_order_relaxed))) return {};
        POINT point{};
        if (!GetPhysicalCursorPos(&point)) return {};
        auto hovered = WindowFromPhysicalPoint(point);
        if (!hovered || GetAncestor(hovered, GA_ROOT) != window_) return {};
        RECT bounds{};
        if (FAILED(DwmGetWindowAttribute(window_, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)))) return {};
        point.x -= bounds.left + static_cast<LONG>(region_.left);
        point.y -= bounds.top + static_cast<LONG>(region_.top);
        if (point.x < 0 || point.x >= clientWidth_ || point.y < 0 || point.y >= clientHeight_) return {};
        return point;
    }

    OverlayRenderer* prepareOverlays() {
        if (!overlays_) return nullptr;
        auto now = overlayInputs_ ? GetTickCount64() : 0;
        auto camera = overlayInputs_ ? overlayInputs_->camera(now) : nullptr;
        auto bpm = overlayInputs_ ? overlayInputs_->bpm(now) : 0;
        return overlays_->prepare(std::move(camera), bpm, cursorPosition()) ? overlays_.get() : nullptr;
    }

    void copyBgra(ID3D11Texture2D* source, ID3D11Texture2D* destination) {
        auto region = region_;
        if (auto overlays = prepareOverlays()) {
            if (!bgraCanvas_) {
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width = clientWidth_;
                desc.Height = clientHeight_;
                desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                desc.BindFlags = D3D11_BIND_RENDER_TARGET;
                desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
                winrt::check_hresult(device_->CreateTexture2D(&desc, nullptr, bgraCanvas_.put()));
                winrt::check_hresult(device_->CreateRenderTargetView(bgraCanvas_.get(), nullptr, bgraTarget_.put()));
            }
            context_->CopySubresourceRegion(bgraCanvas_.get(), 0, 0, 0, 0, source, 0, &region);
            overlays->draw(bgraTarget_.get());
            source = bgraCanvas_.get();
            region = {0, 0, 0, static_cast<UINT>(clientWidth_), static_cast<UINT>(clientHeight_), 1};
        }
        if (downscale_) downscale_->copy(context_.get(), source, region, destination);
        else context_->CopySubresourceRegion(destination, 0, 0, 0, 0, source, 0, &region);
    }

public:
    int width;
    int height;
    uint64_t dropped = 0;
    uint64_t coalesced = 0;
    bool nv12() const { return converter_ != nullptr; }
    ID3D11Device* device() const { return device_.get(); }

    std::string const& adapterName() const { return gpu_.name; }
    std::string gpuStatus() const { return gpu_.status(); }

    WindowCapture(HWND window, EncoderChoice const& choice, bool cursor, IDXGIAdapter* adapter = nullptr,
        OverlayInputs const* inputs = nullptr, OverlayOptions const& tiles = {}, std::atomic_bool const* inLevel = nullptr,
        std::span<Adapter const> adapters = {})
        : overlayInputs_(inputs), levelActive_(inLevel), window_(window), includeCursor_(cursor), maxHeight_(choice.height) {
        if (!GraphicsCaptureSession::IsSupported()) throw std::runtime_error("Window capture is unavailable.");
        auto createDevice = [&](IDXGIAdapter* preferred, D3D_DRIVER_TYPE type) {
            device_ = nullptr;
            context_ = nullptr;
            return D3D11CreateDevice(preferred, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr, 0, D3D11_SDK_VERSION, device_.put(), nullptr, context_.put());
        };
        auto hr = createDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE);
        if (FAILED(hr) && !adapter) hr = createDevice(nullptr, D3D_DRIVER_TYPE_WARP);
        winrt::check_hresult(hr);
        auto dxgiDevice = device_.as<IDXGIDevice>();
        gpu_ = setCaptureGpuPriority(dxgiDevice.get(), adapters);
        winrt::com_ptr<IInspectable> wrapped;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.get(), wrapped.put()));
        auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        GraphicsCaptureItem item{nullptr};
        winrt::check_hresult(interop->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(item)));
        size_ = item.Size();

        RECT client{}, bounds{};
        POINT origin{0, 0};
        if (!GetClientRect(window, &client) || !ClientToScreen(window, &origin) ||
            FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)))) {
            throw std::runtime_error("Could not locate the Geometry Dash window.");
        }
        auto left = std::clamp(origin.x - bounds.left, 0L, static_cast<LONG>(size_.Width));
        auto top = std::clamp(origin.y - bounds.top, 0L, static_cast<LONG>(size_.Height));
        // The captured item and client rectangle can differ on some DPI configurations.
        // Use the capture's pixel dimensions when the client rectangle cannot be matched.
        auto right = std::min<LONG>(left + client.right, size_.Width);
        auto bottom = std::min<LONG>(top + client.bottom, size_.Height);
        if (right - left < size_.Width * 3 / 4 || bottom - top < size_.Height * 3 / 4) {
            left = top = 0;
            right = size_.Width;
            bottom = size_.Height;
        }
        width = (right - left) & ~1;
        height = (bottom - top) & ~1;
        if (width < 2 || height < 2 || width > 7680 || height > 4320) {
            throw std::runtime_error("Unsupported window size. Restore the game window and retry.");
        }
        region_ = {static_cast<UINT>(left), static_cast<UINT>(top), 0,
            static_cast<UINT>(left + width), static_cast<UINT>(top + height), 1};
        auto [outW, outH] = fitVideo(width, height, choice.height);
        clientWidth_ = width;
        clientHeight_ = height;
        if (cursor || tiles.camera.enabled || tiles.heartRate.enabled) {
            try {
                overlays_ = std::make_unique<OverlayRenderer>(device_.get(), context_.get(), width, height, tiles, cursor);
            } catch (winrt::hresult_error const&) {
                if (tiles.onWarning) tiles.onWarning("Video overlays are unavailable on this graphics device.");
            }
        }
        try {
            converter_ = std::make_unique<VideoConverter>(device_.get(), context_.get(),
                width, height, outW, outH, choice.fps, overlays_ != nullptr);
            width = outW;
            height = outH;
        } catch (winrt::hresult_error const&) {
            // Some graphics drivers do not implement the video processor.
        } catch (std::runtime_error const&) {}
        pool_ = Direct3D11CaptureFramePool::CreateFreeThreaded(wrapped.as<IDirect3DDevice>(),
            DirectXPixelFormat::B8G8R8A8UIntNormalized, 4, size_);
        arrival_ = pool_.FrameArrived(winrt::auto_revoke, [signal = signal_](auto const&, auto const&) {
            SetEvent(signal->get());
        });
        session_ = pool_.CreateCaptureSession(item);
        // The recorder composites the pointer when allowed, so a queued window frame
        // cannot carry a system cursor into a level.
        session_.IsCursorCaptureEnabled(false);
        paceCapture(choice.fps);
    }

    void enableReadback() {
        if (!converter_) prepareBgraReadback();
        auto createStaging = [&] {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.Format = nv12() ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
            auto pixels = static_cast<size_t>(width) * height;
            auto bytes = nv12() ? pixels * 3 / 2 : pixels * 4;
            auto count = std::clamp<size_t>((48 * 1024 * 1024) / bytes, 2, staging_.size());
            for (size_t i = 0; i < staging_.size(); ++i) {
                staging_[i].texture = nullptr;
                if (i < count) {
                    winrt::check_hresult(device_->CreateTexture2D(&desc, nullptr, staging_[i].texture.put()));
                }
            }
        };
        try {
            createStaging();
        } catch (winrt::hresult_error const&) {
            if (!converter_) throw;
            converter_.reset();
            width = clientWidth_;
            height = clientHeight_;
            prepareBgraReadback();
            createStaging();
        }
    }

    ~WindowCapture() {
        arrival_.revoke();
        try {
            if (session_) session_.Close();
            if (pool_) pool_.Close();
        } catch (...) {}
    }

    HANDLE event() const { return signal_->get(); }
    bool hasPending() const { return !pending_.empty(); }
    void start() { session_.StartCapture(); }

    void collect(VideoWriter& writer) {
        while (!pending_.empty()) {
            auto& staging = staging_[pending_.front()];
            D3D11_MAPPED_SUBRESOURCE mapped{};
            auto hr = context_->Map(staging.texture.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
            winrt::check_hresult(hr);
            try {
                auto rowBytes = nv12() ? static_cast<size_t>(width) : static_cast<size_t>(width) * 4;
                writer.submit(staging.time, mapped, rowBytes, nv12() ? height * 3 / 2 : height);
            } catch (...) {
                context_->Unmap(staging.texture.get(), 0);
                throw;
            }
            context_->Unmap(staging.texture.get(), 0);
            staging.time = -1;
            pending_.pop_front();
        }
    }

    bool capture(int64_t epoch, int fps, GpuVideoWriter* direct, VideoWriter* readback) {
        struct Candidate {
            Direct3D11CaptureFrame frame{nullptr};
            int64_t time = 0;
            int64_t slot = -1;
        };
        std::array<Candidate, 4> candidates;
        size_t count = 0;
        FrameClock clock(fps);
        for (int i = 0; i < 4; ++i) {
            auto frame = pool_.TryGetNextFrame();
            if (!frame) break;
            auto dims = frame.ContentSize();
            if (dims.Width != size_.Width || dims.Height != size_.Height) return false;
            auto time = frame.SystemRelativeTime().count() - epoch;
            if (time < 0) continue;
            auto slot = clock.slot(time);
            if (slot <= lastSlot_) {
                ++coalesced;
                continue;
            }
            if (count && slot <= candidates[count - 1].slot) {
                if (slot == candidates[count - 1].slot) candidates[count - 1] = {std::move(frame), time, slot};
                ++coalesced;
            } else {
                candidates[count++] = {std::move(frame), time, slot};
            }
        }
        if (!count) return true;
        lastSlot_ = candidates[count - 1].slot;
        // Catch up with recent content after a compositor burst without copying obsolete textures.
        auto first = count > 2 ? count - 2 : 0;
        coalesced += first;
        if (readback && count - first > 1 &&
            (!readback->canAccept(pending_.size() + 1) || std::ranges::count_if(staging_, [](auto const& item) {
                return item.texture && item.time < 0;
            }) < 2)) {
            ++first;
            ++dropped;
        }
        for (size_t i = 0; i < first; ++i) candidates[i].frame = nullptr;
        bool copied = false;
        std::array<GpuVideoWriter::Frame, 2> directFrames;
        if (direct) {
            // Lease surfaces newest first, then submit in capture order.
            for (size_t i = count; i > first; --i) {
                auto& target = directFrames[i - first - 1];
                target = direct->acquire();
                if (!target.sample) ++dropped;
            }
        }
        for (size_t i = first; i < count; ++i) {
            auto const& [frame, time, slot] = candidates[i];
            if (direct && !directFrames[i - first].sample) continue;
            if (readback && !readback->canAccept(pending_.size())) {
                ++dropped;
                continue;
            }
            winrt::com_ptr<ID3D11Texture2D> source;
            winrt::check_hresult(frame.Surface().as<TextureAccess>()->GetInterface(__uuidof(ID3D11Texture2D), source.put_void()));
            if (direct) {
                auto& target = directFrames[i - first];
                converter_->copy(context_.get(), source.get(), region_, target.texture.get(), prepareOverlays(), target.subresource);
            } else {
                auto staging = std::find_if(staging_.begin(), staging_.end(), [](auto const& item) {
                    return item.texture && item.time < 0;
                });
                if (staging == staging_.end()) {
                    ++dropped;
                    continue;
                }
                if (converter_) converter_->copy(context_.get(), source.get(), region_, staging->texture.get(), prepareOverlays());
                else copyBgra(source.get(), staging->texture.get());
                staging->time = time;
                pending_.push_back(static_cast<size_t>(staging - staging_.begin()));
            }
            copied = true;
        }
        if (copied) context_->Flush();
        if (direct) {
            for (size_t i = first; i < count; ++i) {
                auto& frame = directFrames[i - first];
                if (frame.sample) direct->submit(std::move(frame), candidates[i].time);
            }
        }
        return true;
    }
};

class AudioPump {
    Handle configured_ = makeEvent(true);
    Handle start_ = makeEvent(true);
    Handle stop_ = makeEvent(true);
    Handle done_ = makeEvent(true);
    std::atomic<int64_t> epoch_{0};
    std::atomic<int64_t> end_{0};
    std::exception_ptr error_;
    std::thread thread_;

public:
    AudioPump(fs::path game, fs::path mic, bool captureMic, std::string device)
        : thread_([this, game = std::move(game), mic = std::move(mic), captureMic, device = std::move(device)] {
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
                struct Apartment { ~Apartment() { winrt::uninit_apartment(); } } apartment;
                AudioTrack gameAudio(game, false);
                std::unique_ptr<AudioTrack> microphone;
                if (captureMic) microphone = std::make_unique<AudioTrack>(mic, true, device);
                SetEvent(configured_.get());
                HANDLE begin[] = {stop_.get(), start_.get()};
                if (WaitForMultipleObjects(2, begin, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
                    gameAudio.start();
                    if (microphone) microphone->start();
                    auto epoch = epoch_.load();
                    HANDLE events[] = {stop_.get(), gameAudio.event(), microphone ? microphone->event() : nullptr};
                    do {
                        gameAudio.drain(epoch);
                        gameAudio.padSilence(epoch);
                        if (microphone) microphone->drain(epoch);
                        if (microphone) microphone->padSilence(epoch);
                    } while (WaitForMultipleObjects(microphone ? 3 : 2, events, FALSE, 30) != WAIT_OBJECT_0);
                    auto end = end_.load(std::memory_order_relaxed);
                    gameAudio.drain(epoch, end);
                    gameAudio.padTo(end);
                    if (microphone) {
                        microphone->drain(epoch, end);
                        microphone->padTo(end);
                    }
                    gameAudio.finish();
                    if (microphone) microphone->finish();
                }
            } catch (...) {
                error_ = std::current_exception();
            }
            SetEvent(done_.get());
            SetEvent(configured_.get());
        }) {}

    ~AudioPump() {
        SetEvent(stop_.get());
        if (thread_.joinable()) thread_.join();
    }

    HANDLE done() const { return done_.get(); }

    void waitUntilConfigured() {
        if (WaitForSingleObject(configured_.get(), 10000) != WAIT_OBJECT_0) {
            throw std::runtime_error("Audio setup timed out.");
        }
        if (signaled(done_.get())) finish();
    }

    void start(int64_t epoch) {
        epoch_ = epoch;
        SetEvent(start_.get());
    }

    void requestStop(int64_t end = 0) {
        if (end > 0) end_.store(end, std::memory_order_relaxed);
        SetEvent(stop_.get());
    }

    void finish() {
        requestStop();
        if (thread_.joinable()) thread_.join();
        if (error_) std::rethrow_exception(error_);
    }
};

fs::path reserveRecordingFolder(fs::path const& output, SYSTEMTIME const& startedAt) {
    auto timestamp = std::format(L"{:04}-{:02}-{:02}_{:02}-{:02}-{:02}",
        startedAt.wYear, startedAt.wMonth, startedAt.wDay,
        startedAt.wHour, startedAt.wMinute, startedAt.wSecond);
    for (uint64_t sequence = 1;; ++sequence) {
        auto name = sequence == 1 ? timestamp : std::format(L"{}_{:02}", timestamp, sequence);
        auto scratch = output / (name + L".recording");
        // Reserve the name before checking exports. Another recorder can finish
        // writing its MP4 and release its reservation while we try this name.
        if (!CreateDirectoryW(scratch.c_str(), nullptr)) {
            auto error = GetLastError();
            if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) continue;
            throw fs::filesystem_error("Could not reserve recording name", scratch,
                std::error_code(static_cast<int>(error), std::system_category()));
        }
        try {
            if (!fs::exists(output / (name + L".mp4")) && !fs::exists(output / (name + L"-mixed.mp4"))
                && !fs::exists(output / (name + L".srt"))) {
                return scratch;
            }
        } catch (...) {
            std::error_code error;
            fs::remove(scratch, error);
            throw;
        }
        fs::remove(scratch);
    }
}

void publishRecording(fs::path const& source, fs::path const& target) {
    if (!MoveFileW(source.c_str(), target.c_str())) {
        auto error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
        throw fs::filesystem_error("Could not save recording", source, target, error);
    }
}

struct Mp4Output {
    fs::path file;
    bool mixed;
};

uint64_t mp4IndexBytes(uint64_t frames, double seconds, int audioTracks) {
    // Bound the sample sizes, timing, keyframes and 64-bit chunk offsets.
    // AAC supports up to 96 kHz and groups 1024 samples per packet.
    constexpr uint64_t minReserve = 64 * 1024;
    constexpr uint64_t maxReserve = 128 * 1024 * 1024;
    auto bytes = minReserve + frames * 56.0 + seconds * 100 * audioTracks * 28;
    // For unusually long recordings, let FFmpeg write a normal trailing index.
    if (bytes > maxReserve) return 0;
    constexpr uint64_t block = 4096;
    return (static_cast<uint64_t>(std::ceil(bytes)) + block - 1) & ~(block - 1);
}

std::wstring microphoneGain(Options const& options) {
    auto volume = std::clamp(options.microphoneVolume, 0, 200);
    if (volume == 100) return {};
    return std::format(L"volume={:.2f}:precision=float,aformat=sample_fmts=s32,", volume / 100.0);
}

void appendMixFilter(Args& args, std::span<Mp4Output const> outputs, std::wstring const& micGain, bool pad) {
    if (!std::ranges::any_of(outputs, &Mp4Output::mixed)) return;
    std::wstring layout = L"aformat=channel_layouts=stereo";
    if (pad) layout += L",apad";
    args.insert(args.end(), {L"-filter_complex",
        L"[1:a]" + layout + L"[game];"
        L"[2:a]" + micGain + layout + L"[mic];"
        L"[game][mic]amix=inputs=2:normalize=1[mix]"});
}

void appendMp4Output(Args& args, Options const& options, Mp4Output const& output,
    std::optional<double> duration, std::wstring const& micGain, uint64_t index) {
    args.insert(args.end(), {L"-map", L"0:v:0"});
    if (output.mixed) {
        args.insert(args.end(), {L"-map", L"[mix]"});
    } else {
        args.insert(args.end(), {L"-map", L"1:a:0",
            L"-metadata:s:a:0", L"handler_name=Geometry Dash", L"-disposition:a:0", L"default"});
        if (duration) args.insert(args.end(), {L"-filter:a:0", L"apad"});
        if (options.microphone) {
            args.insert(args.end(), {L"-map", L"2:a:0",
                L"-metadata:s:a:1", L"handler_name=Microphone", L"-disposition:a:1", L"0"});
            if (duration) args.insert(args.end(), {L"-filter:a:1", micGain + L"apad"});
            else if (!micGain.empty()) args.insert(args.end(), {L"-filter:a:1", micGain.substr(0, micGain.size() - 1)});
        }
    }
    if (options.codec == Codec::HEVC) args.insert(args.end(), {L"-tag:v", L"hvc1"});
    if (duration) args.insert(args.end(), {L"-t", std::format(L"{:.6f}", *duration)});
    args.insert(args.end(), {L"-c:v", L"copy", L"-c:a", L"aac",
        L"-b:a", std::to_wstring(options.audioKbps) + L"k", L"-video_track_timescale", std::to_wstring(videoTimescale)});
    if (index) args.insert(args.end(), {L"-moov_size", std::to_wstring(index)});
    args.insert(args.end(), {L"-f", L"mp4", output.file.native()});
}

class LiveMp4 {
    Handle finished_ = makeEvent(true);
    Handle cancel_ = makeEvent(true);
    std::vector<std::unique_ptr<GrowingFileFeed>> feeds_;
    std::unique_ptr<Ffmpeg> mux_;
    std::string failure_;

    void halt() {
        SetEvent(cancel_.get());
        if (mux_ && !mux_->done()) {
            mux_->terminate();
            mux_->wait(2000);
        }
    }

public:
    LiveMp4(Options const& options, fs::path const& video, fs::path const& game, fs::path const& mic,
        std::span<Mp4Output const> outputs, fs::path const& log, FrameTimeline const* timeline = nullptr) {
        try {
            Args args{L"-max_error_rate", L"0", L"-abort_on", L"empty_output+empty_output_stream",
                L"-filter_threads", L"1", L"-filter_complex_threads", L"1"};
            auto add = [&](fs::path const& input, bool video) {
                auto feed = std::make_unique<GrowingFileFeed>(input, video, finished_.get(), cancel_.get(),
                    video ? timeline : nullptr);
                args.insert(args.end(), {L"-analyzeduration", L"100000",
                    L"-probesize", video ? L"65536" : L"8192", L"-f", video ? L"mov" : L"wav", L"-seekable", L"0"});
                if (!video) args.insert(args.end(), {L"-ignore_length", L"1"});
                args.insert(args.end(), {L"-i", feed->name()});
                feeds_.push_back(std::move(feed));
            };
            add(video, true);
            add(game, false);
            if (options.microphone) add(mic, false);
            auto gain = microphoneGain(options);
            appendMixFilter(args, outputs, gain, false);
            for (auto const& output : outputs) appendMp4Output(args, options, output, std::nullopt, gain, 0);
            mux_ = std::make_unique<Ffmpeg>(options.ffmpeg, args, log);
            for (auto& feed : feeds_) feed->start();
        } catch (...) {
            halt();
            throw;
        }
    }

    ~LiveMp4() { halt(); }

    bool finish() {
        SetEvent(finished_.get());
        if (!mux_->wait(8000)) {
            failure_ = mux_->done() ? "FFmpeg live MP4 muxer failed." : "FFmpeg live MP4 muxer timed out.";
            return false;
        }
        constexpr std::array streams{"Video", "Game audio", "Microphone"};
        for (size_t i = 0; i < feeds_.size(); ++i) {
            if (!feeds_[i]->complete()) {
                failure_ = std::string(streams[i]) + " stopped before reaching EOF.";
                return false;
            }
        }
        return true;
    }

    std::string const& failure() const { return failure_; }
};

bool tryExportMp4(Options const& options, fs::path const& input, fs::path const& game, fs::path const& mic,
    std::span<Mp4Output const> outputs, fs::path const& log, double duration, uint64_t frames) {
    Args base{L"-i", input.native(), L"-i", game.native()};
    if (options.microphone) base.insert(base.end(), {L"-i", mic.native()});
    auto micGain = microphoneGain(options);
    appendMixFilter(base, outputs, micGain, true);
    auto timeout = static_cast<DWORD>(std::clamp(duration * 600 + 15000, 30000.0, 1800000.0));
    auto run = [&](bool reserveIndex) {
        auto args = base;
        for (auto const& output : outputs) {
            auto index = reserveIndex ? mp4IndexBytes(frames, duration, output.mixed || !options.microphone ? 1 : 2) : 0;
            appendMp4Output(args, options, output, duration, micGain, index);
        }
        Ffmpeg mux(options.ffmpeg, args, log);
        if (mux.wait(timeout)) return true;
        if (!mux.done()) {
            mux.terminate();
            throw std::runtime_error("MP4 export timed out.");
        }
        return false;
    };
    std::error_code error;
    auto logStart = fs::file_size(log, error);
    if (run(true)) return true;
    std::ifstream errors(log, std::ios::binary);
    if (errors && !error) errors.seekg(static_cast<std::streamoff>(logStart));
    std::string line;
    while (std::getline(errors, line)) {
        if (line.contains("reserved_moov_size is too small")) {
            errors.close();
            for (auto const& output : outputs) fs::remove(output.file);
            return run(false);
        }
    }
    return false;
}

void exportMp4(Options const& options, fs::path const& input, fs::path const& game, fs::path const& mic,
    fs::path const& file, fs::path const& log, double duration, bool mix, uint64_t frames = 0) {
    if (!frames) frames = static_cast<uint64_t>(std::ceil(duration * options.fps));
    std::array outputs{Mp4Output{file, mix}};
    if (!tryExportMp4(options, input, game, mic, outputs, log, duration, frames)) {
        throw std::runtime_error(mix ? "Mixed copy export failed." : "MP4 export failed.");
    }
}

}

Report record(Options const& options, HANDLE stop, std::function<void(std::string)> onStart) {
    SYSTEMTIME startedAt{};
    GetLocalTime(&startedAt);
    Report result;
    uint64_t stoppedAt = 0;
    auto run = [&] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        struct Apartment { ~Apartment() { winrt::uninit_apartment(); } } apartment;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        fs::create_directories(options.output);
        auto scratch = reserveRecordingFolder(options.output, startedAt);
        result.recovery = scratch;
        auto name = scratch.stem().native();
        auto log = scratch / L"ffmpeg.log";
        auto raw = scratch / L"video.mp4";
        auto game = scratch / L"game.wav";
        auto mic = scratch / L"mic.wav";
        auto partial = scratch / L"export.mp4";
        auto mixPartial = scratch / L"mixed.mp4";
        auto wantsMix = options.microphone && options.mixCopy;
        std::array outputs{Mp4Output{partial, false}, Mp4Output{mixPartial, true}};
        auto activeOutputs = std::span<Mp4Output const>(outputs).first(wantsMix ? 2 : 1);
        std::shared_ptr<FrameTimeline const> videoTimeline;
        int64_t recordingDuration = 0;
        auto logLive = [&](std::string_view reason) {
            result.liveFailure = reason;
            std::ofstream details(log, std::ios::app);
            details << "Live MP4: " << reason << '\n';
        };
        std::unique_ptr<OverlayInputs> overlayInputs;
        if (options.overlays.camera.enabled || options.overlays.heartRate.enabled) {
            overlayInputs = std::make_unique<OverlayInputs>(options.overlays);
        }
        auto runSession = [&](WindowCapture& capture, EncoderChoice const& choice,
                                GpuVideoWriter* direct, VideoWriter* video, bool streamVideo) {
            AudioPump audio(game, mic, options.microphone, options.microphoneDevice);
            audio.waitUntilConfigured();
            videoTimeline = direct ? direct->timeline() : nullptr;
            std::unique_ptr<LiveMp4> live;
            if (streamVideo) {
                try {
                    live = std::make_unique<LiveMp4>(options, raw, game, mic, activeOutputs, log, videoTimeline.get());
                } catch (std::exception const& error) {
                    logLive(error.what());
                }
            }
            auto epoch = clock100ns();
            auto limit = static_cast<int64_t>(options.limitSeconds) * 10'000'000;
            audio.start(epoch);
            capture.start();
            if (options.session) options.session->start(epoch);
            if (options.onGpuInfo) {
                options.onGpuInfo(capture.gpuStatus());
                auto selection = direct ? "capture device / Media Foundation" :
                    choice.backend == Encoder::CPU ? "software" :
                    choice.adapterIndex ? "explicit DXGI device" : "driver default GPU";
                auto rate = options.videoMbps ? std::format("{} Mbps", options.videoMbps) :
                    choice.adaptiveRate ? "adaptive bitrate" : "compatibility bitrate";
                options.onGpuInfo(std::format("Encoder: {} ({}), rate control: {}", choice.label, selection, rate));
            }
            onStart(std::format("{} / {} / up to {}p {} FPS", codecLabel(options.codec), choice.label, choice.height, choice.fps));

            FrameClock clock(choice.fps);
            HANDLE events[] = {stop, capture.event(), audio.done()};
            while (!signaled(stop)) {
                if (limit && clock100ns() - epoch >= limit) {
                    result.limitReached = true;
                    break;
                }
                if (!IsWindow(options.window) || IsIconic(options.window)) {
                    result.message = "Recording stopped because the window was closed or minimized.";
                    break;
                }
                if (signaled(audio.done())) audio.finish();
                if (video) capture.collect(*video);
                if (!capture.capture(epoch, choice.fps, direct, video)) {
                    result.message = "Recording stopped because the window size changed.";
                    break;
                }
                auto elapsed = clock100ns() - epoch;
                if (direct) direct->advance(elapsed);
                if (video) {
                    video->advance(elapsed);
                    auto writing = video->startedWrite.load();
                    if (video->failed || (writing && clock100ns() - writing > 50'000'000)) {
                        throw std::runtime_error("The video encoder stalled. Try 720p30.");
                    }
                }
                auto wait = capture.hasPending() ? 2 : std::min(30, 1000 / choice.fps);
                WaitForMultipleObjects(3, events, FALSE, wait);
            }
            auto end = std::max<int64_t>(clock.time(1), clock100ns() - epoch);
            if (limit) end = std::min(end, limit);
            auto outputFrames = clock.count(end);
            end = clock.time(outputFrames);
            recordingDuration = end;
            if (options.session) options.session->stop();
            if (options.onSaving) options.onSaving();
            stoppedAt = GetTickCount64();
            audio.requestStop(end);
            result.droppedFrames = capture.dropped;
            result.coalescedFrames = capture.coalesced;
            result.outputFps = choice.fps;
            auto [width, height] = fitVideo(capture.width, capture.height, choice.height);
            result.outputWidth = width;
            result.outputHeight = height;
            result.encoderName = choice.label;
            if (direct) {
                direct->finish(end);
                result.capturedFrames = direct->freshFrames();
                result.encodedFrames = direct->frames();
            } else {
                capture.collect(*video);
                video->finish(end);
                result.capturedFrames = video->writtenFrames;
                result.encodedFrames = result.capturedFrames ? outputFrames : 0;
                result.droppedFrames += video->rejected;
            }
            audio.finish();
            result.seconds = end / 10'000'000.0;
            if (overlayInputs && result.capturedFrames) overlayInputs->requestStop();
            if (live && result.capturedFrames) {
                result.liveMuxed = live->finish();
                if (!result.liveMuxed) logLive(live->failure());
                live.reset();
            }
        };

        auto adapters = captureAdapters(options);
        auto attempt = [&](IDXGIAdapter* adapter) {
            EncoderChoice choice{L"", "Direct GPU", options.height, options.fps, Encoder::Auto};
            std::unique_ptr<GpuVideoWriter> direct;
            try {
                WindowCapture capture(options.window, choice, options.captureCursor, adapter,
                    overlayInputs.get(), options.overlays, options.levelActive, adapters);
                if (!capture.nv12()) return false;
                auto openWriter = [&](bool fragmented) {
                    if (!options.videoMbps) {
                        try {
                            return std::make_unique<GpuVideoWriter>(capture.device(), raw, options,
                                capture.width, capture.height, fragmented, true);
                        } catch (winrt::hresult_error const&) {
                            fs::remove(raw);
                        } catch (std::runtime_error const&) {
                            fs::remove(raw);
                        }
                    }
                    return std::make_unique<GpuVideoWriter>(capture.device(), raw, options,
                        capture.width, capture.height, fragmented);
                };
                bool streamVideo = true;
                try {
                    direct = openWriter(true);
                } catch (std::runtime_error const& error) {
                    logLive(error.what());
                    streamVideo = false;
                } catch (winrt::hresult_error const& error) {
                    logLive(winrt::to_string(error.message()));
                    streamVideo = false;
                }
                if (!direct) {
                    fs::remove(raw);
                    direct = openWriter(false);
                }
                choice.label += " (" + capture.adapterName() + ")";
                choice.adaptiveRate = direct->adaptiveRate();
                runSession(capture, choice, direct.get(), nullptr, streamVideo);
                return true;
            } catch (winrt::hresult_error const& error) {
                if (direct && direct->frames()) throw;
                std::ofstream details(log, std::ios::app);
                details << "Direct GPU unavailable: " << winrt::to_string(error.message()) << '\n';
            } catch (std::runtime_error const& error) {
                if (direct && direct->frames()) throw;
                std::ofstream details(log, std::ios::app);
                details << "Direct GPU unavailable: " << error.what() << '\n';
            }
            direct.reset();
            fs::remove(raw);
            fs::remove(partial);
            fs::remove(mixPartial);
            return false;
        };

        auto recorded = false;
        std::optional<EncoderChoice> selected;
        size_t checkedAdapters = 0;
        if (options.encoder == Encoder::Auto && options.codec == Codec::H264 && GpuVideoWriter::available()) {
            auto devices = std::span<Adapter const>(adapters);
            auto separate = std::ranges::find_if(devices, [](auto const& a) { return a.role != AdapterRole::Other; });
            checkedAdapters = static_cast<size_t>(separate - devices.begin());
            auto tryDirect = [&](std::span<Adapter const> candidates) {
                for (auto const& candidate : candidates) {
                    if (signaled(stop)) break;
                    if (attempt(candidate.device.get())) return true;
                }
                return false;
            };
            recorded = tryDirect(devices.first(checkedAdapters));
            if (!recorded) {
                selected = probePinnedEncoder(options, stop, log, devices.first(checkedAdapters));
                if (!selected) recorded = tryDirect(devices.subspan(checkedAdapters));
            }
            if (adapters.empty() && !signaled(stop)) recorded = attempt(nullptr);
        }
        if (!recorded) {
            auto choice = selected ? std::move(*selected) : chooseEncoder(options, stop, log, adapters, checkedAdapters);
            if (choice.implementation.empty()) {
                for (auto const& path : {raw, game, mic, log}) fs::remove(path);
                fs::remove(scratch);
                result.recovery.clear();
                return;
            }
            auto prepareReadback = [&](IDXGIAdapter* adapter) {
                auto capture = std::make_unique<WindowCapture>(options.window, choice, options.captureCursor, adapter,
                    overlayInputs.get(), options.overlays, options.levelActive, adapters);
                capture->enableReadback();
                return capture;
            };
            std::unique_ptr<WindowCapture> capture;
            std::exception_ptr captureFailure;
            auto tryReadback = [&](IDXGIAdapter* device) {
                try {
                    capture = prepareReadback(device);
                } catch (winrt::hresult_error const&) {
                    captureFailure = std::current_exception();
                } catch (std::runtime_error const&) {
                    captureFailure = std::current_exception();
                }
            };
            auto preferred = choice.adapterIndex ? std::ranges::find(adapters, *choice.adapterIndex, &Adapter::index)
                                                 : adapters.end();
            if (preferred != adapters.end()) tryReadback(preferred->device.get());
            if (!capture) tryReadback(nullptr);
            for (auto adapter = adapters.begin(); !capture && adapter != adapters.end(); ++adapter) {
                if (adapter != preferred) tryReadback(adapter->device.get());
            }
            if (!capture) std::rethrow_exception(captureFailure);
            VideoWriter video(options, choice, raw, log, capture->width, capture->height, capture->nv12());
            runSession(*capture, choice, nullptr, &video, true);
        }
        if (overlayInputs) overlayInputs->requestStop();
        if (!result.capturedFrames) throw std::runtime_error("No video frames were captured. Keep the game window open.");
        bool outputsReady = result.liveMuxed;
        if (!outputsReady) {
            for (auto const& output : activeOutputs) fs::remove(output.file);
            if (videoTimeline) {
                try {
                    GrowingFileFeed::restoreVideoTiming(raw, *videoTimeline);
                } catch (std::exception const& error) {
                    logLive(error.what());
                    if (result.message.empty()) result.message = "Recovered with the GPU encoder's timing.";
                }
            }
            if (wantsMix) {
                outputsReady = tryExportMp4(options, raw, game, mic, activeOutputs, log, result.seconds, result.encodedFrames);
                if (!outputsReady) for (auto const& output : activeOutputs) fs::remove(output.file);
            }
        }
        if (!outputsReady) exportMp4(options, raw, game, mic, partial, log, result.seconds, false, result.encodedFrames);
        auto target = options.output / (name + L".mp4");
        publishRecording(partial, target);
        result.file = target;
        std::error_code sizeError;
        if (auto bytes = fs::file_size(target, sizeError); !sizeError) result.bytes = bytes;
        if (options.session) {
            try {
                auto markerFile = target;
                markerFile.replace_extension(L".srt");
                result.markers = options.session->saveMarkers(markerFile, recordingDuration);
            } catch (std::exception const& error) {
                result.markerError = error.what();
            }
        }
        if (wantsMix) {
            if (!outputsReady) exportMp4(options, raw, game, mic, mixPartial, log, result.seconds, true, result.encodedFrames);
            publishRecording(mixPartial, options.output / (name + L"-mixed.mp4"));
        }
        for (auto const& path : {raw, game, mic, log, partial, mixPartial}) fs::remove(path);
        fs::remove(scratch);
        result.recovery.clear();
    };

    try {
        run();
    } catch (winrt::hresult_error const& error) {
        result.message = winrt::to_string(error.message());
    } catch (std::exception const& error) {
        result.message = error.what();
    }
    if (options.session) options.session->stop();
    if (stoppedAt) result.saveMilliseconds = GetTickCount64() - stoppedAt;
    return result;
}

}
