#pragma once

#include "platform.hpp"
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace dash {

constexpr int overlayPositionMax = 1000;
constexpr int overlayWidthMin = 5;
constexpr int overlayWidthMax = 70;
constexpr int webcamBorderMax = 24;
constexpr int webcamRoundingMax = 50;
constexpr int heartFontSizeMin = 60;
constexpr int heartFontSizeMax = 150;
inline constexpr std::array heartFonts{"Pixel", "Segoe UI", "Arial", "Consolas", "Georgia"};

struct OverlayPosition {
    int x = 0;
    int y = 0;
};

struct OverlayRect { float x, y, width, height; };

struct OverlayTile {
    bool enabled = false;
    std::string device;
    OverlayPosition position;
    int widthPercent = 14;
};

struct WebcamStyle {
    uint32_t borderRgb = 0x5bf0c9;
    int borderPixels = 0;
    int roundingPercent = 0;
};

struct HeartStyle {
    int font = 0;
    int sizePercent = 100;
    uint32_t textRgb = 0xf1f8f9;
    bool operator==(HeartStyle const&) const = default;
};

struct OverlayOptions {
    OverlayTile camera{false, {}, {overlayPositionMax, overlayPositionMax}, 24};
    OverlayTile heartRate;
    WebcamStyle webcamStyle;
    HeartStyle heartStyle;
    std::function<void(std::string)> onWarning;
};

struct OverlayBitmap {
    int width;
    int height;
    std::vector<uint32_t> pixels;
    uint64_t receivedAt = 0;
};

std::vector<InputDevice> listCameras();
std::vector<InputDevice> listHeartRateSensors();
int readHeartRate(uint8_t const* data, size_t size);
OverlayRect overlayLayout(float width, float height, OverlayTile const& tile, float imageWidth, float imageHeight);
OverlayRect heartRateLayout(float width, float height, OverlayTile const& tile, float textWidth, float textHeight);
OverlayPosition positionForOverlay(float width, float height, OverlayRect const& rect, float x, float y);
float webcamBorderWidth(float videoHeight, OverlayRect const& rect, WebcamStyle const& style);
float webcamRadius(OverlayRect const& rect, WebcamStyle const& style);
OverlayBitmap heartRateBadge(int bpm, HeartStyle const& style = {});
OverlayBitmap cursorBitmap();

class OverlayInputs {
    Handle stop_ = makeEvent(true);
    std::atomic<std::shared_ptr<OverlayBitmap const>> camera_;
    std::shared_ptr<std::atomic_uint64_t> heartRate_ = std::make_shared<std::atomic_uint64_t>(0);
    std::jthread cameraThread_;
    std::jthread heartThread_;

public:
    explicit OverlayInputs(OverlayOptions const& options);
    ~OverlayInputs();
    void requestStop();
    std::shared_ptr<OverlayBitmap const> camera(uint64_t now) const;
    int bpm(uint64_t now) const;
};

}
