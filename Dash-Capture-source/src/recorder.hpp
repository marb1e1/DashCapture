#pragma once

#include "platform.hpp"
#include "overlay.hpp"
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace dash {

enum class Codec { H264, HEVC, AV1 };
enum class Encoder { Auto, Nvidia, Intel, AMD, CPU };
enum class Compression { Balanced, Smaller, Detail };

inline int automaticVideoMbps(int height, int fps) {
    int rate = 3;
    if (height >= 2160) rate = 48;
    else if (height >= 1440) rate = 28;
    else if (height >= 1080) rate = 16;
    else if (height >= 900) rate = 12;
    else if (height >= 720) rate = 8;
    else if (height >= 540) rate = 5;
    else if (height >= 480) rate = 4;
    return fps > 60 ? rate * fps / 60 : rate;
}

struct AutoVideoRate {
    int reference;
    int target;
    int peak;
};

inline AutoVideoRate autoVideoRate(int height, int fps, Compression compression = Compression::Balanced) {
    auto reference = automaticVideoMbps(height, fps) * 1'000'000;
    auto targetPercent = compression == Compression::Smaller ? 70 : compression == Compression::Detail ? 100 : 85;
    auto peakPercent = compression == Compression::Smaller ? 90 : compression == Compression::Detail ? 125 : 105;
    return {reference, reference / 100 * targetPercent, reference / 100 * peakPercent};
}

class CaptureSession {
    std::atomic_int64_t epoch_{0};
    std::mutex markerMutex_;
    std::vector<int64_t> markers_;

public:
    void start(int64_t epoch);
    void stop();
    int64_t elapsed(int64_t now) const;
    size_t mark(int64_t now);
    size_t saveMarkers(std::filesystem::path const& path, int64_t duration);
};

struct Options {
    HWND window = nullptr;
    std::filesystem::path ffmpeg;
    std::filesystem::path output;
    int height = 1080;
    int fps = 60;
    bool microphone = true;
    bool mixCopy = false;
    Codec codec = Codec::H264;
    Encoder encoder = Encoder::Auto;
    int videoMbps = 0; // 0 selects automatic rate control.
    int audioKbps = 160;
    bool captureCursor = true;
    uint32_t gameGpuVendor = 0;
    std::string gameGpuRenderer;
    std::string microphoneDevice;
    int microphoneVolume = 100;
    OverlayOptions overlays;
    std::atomic_bool const* levelActive = nullptr;
    std::optional<LUID> gameGpuLuid;
    std::function<void(std::string)> onGpuInfo;
    Compression compression = Compression::Balanced;
    int keyframeSeconds = 0;
    int limitSeconds = 0;
    std::shared_ptr<CaptureSession> session;
    std::function<void()> onSaving;
};

struct Report {
    std::filesystem::path file;
    std::filesystem::path recovery;
    std::string message;
    uint64_t capturedFrames = 0;
    uint64_t droppedFrames = 0;
    double seconds = 0;
    uint64_t coalescedFrames = 0;
    uint64_t encodedFrames = 0;
    int outputFps = 0;
    int outputWidth = 0;
    int outputHeight = 0;
    std::string encoderName;
    uint64_t saveMilliseconds = 0;
    bool liveMuxed = false;
    std::string liveFailure;
    bool limitReached = false;
    uint64_t bytes = 0;
    size_t markers = 0;
    std::string markerError;
};

// The caller owns stop for the duration of this call. onStart runs off the game thread.
Report record(Options const& options, HANDLE stop, std::function<void(std::string)> onStart);

}
