#include <Geode/Geode.hpp>
#include <Geode/loader/Setting.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/SliderNode.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Toggler.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/cocos.hpp>
#include <Geode/utils/file.hpp>
#include <asp/fs/std.hpp>
#include "audio.hpp"
#include "preset.hpp"
#include "recorder.hpp"
#include "setup.hpp"
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <array>
#include <charconv>
#include <cmath>
#include <thread>

using namespace geode::prelude;
namespace fs = std::filesystem;

namespace {

// The controls and state transitions are all owned by the game thread.
enum class State { Idle, Starting, Recording, Saving };
State state = State::Idle;
dash::Handle stop;
enum class Setup { Idle, Working, Ready, Failed };
Setup setup = Setup::Idle;
std::atomic_int downloadProgress = -1;
std::string setupError;
fs::path encoder;
std::string activeEncoder;
std::string lastRecordingError;
dash::Report lastRecording;
std::shared_ptr<dash::CaptureSession> captureSession;
bool sessionMarkers = false;
size_t markedHighlights = 0;
bool fileDialogOpen = false;
int64_t countdownDeadline = 0;
Ref<Notification> countdownNotice;
PlayLayer* trackedLevel = nullptr;
std::atomic_bool levelActive{false};

enum class DeviceKind { Microphone, Webcam, HeartRate };

std::string_view deviceKey(DeviceKind kind) {
    switch (kind) {
        case DeviceKind::Webcam: return "webcam-device";
        case DeviceKind::HeartRate: return "heart-rate-device";
        default: return "microphone-device";
    }
}

std::string selectedDevice(DeviceKind kind) { return Mod::get()->getSavedValue<std::string>(deviceKey(kind)); }
using dash::resolutions;
using dash::frameRates;

template<class T, size_t N>
T nextChoice(std::array<T, N> const& values, T current) {
    auto value = std::find(values.begin(), values.end(), current);
    if (value == values.end() || ++value == values.end()) return values.front();
    return *value;
}

struct Quality { int height = 1080; int fps = 60; };

Quality currentQuality() {
    auto text = Mod::get()->getSettingValue<std::string>("quality");
    auto split = text.find('p');
    if (split == text.npos) return {};
    int height = 0, fps = 0;
    auto begin = text.data();
    auto end = begin + text.size();
    if (std::from_chars(begin, begin + split, height).ptr != begin + split ||
        std::from_chars(begin + split + 1, end, fps).ptr != end ||
        std::ranges::find(resolutions, height) == resolutions.end() ||
        std::ranges::find(frameRates, fps) == frameRates.end()) return {};
    return {height, fps};
}

std::string overlayKey(DeviceKind kind, std::string_view suffix) {
    return fmt::format("{}-{}", kind == DeviceKind::Webcam ? "webcam" : "heart-rate", suffix);
}

int overlayNumber(DeviceKind kind, std::string_view key, int fallback, int min, int max) {
    auto value = Mod::get()->getSavedValue<int64_t>(overlayKey(kind, key), fallback);
    return static_cast<int>(std::clamp<int64_t>(value, min, max));
}

dash::OverlayTile overlayTile(DeviceKind kind) {
    auto mod = Mod::get();
    const bool camera = kind == DeviceKind::Webcam;
    auto corner = overlayNumber(kind, "corner", camera ? 3 : 0, 0, 3);
    return {mod->getSavedValue<bool>(overlayKey(kind, "enabled")), selectedDevice(kind),
        {overlayNumber(kind, "x", (corner & 1) ? dash::overlayPositionMax : 0, 0, dash::overlayPositionMax),
         overlayNumber(kind, "y", (corner & 2) ? dash::overlayPositionMax : 0, 0, dash::overlayPositionMax)},
        overlayNumber(kind, "size", camera ? 24 : 14, dash::overlayWidthMin, dash::overlayWidthMax)};
}

dash::OverlayOptions overlaySettings() {
    dash::OverlayOptions settings;
    settings.camera = overlayTile(DeviceKind::Webcam);
    settings.heartRate = overlayTile(DeviceKind::HeartRate);
    auto cam = DeviceKind::Webcam;
    auto heart = DeviceKind::HeartRate;
    auto& border = settings.webcamStyle;
    auto& text = settings.heartStyle;
    border.borderRgb = overlayNumber(cam, "border-color", border.borderRgb, 0, 0xffffff);
    border.borderPixels = overlayNumber(cam, "border-width", border.borderPixels, 0, dash::webcamBorderMax);
    border.roundingPercent = overlayNumber(cam, "rounding", border.roundingPercent, 0, dash::webcamRoundingMax);
    text.font = overlayNumber(heart, "font", text.font, 0, static_cast<int>(dash::heartFonts.size()) - 1);
    text.sizePercent = overlayNumber(heart, "font-size", text.sizePercent, dash::heartFontSizeMin, dash::heartFontSizeMax);
    text.textRgb = overlayNumber(heart, "text-color", text.textRgb, 0, 0xffffff);
    return settings;
}

matjson::Value presetSettings(bool defaults = false) {
    auto mod = Mod::get();
    auto settings = matjson::Value::object();
    settings.set("quality", defaults ? "1080p60" : mod->getSettingValue<std::string>("quality"));
    for (auto const& field : dash::presetChoices) {
        settings.set(field.key, defaults ? std::string(field.defaultValue) : mod->getSettingValue<std::string>(field.key));
    }
    for (std::string_view key : dash::presetToggles) {
        settings.set(key, defaults ? (key == "capture-cursor" || key == "microphone") : mod->getSettingValue<bool>(key));
    }
    settings.set("mic-volume", defaults ? 100 : mod->getSettingValue<int64_t>("mic-volume"));
    auto overlay = defaults ? dash::OverlayOptions{} : overlaySettings();
    settings.set("webcam-enabled", overlay.camera.enabled);
    settings.set("webcam-x", overlay.camera.position.x);
    settings.set("webcam-y", overlay.camera.position.y);
    settings.set("webcam-size", overlay.camera.widthPercent);
    settings.set("webcam-border-color", overlay.webcamStyle.borderRgb);
    settings.set("webcam-border-width", overlay.webcamStyle.borderPixels);
    settings.set("webcam-rounding", overlay.webcamStyle.roundingPercent);
    settings.set("heart-rate-enabled", overlay.heartRate.enabled);
    settings.set("heart-rate-x", overlay.heartRate.position.x);
    settings.set("heart-rate-y", overlay.heartRate.position.y);
    settings.set("heart-rate-size", overlay.heartRate.widthPercent);
    settings.set("heart-rate-font", overlay.heartStyle.font);
    settings.set("heart-rate-font-size", overlay.heartStyle.sizePercent);
    settings.set("heart-rate-text-color", overlay.heartStyle.textRgb);
    return settings;
}

void applyPreset(matjson::Value const& preset) {
    auto mod = Mod::get();
    auto const& settings = preset["settings"];
    mod->setSettingValue("quality", settings["quality"].asString().unwrap());
    for (auto const& field : dash::presetChoices) mod->setSettingValue(field.key, settings[field.key].asString().unwrap());
    for (auto key : dash::presetToggles) mod->setSettingValue(key, settings[key].asBool().unwrap());
    mod->setSettingValue("mic-volume", settings["mic-volume"].as<int64_t>().unwrap());
    for (auto key : dash::presetOverlayToggles) mod->setSavedValue(key, settings[key].asBool().unwrap());
    for (auto const& field : dash::presetOverlayNumbers()) mod->setSavedValue(field.key, settings[field.key].as<int64_t>().unwrap());
    lastRecordingError.clear();
}

struct MicTest {
    dash::Handle stop = dash::makeEvent(true);
    dash::Handle done = dash::makeEvent(true);
    std::atomic_bool running{true};
    std::atomic_bool receiving{false};
    std::atomic_int volume{100};
    std::atomic<float> level{0.f};
    std::atomic<float> maxLevel{0.f};
    std::string device;
    // Published when running becomes false.
    std::string error;
};
std::shared_ptr<MicTest> micTest;
void notify(std::string const& text, NotificationIcon icon);

std::string microphoneDevice() { return selectedDevice(DeviceKind::Microphone); }
int microphoneVolume() { return static_cast<int>(Mod::get()->getSettingValue<int64_t>("mic-volume")); }

void stopMicTest() {
    if (micTest && micTest->running) SetEvent(micTest->stop.get());
}

void toggleMicTest() {
    if (micTest && micTest->running) {
        stopMicTest();
        return;
    }
    try {
        auto test = std::make_shared<MicTest>();
        test->volume = microphoneVolume();
        test->device = microphoneDevice();
        std::thread([test] {
            try {
                dash::testMicrophone(test->stop.get(), test->device, test->volume, [test](float level) {
                    test->receiving = true;
                    test->level = std::max(level, test->level.load() * .75f);
                    test->maxLevel = std::max(level, test->maxLevel.load());
                });
            } catch (std::exception const& error) {
                test->error = error.what();
            }
            test->running = false;
            SetEvent(test->done.get());
        }).detach();
        micTest = std::move(test);
    } catch (std::exception const& error) {
        notify(error.what(), NotificationIcon::Error);
    }
}

void notify(std::string const& text, NotificationIcon icon = NotificationIcon::Info) {
    Notification::create(text, icon, NOTIFICATION_LONG_TIME)->show();
}

constexpr std::string_view outputPathKey = "recording-output-folder";

fs::path defaultOutputFolder() {
    PWSTR value = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_DEFAULT, nullptr, &value))) {
        fs::path videos(value);
        CoTaskMemFree(value);
        return videos / L"Dash Capture";
    }
    return fs::u8path(Mod::get()->getSaveDir().string()) / L"Recordings";
}

fs::path outputFolder() {
    auto path = Mod::get()->getSavedValue<std::string>(outputPathKey);
    return path.empty() ? defaultOutputFolder() : fs::u8path(path);
}

std::string pathUtf8(fs::path const& path) {
    auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
}

std::string elapsedTime(int64_t seconds) {
    if (seconds >= 3600) return fmt::format("{:02}:{:02}:{:02}", seconds / 3600, seconds / 60 % 60, seconds % 60);
    return fmt::format("{:02}:{:02}", seconds / 60, seconds % 60);
}

void clearCountdown() {
    countdownDeadline = 0;
    if (countdownNotice) {
        countdownNotice->cancel();
        countdownNotice = {};
    }
}

void markHighlight() {
    if (state != State::Recording || !sessionMarkers || !captureSession) return;
    if (auto marker = captureSession->mark(dash::clock100ns())) markedHighlights = marker;
}

void beginSetup() {
    if (setup == Setup::Working || setup == Setup::Ready) return;
    setup = Setup::Working;
    downloadProgress = -1;
    setupError.clear();
    try {
        auto dir = fs::u8path(Mod::get()->getSaveDir().string());
        std::thread([dir = std::move(dir)] {
            SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
            fs::path path;
            std::string error;
            try {
                path = dash::prepareEncoder(dir, [](int percent) { downloadProgress = percent; });
            } catch (std::exception const& failure) {
                error = failure.what();
            }
            geode::queueInMainThread([path = std::move(path), error = std::move(error)] {
                if (path.empty()) {
                    setup = Setup::Failed;
                    setupError = error;
                    log::warn("FFmpeg setup failed: {}", error);
                    return;
                }
                encoder = path;
                setup = Setup::Ready;
                log::info("FFmpeg ready");
            });
        }).detach();
    } catch (std::exception const& failure) {
        setup = Setup::Failed;
        setupError = failure.what();
    }
}

HWND gameWindow() {
    HWND window = GetActiveWindow();
    if (!window) window = GetForegroundWindow();
    if (!window) return nullptr;
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    return owner == GetCurrentProcessId() ? window : nullptr;
}

void detectGameGpu(dash::Options& options) {
    // Only query the current game context, on its owning thread.
    auto gl = GetModuleHandleW(L"opengl32.dll");
    if (!gl) return;
    auto current = reinterpret_cast<HGLRC (WINAPI*)()>(GetProcAddress(gl, "wglGetCurrentContext"));
    auto getString = reinterpret_cast<unsigned char const* (WINAPI*)(unsigned)>(GetProcAddress(gl, "glGetString"));
    if (!current || !getString || !current()) return;
    if (auto renderer = getString(0x1F01)) options.gameGpuRenderer = reinterpret_cast<char const*>(renderer); // GL_RENDERER
    if (auto bytes = getString(0x1F00)) { // GL_VENDOR
        std::string_view vendor(reinterpret_cast<char const*>(bytes));
        if (vendor.contains("Intel")) options.gameGpuVendor = 0x8086;
        else if (vendor.contains("NVIDIA")) options.gameGpuVendor = 0x10de;
        else if (vendor.contains("AMD") || vendor.contains("ATI")) options.gameGpuVendor = 0x1002;
    }

    auto version = getString(0x1F02); // GL_VERSION
    if (!version || version[0] < '3' || version[0] > '9') return;
    auto wglProc = reinterpret_cast<PROC (WINAPI*)(LPCSTR)>(GetProcAddress(gl, "wglGetProcAddress"));
    auto getInteger = reinterpret_cast<void (WINAPI*)(unsigned, int*)>(GetProcAddress(gl, "glGetIntegerv"));
    if (!wglProc || !getInteger) return;
    auto extensionProc = [&](char const* name) -> PROC {
        auto proc = wglProc(name);
        auto address = reinterpret_cast<uintptr_t>(proc);
        return address > 3 && address != UINTPTR_MAX ? proc : nullptr;
    };
    auto getExtension = reinterpret_cast<unsigned char const* (WINAPI*)(unsigned, unsigned)>(
        extensionProc("glGetStringi"));
    auto getBytes = reinterpret_cast<void (WINAPI*)(unsigned, unsigned char*)>(extensionProc("glGetUnsignedBytevEXT"));
    if (!getExtension || !getBytes) return;
    int count = 0;
    getInteger(0x821D, &count); // GL_NUM_EXTENSIONS
    for (int i = 0; i < count; ++i) {
        auto name = reinterpret_cast<char const*>(getExtension(0x1F03, static_cast<unsigned>(i)));
        if (!name) continue;
        std::string_view extension(name);
        if (extension != "GL_EXT_memory_object_win32" && extension != "GL_EXT_semaphore_win32") continue;
        static_assert(sizeof(LUID) == 8);
        LUID luid{};
        getBytes(0x9599, reinterpret_cast<unsigned char*>(&luid)); // GL_DEVICE_LUID_EXT
        if (luid.LowPart || luid.HighPart) options.gameGpuLuid = luid;
        break;
    }
}

void finishOnGameThread(dash::Report const& report) {
    stop.reset();
    state = State::Idle;
    activeEncoder.clear();
    captureSession.reset();
    sessionMarkers = false;
    clearCountdown();
    if (!report.message.empty()) log::warn("{}", report.message);
    if (!report.recovery.empty()) log::warn("Recording recovery folder: {}", pathUtf8(report.recovery));
    if (report.file.empty()) {
        lastRecordingError = report.message;
        if (report.message.empty()) notify("Recording canceled.");
        else notify(report.message, NotificationIcon::Error);
        return;
    }

    lastRecording = report;
    if (!report.markerError.empty()) {
        log::warn("{}", report.markerError);
        notify(report.markerError, NotificationIcon::Warning);
    }
    auto repeated = report.encodedFrames - std::min(report.encodedFrames, report.capturedFrames);
    log::info("Saved recording: {} ({} CFR FPS, {} frames in {:.2f}s, {} repeated, {} buffer drops, {} merged captures)",
        pathUtf8(report.file), report.outputFps, report.encodedFrames, report.seconds, repeated, report.droppedFrames,
        report.coalescedFrames);
    log::info("MP4 finalized in {} ms ({})", report.saveMilliseconds,
        report.liveMuxed ? "live mux" : "recovery export");
    if (!report.liveMuxed && !report.liveFailure.empty()) log::warn("Live MP4 fallback: {}", report.liveFailure);
    if (report.message.empty()) {
        auto message = report.limitReached ? std::string("Time limit reached. MP4 saved.") : std::string("Saved MP4");
        if (report.markers) message += fmt::format(" ({} markers)", report.markers);
        notify(message, NotificationIcon::Success);
    } else {
        notify(report.message + " MP4 saved.", NotificationIcon::Warning);
    }
}

void toggle() {
    if (fileDialogOpen) return;
    if (state == State::Recording || state == State::Starting) {
        SetEvent(stop.get());
        clearCountdown();
        state = State::Saving;
        return;
    }
    if (state == State::Saving) return;
    try {
        if (setup == Setup::Ready && !fs::is_regular_file(encoder)) setup = Setup::Idle;
        if (setup != Setup::Ready) {
            beginSetup();
            notify("Preparing FFmpeg. Open Dash Capture to see progress.", NotificationIcon::Info);
            return;
        }
        auto window = gameWindow();
        if (!window || IsIconic(window)) {
            notify("Open the Geometry Dash window to start.", NotificationIcon::Warning);
            return;
        }

        auto mod = Mod::get();
        auto quality = currentQuality();
        auto codec = mod->getSettingValue<std::string>("codec");
        auto backend = mod->getSettingValue<std::string>("encoder");
        auto bitrate = mod->getSettingValue<std::string>("video-mbps");
        dash::Options options{window, encoder, outputFolder(),
            quality.height, quality.fps,
            mod->getSettingValue<bool>("microphone"), mod->getSettingValue<bool>("mix-copy")};
        if (codec == "HEVC") options.codec = dash::Codec::HEVC;
        if (codec == "AV1") options.codec = dash::Codec::AV1;
        if (backend == "NVIDIA NVENC") options.encoder = dash::Encoder::Nvidia;
        if (backend == "Intel Quick Sync") options.encoder = dash::Encoder::Intel;
        if (backend == "AMD AMF") options.encoder = dash::Encoder::AMD;
        if (backend == "CPU") options.encoder = dash::Encoder::CPU;
        options.videoMbps = bitrate == "Auto" ? 0 : std::stoi(bitrate);
        options.audioKbps = std::stoi(mod->getSettingValue<std::string>("audio-kbps"));
        options.captureCursor = mod->getSettingValue<bool>("capture-cursor");
        options.microphoneDevice = microphoneDevice();
        options.microphoneVolume = microphoneVolume();
        options.overlays = overlaySettings();
        auto compression = mod->getSettingValue<std::string>("compression");
        if (compression == "Smaller files") options.compression = dash::Compression::Smaller;
        if (compression == "More detail") options.compression = dash::Compression::Detail;
        auto keyframes = mod->getSettingValue<std::string>("keyframe-seconds");
        options.keyframeSeconds = keyframes == "Auto" ? 0 : std::stoi(keyframes);
        auto timeLimit = mod->getSettingValue<std::string>("record-limit");
        options.limitSeconds = timeLimit == "Off" ? 0 : std::stoi(timeLimit) * 60;
        auto delay = mod->getSettingValue<std::string>("start-delay");
        auto delaySeconds = delay == "Off" ? 0 : std::stoi(delay);
        options.session = std::make_shared<dash::CaptureSession>();
        options.onSaving = [] {
            geode::queueInMainThread([] {
                if (state == State::Starting || state == State::Recording) state = State::Saving;
            });
        };
        options.overlays.onWarning = [](std::string warning) {
            geode::queueInMainThread([warning = std::move(warning)] {
                log::warn("{}", warning);
                if (state == State::Starting || state == State::Recording) notify(warning, NotificationIcon::Warning);
            });
        };
        if (auto level = PlayLayer::get(); !trackedLevel && level && level->isRunning()) {
            trackedLevel = level;
            levelActive.store(true, std::memory_order_relaxed);
        }
        options.levelActive = &levelActive;
        detectGameGpu(options);
        options.onGpuInfo = [](std::string message) { log::info("{}", message); };
        stopMicTest();
        lastRecordingError.clear();
        stop = dash::makeEvent(true);
        captureSession = options.session;
        sessionMarkers = mod->getSettingValue<bool>("highlight-markers");
        markedHighlights = 0;
        state = State::Starting;
        countdownDeadline = delaySeconds ? dash::clock100ns() + delaySeconds * 10'000'000LL : 0;
        auto stopEvent = stop.get();
        std::thread([options = std::move(options), stopEvent, previousTest = micTest, delaySeconds,
                     deadline = countdownDeadline] {
            dash::Report report;
            for (int seconds = delaySeconds; seconds > 0; --seconds) {
                if (WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0) break;
                geode::queueInMainThread([seconds, deadline] {
                    if (state == State::Starting && countdownDeadline == deadline) {
                        auto text = fmt::format("Recording in {}{}", seconds, seconds == 1 ? " second" : " seconds");
                        if (countdownNotice) {
                            countdownNotice->setString(text);
                        } else {
                            countdownNotice = Ref(Notification::create(text, NotificationIcon::Info, 0.f));
                            countdownNotice->show();
                        }
                    }
                });
                if (WaitForSingleObject(stopEvent, 1000) != WAIT_TIMEOUT) break;
            }
            if (deadline) geode::queueInMainThread([deadline] {
                if (countdownDeadline == deadline) clearCountdown();
            });
            // The speaker stream belongs to this process and can be heard by game loopback.
            auto wait = WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0 ? WAIT_OBJECT_0 : WAIT_OBJECT_0 + 1;
            if (previousTest && wait != WAIT_OBJECT_0) {
                HANDLE events[] = {stopEvent, previousTest->done.get()};
                wait = WaitForMultipleObjects(2, events, FALSE, 5000);
            }
            if (wait == WAIT_OBJECT_0 + 1) {
                report = dash::record(options, stopEvent, [](std::string encoder) {
                    geode::queueInMainThread([encoder = std::move(encoder)] {
                        if (state != State::Starting && state != State::Recording) return;
                        state = State::Recording;
                        clearCountdown();
                        activeEncoder = encoder;
                        log::info("Recording started with {}", encoder);
                    });
                });
            } else if (wait != WAIT_OBJECT_0) {
                report.message = "Microphone monitoring could not stop. Please retry.";
            }
            geode::queueInMainThread([report = std::move(report)] { finishOnGameThread(report); });
        }).detach();
    } catch (std::exception const& error) {
        state = State::Idle;
        stop.reset();
        captureSession.reset();
        sessionMarkers = false;
        clearCountdown();
        notify(error.what(), NotificationIcon::Error);
    }
}

void openFolder() {
    try {
        auto folder = outputFolder();
        fs::create_directories(folder);
        if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr,
                nullptr, SW_SHOWNORMAL)) <= 32) {
            notify("Could not open the recordings folder.", NotificationIcon::Error);
        }
    } catch (std::exception const& error) {
        notify(error.what(), NotificationIcon::Error);
    }
}

using namespace cocos2d;

constexpr ccColor3B ink{224, 240, 244};
constexpr ccColor3B muted{156, 184, 194};
constexpr ccColor3B mint{91, 240, 201};
constexpr ccColor3B coral{255, 107, 118};
constexpr ccColor4B panel{11, 28, 38, 255};
constexpr ccColor4B rail{35, 61, 74, 255};

CCLayerColor* fill(ccColor4B color, CCSize size, CCPoint origin = {}) {
    auto node = CCLayerColor::create(color, size.width, size.height);
    node->setPosition(origin);
    return node;
}

Label* caption(std::string text, CCPoint point, float scale, ccColor3B color, bool left = false) {
    auto label = Label::create(std::move(text), "bigFont.fnt");
    label->setPosition(point);
    label->setScale(scale);
    label->setColor(color);
    if (left) label->setAnchorPoint({0.f, .5f});
    return label;
}

class SettingHelp : public CCNode {
    struct Hint { CCNode* icon; char const* text; };
    static inline std::vector<SettingHelp*> open_;
    static constexpr float tipWidth_ = 232.f;
    static constexpr float tipHeight_ = 58.f;
    std::vector<Hint> hints_;
    CCSize bounds_;
    CCNode* tip_ = nullptr;
    CCLabelTTF* text_ = nullptr;
    CCNode* hovered_ = nullptr;

    void refresh(float) {
        if (open_.empty() || open_.back() != this || fileDialogOpen || GetForegroundWindow() != gameWindow()) {
            tip_->setVisible(false);
            hovered_ = nullptr;
            return;
        }
        auto mouse = geode::cocos::getMousePos();
        auto found = std::ranges::find_if(hints_, [&](auto const& hint) {
            return geode::cocos::nodeIsVisible(hint.icon) &&
                hint.icon->boundingBox().containsPoint(hint.icon->getParent()->convertToNodeSpace(mouse));
        });
        auto target = found == hints_.end() ? nullptr : found->icon;
        if (target == hovered_) return;
        hovered_ = target;
        tip_->setVisible(hovered_ != nullptr);
        if (!hovered_) return;
        auto anchor = convertToNodeSpace(hovered_->convertToWorldSpace({7.f, 7.f}));
        auto left = std::clamp(anchor.x - 34.f, 7.f, bounds_.width - tipWidth_ - 7.f);
        auto bottom = anchor.y - tipHeight_ - 11.f;
        if (bottom < 7.f) bottom = anchor.y + 11.f;
        tip_->setPosition({left, std::clamp(bottom, 7.f, bounds_.height - tipHeight_ - 7.f)});
        text_->setString(found->text);
    }

    void onEnter() override {
        CCNode::onEnter();
        open_.push_back(this);
        schedule(schedule_selector(SettingHelp::refresh), .06f);
    }

    void onExit() override {
        unschedule(schedule_selector(SettingHelp::refresh));
        std::erase(open_, this);
        hovered_ = nullptr;
        tip_->setVisible(false);
        CCNode::onExit();
    }

public:
    static SettingHelp* attach(CCNode* panelRoot, CCSize bounds) {
        auto node = new SettingHelp;
        node->init();
        node->autorelease();
        node->bounds_ = bounds;
        node->tip_ = CCNode::create();
        node->tip_->addChild(fill({52, 108, 119, 255}, {tipWidth_, tipHeight_}));
        node->tip_->addChild(fill({15, 36, 46, 255}, {tipWidth_ - 2.f, tipHeight_ - 2.f}, {1.f, 1.f}));
        node->text_ = CCLabelTTF::create(" ", "Segoe UI", 12.f, {tipWidth_ - 18.f, tipHeight_ - 10.f},
            kCCTextAlignmentLeft, kCCVerticalTextAlignmentCenter);
        node->text_->setAnchorPoint({0.f, .5f});
        node->text_->setPosition({9.f, tipHeight_ / 2.f});
        node->text_->setColor(ink);
        node->tip_->addChild(node->text_);
        node->tip_->setVisible(false);
        node->addChild(node->tip_);
        panelRoot->addChild(node, 25);
        return node;
    }

    void add(CCNode* row, CCPoint position, char const* korean, char const* english) {
        auto icon = fill({31, 68, 79, 255}, {14.f, 14.f}, position - CCPoint{7.f, 7.f});
        icon->addChild(caption("?", {7.f, 7.f}, .28f, mint));
        row->addChild(icon);
        hints_.push_back({icon, PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_KOREAN ? korean : english});
    }
};

struct Control {
    Button* button;
    CCLayerColor* bg;
    Label* label;

    void text(std::string const& value) const {
        if (label->getText() != value) label->setText(value);
    }

    void style(bool selected, bool enabled) const {
        bg->setColor(selected ? ccColor3B{25, 91, 89} : ccColor3B{28, 49, 63});
        label->setColor(enabled ? (selected ? mint : ink) : muted);
        if (button->isEnabled() != enabled) button->setEnabled(enabled);
    }
};

Control control(CCPoint center, CCSize size, std::string text, Button::ButtonCallback callback) {
    auto content = CCNode::create();
    content->setContentSize(size);
    auto bg = fill(rail, size);
    auto label = caption(std::move(text), size / 2.f, .36f, ink);
    content->addChild(bg);
    content->addChild(label);
    auto button = Button::createWithNode(content, std::move(callback));
    button->setPosition(center);
    return {button, bg, label};
}

void setDeviceLabel(CCLabelTTF* label, std::string const& text, float maxWidth) {
    if (text == label->getString()) return;
    label->setString(text.c_str());
    label->setScale(std::min(1.f, maxWidth / std::max(1.f, label->getContentWidth())));
}

void pickPath(utils::file::PickMode mode, utils::file::FilePickOptions options,
    geode::Function<void(asp::fs::Path)> selected) {
    if (fileDialogOpen || state != State::Idle) return;
    fileDialogOpen = true;
    async::spawn(utils::file::pick(mode, std::move(options)),
        [selected = std::move(selected)](utils::file::PickResult result) mutable {
            fileDialogOpen = false;
            if (!result) {
                notify(result.unwrapErr(), NotificationIcon::Error);
                return;
            }
            if (state != State::Idle) return;
            if (auto path = std::move(result).unwrap()) {
                try {
                    selected(std::move(*path));
                } catch (std::exception const& error) {
                    notify(error.what(), NotificationIcon::Error);
                }
            }
        });
}

class OutputPanel : public Popup {
    static inline OutputPanel* open_ = nullptr;
    CCLabelTTF* path_ = nullptr;

    void refresh() {
        setDeviceLabel(path_, pathUtf8(outputFolder()), 312.f);
    }

    bool init() {
        if (!Popup::init(356.f, 144.f)) return false;
        m_bgSprite->setVisible(false);
        m_mainLayer->addChild(fill(panel, {356.f, 144.f}), -5);
        m_mainLayer->addChild(caption("Recording folder", {178.f, 116.f}, .48f, ink));
        path_ = CCLabelTTF::create("", "Segoe UI", 13.f);
        path_->setPosition({178.f, 78.f});
        path_->setColor(mint);
        m_mainLayer->addChild(path_);
        auto choose = control({97.f, 37.f}, {141.f, 25.f}, "Choose folder", [this](auto) {
            if (state != State::Idle) return;
            std::error_code error;
            auto path = outputFolder();
            utils::file::FilePickOptions options;
            if (fs::is_directory(path, error)) options.defaultPath = asp::fs::Path::fromStdPath(path);
            else if (fs::is_directory(path.parent_path(), error)) options.defaultPath = asp::fs::Path::fromStdPath(path.parent_path());
            pickPath(utils::file::PickMode::OpenFolder, std::move(options),
                [this, keepAlive = Ref(this)](asp::fs::Path selected) {
                    if (open_ != this) return;
                    auto path = selected.toStdPath().unwrap();
                    if (!path.is_absolute() || !fs::is_directory(path)) throw std::runtime_error("Choose an accessible folder.");
                    Mod::get()->setSavedValue(outputPathKey, std::string(selected.string()));
                    lastRecordingError.clear();
                    refresh();
                });
        });
        auto reset = control({258.f, 37.f}, {141.f, 25.f}, "Use default", [this](auto) {
            if (state != State::Idle) return;
            Mod::get()->setSavedValue(outputPathKey, std::string{});
            lastRecordingError.clear();
            refresh();
        });
        m_mainLayer->addChild(choose.button);
        m_mainLayer->addChild(reset.button);
        auto help = SettingHelp::attach(m_mainLayer, {356.f, 144.f});
        help->add(m_mainLayer, {288.f, 116.f}, "폴더를 선택하면 다음 녹화부터 적용됩니다. Use default는 Windows 동영상 폴더로 돌아갑니다.",
            "The folder is used for the next recording. Use default returns to the Videos folder.");
        refresh();
        return true;
    }

    ~OutputPanel() override {
        if (open_ == this) open_ = nullptr;
    }

public:
    static void showPanel() {
        if (open_ || state != State::Idle) return;
        auto popup = new OutputPanel;
        if (!popup->init()) { delete popup; return; }
        popup->autorelease();
        open_ = popup;
        popup->show();
    }

    static bool closeIfOpen() {
        if (!open_) return false;
        open_->onClose(nullptr);
        return true;
    }

    void onClose(CCObject* sender) override {
        open_ = nullptr;
        Popup::onClose(sender);
    }
};

class PresetPanel : public Popup {
    static inline PresetPanel* open_ = nullptr;
    static constexpr size_t builtIns_ = 3;
    static constexpr std::string_view libraryKey_ = "preset-library";
    std::vector<matjson::Value> entries_;
    size_t index_ = 0;
    CCLabelTTF* name_ = nullptr;
    Label* details_ = nullptr;
    Label* position_ = nullptr;
    TextInput* input_ = nullptr;
    Control update_{}, remove_{};

    static std::string nameOf(matjson::Value const& value) { return value["name"].asString().unwrap(); }
    bool containsName(std::string_view name) const {
        return std::ranges::any_of(entries_, [&](auto const& value) { return nameOf(value) == name; });
    }

    void load() {
        auto add = [&](char const* name, char const* quality, char const* compression) {
            auto settings = presetSettings(true);
            settings.set("quality", quality);
            settings.set("compression", compression);
            entries_.push_back(dash::makePreset(name, std::move(settings)));
        };
        add("Performance", "720p60", "Smaller files");
        add("Balanced", "1080p60", "Balanced");
        add("High detail", "1440p60", "More detail");
        auto library = Mod::get()->getSavedValue<matjson::Value>(libraryKey_, matjson::Value::array());
        if (!library.isArray()) return;
        for (auto const& stored : library) {
            if (entries_.size() >= builtIns_ + dash::presetLibraryLimit) break;
            try {
                auto clean = dash::validatePreset(stored);
                if (!containsName(nameOf(clean))) entries_.push_back(std::move(clean));
            } catch (std::exception const& error) {
                log::warn("Skipped a saved preset: {}", error.what());
            }
        }
    }

    void persist() const {
        auto library = matjson::Value::array();
        for (size_t i = builtIns_; i < entries_.size(); ++i) library.push(entries_[i]);
        Mod::get()->setSavedValue(libraryKey_, library);
    }

    void refresh() {
        auto const& selected = entries_[index_];
        setDeviceLabel(name_, nameOf(selected), 244.f);
        auto const& settings = selected["settings"];
        details_->setText(fmt::format("{}  /  {}  /  {}",
            settings["quality"].asString().unwrap(), settings["codec"].asString().unwrap(),
            settings["compression"].asString().unwrap()));
        details_->setLimitLabelWidth(294.f, .32f, .23f);
        position_->setText(fmt::format("{} of {}  /  {}", index_ + 1, entries_.size(), index_ < builtIns_ ? "Built-in" : "Saved"));
        update_.style(false, index_ >= builtIns_);
        remove_.style(false, index_ >= builtIns_);
    }

    void addPreset(matjson::Value value, bool imported) {
        if (entries_.size() >= builtIns_ + dash::presetLibraryLimit) {
            throw std::runtime_error("The preset library is full. It holds up to 32 saved presets.");
        }
        auto name = nameOf(value);
        if (containsName(name) && !imported) throw std::runtime_error("That name is already used. Choose another or update the saved preset.");
        for (int suffix = 2; containsName(name); ++suffix) {
            auto label = fmt::format(" ({})", suffix);
            auto original = nameOf(value);
            auto size = std::min(original.size(), 96 - label.size());
            while (size < original.size() && (static_cast<unsigned char>(original[size]) & 0xc0) == 0x80) --size;
            name = original.substr(0, size) + label;
        }
        value.set("name", name);
        entries_.push_back(std::move(value));
        index_ = entries_.size() - 1;
        persist();
        refresh();
        notify(imported ? "Preset imported. Select Apply to use it." : "Preset saved.", NotificationIcon::Success);
    }

    void chooseFile(bool exporting) {
        utils::file::FilePickOptions options{.filters = {{"Dash Capture preset", {"*.json"}}}};
        if (exporting) {
            std::error_code error;
            auto initial = defaultOutputFolder().parent_path();
            if (fs::is_directory(initial, error)) options.defaultPath = asp::fs::Path::fromStdPath(initial / L"Dash-Capture-Preset.json");
        }
        auto preset = entries_[index_];
        pickPath(exporting ? utils::file::PickMode::SaveFile : utils::file::PickMode::OpenFile, std::move(options),
            [this, keepAlive = Ref(this), exporting, preset = std::move(preset)](asp::fs::Path chosen) {
                if (open_ != this) return;
                auto path = chosen.toStdPath().unwrap();
                if (exporting) {
                    dash::exportPreset(path, preset);
                    notify("Preset file exported.", NotificationIcon::Success);
                } else {
                    addPreset(dash::importPreset(path), true);
                }
            });
    }

    void confirmChange(bool deleting) {
        if (index_ < builtIns_ || state != State::Idle) return;
        auto selected = nameOf(entries_[index_]);
        createQuickPopup(deleting ? "Delete preset" : "Update preset",
            deleting ? "Remove this saved preset from the library?" : "Replace this saved preset with the current recording settings?",
            "Cancel", deleting ? "Delete" : "Update",
            [this, keepAlive = Ref(this), selected = std::move(selected), deleting](auto*, bool confirmed) {
                if (!confirmed || open_ != this || state != State::Idle || nameOf(entries_[index_]) != selected) return;
                try {
                    if (deleting) {
                        entries_.erase(entries_.begin() + index_);
                        index_ = std::min(index_, entries_.size() - 1);
                    } else {
                        entries_[index_] = dash::makePreset(selected, presetSettings());
                    }
                    persist();
                    refresh();
                    notify(deleting ? "Preset deleted." : "Preset updated.", NotificationIcon::Success);
                } catch (std::exception const& error) {
                    notify(error.what(), NotificationIcon::Error);
                }
            });
    }

    bool init() {
        if (!Popup::init(376.f, 227.f)) return false;
        load();
        m_bgSprite->setVisible(false);
        m_mainLayer->addChild(fill(panel, {376.f, 227.f}), -5);
        m_mainLayer->addChild(caption("Recording presets", {188.f, 199.f}, .48f, ink));
        name_ = CCLabelTTF::create("", "Segoe UI", 17.f);
        name_->setPosition({188.f, 165.f});
        name_->setColor(mint);
        m_mainLayer->addChild(name_);
        details_ = caption("", {188.f, 141.f}, .31f, ink);
        position_ = caption("", {188.f, 121.f}, .26f, muted);
        m_mainLayer->addChild(details_);
        m_mainLayer->addChild(position_);
        input_ = TextInput::create(CCSize{213.f, 24.f}, "New preset name", "chatFont.fnt");
        input_->setMaxCharCount(32);
        input_->setPosition({131.5f, 24.f});
        m_mainLayer->addChild(input_);
        auto add = [&](CCPoint at, CCSize size, char const* text, Button::ButtonCallback handler) {
            auto button = control(at, size, text, std::move(handler));
            m_mainLayer->addChild(button.button);
            return button;
        };
        add({43.f, 165.f}, {36.f, 24.f}, "<", [this](auto) {
            index_ = (index_ + entries_.size() - 1) % entries_.size();
            refresh();
        });
        add({333.f, 165.f}, {36.f, 24.f}, ">", [this](auto) {
            index_ = (index_ + 1) % entries_.size();
            refresh();
        });
        add({78.f, 93.f}, {106.f, 24.f}, "Apply", [this](auto) {
            if (state != State::Idle) return;
            applyPreset(entries_[index_]);
            notify("Preset applied to the next recording.", NotificationIcon::Success);
        }).style(true, true);
        add({188.f, 93.f}, {106.f, 24.f}, "Import JSON", [this](auto) { chooseFile(false); });
        add({298.f, 93.f}, {106.f, 24.f}, "Export JSON", [this](auto) { chooseFile(true); });
        update_ = add({105.f, 59.f}, {160.f, 23.f}, "Update selected", [this](auto) { confirmChange(false); });
        remove_ = add({271.f, 59.f}, {160.f, 23.f}, "Delete selected", [this](auto) { confirmChange(true); });
        add({296.f, 24.f}, {110.f, 24.f}, "Save current", [this](auto) {
            if (state != State::Idle) return;
            try {
                addPreset(dash::makePreset(input_->getString(), presetSettings()), false);
                input_->setString("");
            } catch (std::exception const& error) {
                notify(error.what(), NotificationIcon::Error);
            }
        });
        auto help = SettingHelp::attach(m_mainLayer, {376.f, 227.f});
        help->add(m_mainLayer, {310.f, 198.f}, "프리셋은 영상, 오디오와 오버레이 설정을 저장합니다. Apply는 다음 녹화부터 적용합니다.",
            "Presets save video, audio and overlay settings. Apply uses them for the next recording.");
        help->add(m_mainLayer, {325.f, 122.f}, "Import와 Export는 JSON을 사용합니다. 마이크 장치와 저장 폴더는 각 PC에서 설정합니다.",
            "Import and Export use JSON. Device selections and folders are set on each PC.");
        refresh();
        return true;
    }

    ~PresetPanel() override {
        if (open_ == this) open_ = nullptr;
    }

public:
    static void showPanel() {
        if (open_ || state != State::Idle) return;
        auto popup = new PresetPanel;
        if (!popup->init()) { delete popup; return; }
        popup->autorelease();
        open_ = popup;
        popup->show();
    }

    static bool closeIfOpen() {
        if (!open_) return false;
        open_->onClose(nullptr);
        return true;
    }

    void onClose(CCObject* sender) override {
        open_ = nullptr;
        Popup::onClose(sender);
    }
};

class DevicePicker : public Popup {
    static inline DevicePicker* open_ = nullptr;
    struct Scan {
        std::atomic_bool done{false};
        std::vector<dash::InputDevice> devices;
        std::string error;
    };
    struct Row {
        Button* button;
        CCLayerColor* background;
        CCLabelTTF* name;
    };
    std::shared_ptr<Scan> scan_ = std::make_shared<Scan>();
    std::array<Row, 5> rows_{};
    Control prev_{}, next_{};
    Label* status_ = nullptr;
    size_t page_ = 0;
    DeviceKind kind_;

    explicit DevicePicker(DeviceKind kind) : kind_(kind) {}

    void choose(size_t row) {
        auto index = page_ * rows_.size() + row;
        if (state != State::Idle || !scan_->done || index >= scan_->devices.size()) return;
        auto const& device = scan_->devices[index];
        auto mod = Mod::get();
        mod->setSavedValue(deviceKey(kind_), device.id);
        if (kind_ == DeviceKind::Microphone) mod->setSavedValue("microphone-name", device.name);
        onClose(nullptr);
    }

    void refresh(float) {
        auto loaded = scan_->done.load();
        auto idle = state == State::Idle;
        auto selected = selectedDevice(kind_);
        auto count = loaded ? scan_->devices.size() : size_t{0};
        auto pages = count ? (count - 1) / rows_.size() + 1 : size_t{1};
        for (size_t i = 0; i < rows_.size(); ++i) {
            auto index = page_ * rows_.size() + i;
            auto& row = rows_[i];
            row.button->setVisible(index < count);
            row.button->setEnabled(idle && index < count);
            if (index >= count) continue;
            auto const& device = scan_->devices[index];
            auto active = selected == device.id;
            row.background->setColor(active ? ccColor3B{25, 91, 89} : ccColor3B{28, 49, 63});
            row.name->setColor(active ? mint : ink);
            setDeviceLabel(row.name, device.name, 267.f);
        }
        prev_.style(false, idle && page_ > 0);
        next_.style(false, idle && page_ + 1 < pages);
        std::string message = "Finding devices...";
        if (loaded) {
            if (!scan_->error.empty()) message = "Could not list devices";
            else if (count == 1) message = kind_ == DeviceKind::HeartRate ? "No saved BLE heart sensors" : "No active inputs";
            else if (pages > 1) message = fmt::format("{} / {}", page_ + 1, pages);
            else message.clear();
        }
        if (status_->getText() != message) {
            status_->setText(message);
            status_->setLimitLabelWidth(167.f, .28f, .18f);
        }
    }

    bool init() {
        if (!Popup::init(330.f, 222.f)) return false;
        m_bgSprite->setVisible(false);
        m_mainLayer->addChild(fill(panel, {330.f, 222.f}), -5);
        auto title = kind_ == DeviceKind::Webcam ? "Choose a webcam" :
            kind_ == DeviceKind::HeartRate ? "Choose a heart rate sensor" : "Choose a microphone";
        m_mainLayer->addChild(caption(title, {165.f, 198.f}, .43f, ink));
        for (size_t i = 0; i < rows_.size(); ++i) {
            auto content = CCNode::create();
            content->setContentSize({294.f, 24.f});
            auto background = fill(rail, content->getContentSize());
            auto name = CCLabelTTF::create(" ", "Segoe UI", 13.f);
            name->setAnchorPoint({0.f, .5f});
            name->setPosition({12.f, 12.f});
            content->addChild(background);
            content->addChild(name);
            auto button = Button::createWithNode(content, [this, i](auto) { choose(i); });
            button->setPosition({165.f, 168.f - 30.f * i});
            m_mainLayer->addChild(button);
            rows_[i] = {button, background, name};
        }
        prev_ = control({47.f, 18.f}, {58.f, 22.f}, "Prev", [this](auto) {
            if (page_ > 0) --page_;
            refresh(0);
        });
        next_ = control({283.f, 18.f}, {58.f, 22.f}, "Next", [this](auto) {
            if (scan_->done && (page_ + 1) * rows_.size() < scan_->devices.size()) ++page_;
            refresh(0);
        });
        status_ = caption("", {165.f, 18.f}, .28f, muted);
        m_mainLayer->addChild(prev_.button);
        m_mainLayer->addChild(next_.button);
        m_mainLayer->addChild(status_);
        scan_->devices.push_back({"", kind_ == DeviceKind::Webcam ? "Automatic webcam" :
            kind_ == DeviceKind::HeartRate ? "Auto-detect Bluetooth LE" : "Windows default"});
        try {
            std::thread([scan = scan_, kind = kind_] {
                try {
                    auto devices = kind == DeviceKind::Webcam ? dash::listCameras() :
                        kind == DeviceKind::HeartRate ? dash::listHeartRateSensors() : dash::listMicrophones();
                    std::ranges::move(devices, std::back_inserter(scan->devices));
                } catch (std::exception const& error) {
                    scan->error = error.what();
                    log::warn("{}", scan->error);
                }
                scan->done = true;
            }).detach();
        } catch (std::exception const& error) {
            scan_->error = error.what();
            scan_->done = true;
        }
        refresh(0);
        schedule(schedule_selector(DevicePicker::refresh), .10f);
        return true;
    }

    ~DevicePicker() override {
        if (open_ == this) open_ = nullptr;
    }

public:
    static void showPicker(DeviceKind kind) {
        if (open_) return;
        auto popup = new DevicePicker(kind);
        if (!popup->init()) {
            delete popup;
            return;
        }
        popup->autorelease();
        open_ = popup;
        popup->show();
    }

    static bool closeIfOpen() {
        if (!open_) return false;
        open_->onClose(nullptr);
        return true;
    }

    void onClose(CCObject* sender) override {
        open_ = nullptr;
        Popup::onClose(sender);
    }
};

class MicrophonePanel : public Popup {
    static inline MicrophonePanel* open_ = nullptr;
    Control choose_{}, test_{}, reset_{};
    SliderNode* volume_ = nullptr;
    Label* percentage_ = nullptr;
    Label* status_ = nullptr;
    CCLabelTTF* device_ = nullptr;
    CCLayerColor* level_ = nullptr;

    void refresh(float) {
        const bool idle = state == State::Idle;
        auto selected = microphoneDevice();
        setDeviceLabel(device_, selected.empty() ? "Windows default" :
            Mod::get()->getSavedValue<std::string>("microphone-name", "Selected microphone"), 198.f);
        const bool sameInput = micTest && micTest->device == selected;
        const bool testing = micTest && micTest->running;
        const bool stopping = testing && WaitForSingleObject(micTest->stop.get(), 0) == WAIT_OBJECT_0;
        const auto level = testing && sameInput && !stopping ? micTest->level.load() : 0.f;
        const auto db = 20.f * std::log10(std::max(.001f, level));
        level_->setContentSize({284.f * std::clamp((db + 60.f) / 60.f, 0.f, 1.f), 4.f});
        level_->setColor(db > -1.f ? coral : mint);
        std::string message = "Test plays through Windows default output.";
        auto color = muted;
        if (testing) {
            if (stopping) message = "Stopping test...";
            else if (!micTest->receiving) message = "Opening microphone and speaker...";
            else message = level > .001f ? fmt::format("Listening   {:.0f} dBFS", db) : "Listening   /   No signal";
            color = mint;
        } else if (sameInput && !micTest->error.empty()) {
            message = micTest->error;
            color = coral;
        } else if (sameInput && WaitForSingleObject(micTest->stop.get(), 0) != WAIT_OBJECT_0) {
            message = micTest->maxLevel > .005f ? "Microphone input detected" : "No audible microphone input";
            color = micTest->maxLevel > .005f ? mint : coral;
        }
        if (status_->getText() != message) {
            status_->setText(message);
            status_->setLimitLabelWidth(284.f, .29f, .19f);
        }
        status_->setColor(color);
        test_.text(testing ? "Stop test" : "Test mic");
        test_.style(testing, idle && !stopping);
        choose_.style(false, idle);
        reset_.style(false, idle);
        volume_->setEnabled(idle);
        auto gain = microphoneVolume();
        percentage_->setText(fmt::format("{}%", gain));
        if (std::abs(volume_->getValue() - gain) > .5f) volume_->setValue(static_cast<float>(gain));
    }

    bool init() {
        if (!Popup::init(328.f, 230.f)) return false;
        m_bgSprite->setVisible(false);
        m_mainLayer->addChild(fill(panel, {328.f, 230.f}), -5);
        m_mainLayer->addChild(caption("Mic settings", {164.f, 206.f}, .5f, ink));
        m_mainLayer->addChild(caption("Input device", {22.f, 174.f}, .32f, ink, true));
        device_ = CCLabelTTF::create(" ", "Segoe UI", 13.f);
        device_->setColor(muted);
        device_->setAnchorPoint({0.f, .5f});
        device_->setPosition({22.f, 152.f});
        m_mainLayer->addChild(device_);
        choose_ = control({267.f, 153.f}, {78.f, 23.f}, "Choose", [](auto) {
            if (state != State::Idle) return;
            stopMicTest();
            DevicePicker::showPicker(DeviceKind::Microphone);
        });
        m_mainLayer->addChild(choose_.button);
        m_mainLayer->addChild(caption("Microphone volume", {22.f, 122.f}, .32f, ink, true));
        percentage_ = caption("", {211.f, 122.f}, .32f, mint);
        m_mainLayer->addChild(percentage_);
        volume_ = SliderNode::create([this](auto, float value) {
            if (state != State::Idle) return;
            auto gain = static_cast<int64_t>(std::lround(value));
            if (microphoneVolume() != gain) Mod::get()->setSettingValue("mic-volume", gain);
            if (micTest && micTest->running) micTest->volume = static_cast<int>(gain);
            percentage_->setText(fmt::format("{}%", gain));
        });
        if (!volume_) return false;
        volume_->setMin(0.f);
        volume_->setMax(200.f);
        volume_->setSnapStep(1.f);
        volume_->setContentSize({196.f, 8.f});
        volume_->setPosition({120.f, 96.f});
        m_mainLayer->addChild(volume_);
        reset_ = control({267.f, 96.f}, {78.f, 22.f}, "Reset", [this](auto) { volume_->setValue(100.f); });
        m_mainLayer->addChild(reset_.button);
        m_mainLayer->addChild(fill(rail, {284.f, 4.f}, {22.f, 66.f}));
        level_ = fill({91, 240, 201, 255}, {0.f, 4.f}, {22.f, 66.f});
        m_mainLayer->addChild(level_);
        status_ = caption("", {22.f, 54.f}, .29f, muted, true);
        m_mainLayer->addChild(status_);
        test_ = control({266.f, 25.f}, {80.f, 23.f}, "Test mic", [this](auto) {
            if (state != State::Idle) return;
            toggleMicTest();
            refresh(0);
        });
        m_mainLayer->addChild(test_.button);
        m_mainLayer->addChild(caption("Use headphones to avoid feedback.", {22.f, 25.f}, .24f, muted, true));
        auto help = SettingHelp::attach(m_mainLayer, {328.f, 230.f});
        help->add(m_mainLayer, {138.f, 174.f}, "녹화와 테스트에 사용할 마이크입니다. Windows default는 시스템 기본 입력을 따릅니다.",
            "Microphone used for recording and testing. Windows default follows the system input.");
        help->add(m_mainLayer, {166.f, 122.f}, "100%는 입력 원래 크기입니다. 100%를 넘으면 크게 들리지만 소리가 잘릴 수 있습니다.",
            "100% uses the original input level. Higher gain can make the recording louder or clip.");
        help->add(m_mainLayer, {316.f, 25.f}, "최대 15초 동안 마이크 소리를 기본 스피커나 헤드폰으로 들려줍니다.",
            "Plays the microphone through the default output for up to 15 seconds.");
        refresh(0);
        schedule(schedule_selector(MicrophonePanel::refresh), .10f);
        return true;
    }

    ~MicrophonePanel() override {
        if (open_ == this) {
            stopMicTest();
            open_ = nullptr;
        }
    }

public:
    static void showPanel() {
        if (open_) return;
        auto popup = new MicrophonePanel;
        if (!popup->init()) {
            delete popup;
            return;
        }
        popup->autorelease();
        open_ = popup;
        popup->show();
    }

    static bool closeIfOpen() {
        if (DevicePicker::closeIfOpen()) return true;
        if (!open_) return false;
        open_->onClose(nullptr);
        return true;
    }

    void onClose(CCObject* sender) override {
        DevicePicker::closeIfOpen();
        stopMicTest();
        open_ = nullptr;
        Popup::onClose(sender);
    }
};

class OverlayEditor : public Popup {
    static inline OverlayEditor* open_ = nullptr;
    static constexpr CCPoint previewOrigin_{17.f, 113.f};
    static constexpr float previewWidth_ = 204.f;
    static constexpr float previewHeight_ = previewWidth_ * 9.f / 16.f;

    struct Range {
        SliderNode* slider = nullptr;
        TextInput* input = nullptr;
        Label* readout = nullptr;
        int* value = nullptr;
        std::string key;
        std::string unit;
    };

    DeviceKind kind_;
    dash::OverlayOptions settings_;
    std::array<Range, 5> ranges_{};
    CCDrawNode* preview_ = nullptr;
    CCSprite* badge_ = nullptr;
    Label* webcam_ = nullptr;
    TextInput* hex_ = nullptr;
    CCLayerColor* swatch_ = nullptr;
    Control font_{};
    std::optional<dash::HeartStyle> previewFont_;
    dash::OverlayRect activeRect_{};
    std::optional<CCPoint> dragOffset_;
    bool syncing_ = false;

    explicit OverlayEditor(DeviceKind kind) : kind_(kind), settings_(overlaySettings()) {}

    bool isCamera() const { return kind_ == DeviceKind::Webcam; }
    dash::OverlayTile& tile() { return isCamera() ? settings_.camera : settings_.heartRate; }
    uint32_t& color() { return isCamera() ? settings_.webcamStyle.borderRgb : settings_.heartStyle.textRgb; }
    std::string_view colorField() const { return isCamera() ? "border-color" : "text-color"; }

    void save(std::string_view key, int64_t value) {
        Mod::get()->setSavedValue(overlayKey(kind_, key), value);
    }

    static ccColor4F fillColor(uint32_t rgb) {
        return {((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, 1.f};
    }

    static ccColor3B swatchColor(uint32_t rgb) {
        return {static_cast<GLubyte>(rgb >> 16), static_cast<GLubyte>(rgb >> 8), static_cast<GLubyte>(rgb)};
    }

    void roundBox(dash::OverlayRect const& rect, float radius, uint32_t rgb) {
        if (rect.width <= 0.f || rect.height <= 0.f) return;
        const auto l = previewOrigin_.x + rect.x;
        const auto b = previewOrigin_.y + previewHeight_ - rect.y - rect.height;
        const auto r = l + rect.width;
        const auto t = b + rect.height;
        auto color = fillColor(rgb);
        if (radius < .01f) {
            std::array<CCPoint, 4> vertices{{{r, t}, {l, t}, {l, b}, {r, b}}};
            preview_->drawPolygon(vertices.data(), vertices.size(), color, 0, color);
            return;
        }
        const std::array centers{CCPoint{r - radius, t - radius}, CCPoint{l + radius, t - radius},
            CCPoint{l + radius, b + radius}, CCPoint{r - radius, b + radius}};
        std::array<CCPoint, 24> vertices;
        for (size_t corner = 0; corner < centers.size(); ++corner) {
            for (size_t step = 0; step < 6; ++step) {
                auto angle = (corner + step / 5.f) * 1.5707963268f;
                vertices[corner * 6 + step] = centers[corner] + CCPoint{std::cos(angle) * radius, std::sin(angle) * radius};
            }
        }
        preview_->drawPolygon(vertices.data(), vertices.size(), color, 0, color);
    }

    void updateBadge() {
        if (previewFont_ == settings_.heartStyle) return;
        auto picture = dash::heartRateBadge(142, settings_.heartStyle);
        for (auto& pixel : picture.pixels) {
            pixel = (pixel & 0xff00ff00) | ((pixel >> 16) & 0xff) | ((pixel & 0xff) << 16);
        }
        auto texture = new CCTexture2D;
        CCSize size{static_cast<float>(picture.width), static_cast<float>(picture.height)};
        if (texture->initWithData(picture.pixels.data(), kCCTexture2DPixelFormat_RGBA8888, picture.width, picture.height, size)) {
            badge_->setTexture(texture);
            badge_->setTextureRect({0.f, 0.f, size.width, size.height});
            badge_->setBlendFunc({GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA});
            previewFont_ = settings_.heartStyle;
        }
        texture->release();
    }

    void updatePreview() {
        preview_->clear();
        auto camera = dash::overlayLayout(previewWidth_, previewHeight_, settings_.camera, 4.f, 3.f);
        auto showCamera = isCamera() || settings_.camera.enabled;
        if (showCamera) {
            auto const& style = settings_.webcamStyle;
            auto radius = dash::webcamRadius(camera, style);
            auto border = dash::webcamBorderWidth(previewHeight_, camera, style);
            auto inner = camera;
            if (border > 0) {
                roundBox(camera, radius, style.borderRgb);
                inner = {camera.x + border, camera.y + border, camera.width - 2 * border, camera.height - 2 * border};
            }
            roundBox(inner, std::max(0.f, radius - border), 0x385560);
            webcam_->setPosition({previewOrigin_.x + camera.x + camera.width / 2,
                previewOrigin_.y + previewHeight_ - camera.y - camera.height / 2});
            webcam_->setLimitLabelWidth(camera.width - 2.f, .23f, .07f);
        }
        webcam_->setVisible(showCamera && camera.width >= 22.f);
        updateBadge();
        auto content = badge_->getContentSize();
        auto heart = dash::heartRateLayout(previewWidth_, previewHeight_, settings_.heartRate,
            std::max(1.f, content.width), std::max(1.f, content.height));
        badge_->setVisible(!isCamera() || settings_.heartRate.enabled);
        badge_->setPosition({previewOrigin_.x + heart.x, previewOrigin_.y + previewHeight_ - heart.y - heart.height});
        badge_->setScale(heart.width / std::max(1.f, content.width));
        activeRect_ = isCamera() ? camera : heart;
    }

    void syncRange(Range& range, bool syncInput = true) {
        syncing_ = true;
        auto value = *range.value;
        if (std::abs(range.slider->getValue() - value) >= .5f) range.slider->setValue(static_cast<float>(value));
        if (range.readout) range.readout->setText(fmt::format("{}{}", value, range.unit));
        if (range.input && syncInput) range.input->setString(fmt::format("{:.1f}", value / 10.f));
        syncing_ = false;
    }

    bool changeRange(Range& range, int value, bool syncInput = true) {
        if (value == *range.value) return false;
        *range.value = value;
        save(range.key, value);
        syncRange(range, syncInput);
        return true;
    }

    bool addRange(size_t index, std::string label, CCPoint heading, CCPoint track, float trackWidth,
        int& value, std::string key, int minimum, int maximum, std::string unit, bool numeric = false) {
        auto& range = ranges_[index];
        range.value = &value;
        range.key = std::move(key);
        range.unit = std::move(unit);
        m_mainLayer->addChild(caption(std::move(label), heading, .29f, ink, true));
        range.slider = SliderNode::create([this, index](auto, float value) {
            if (!syncing_ && changeRange(ranges_[index], static_cast<int>(std::lround(value)))) updatePreview();
        });
        if (!range.slider) return false;
        range.slider->setMin(static_cast<float>(minimum));
        range.slider->setMax(static_cast<float>(maximum));
        range.slider->setSnapStep(1.f);
        range.slider->setContentSize({trackWidth, 7.f});
        range.slider->setPosition(track);
        m_mainLayer->addChild(range.slider);
        if (numeric) {
            range.input = TextInput::create(CCSize{47.f, 16.f}, "0.0");
            if (!range.input) return false;
            range.input->setFontScale(.32f);
            range.input->setFilter("0123456789.");
            range.input->setMaxCharCount(5);
            range.input->setPosition({334.f, heading.y});
            range.input->setCallback([this, index](std::string const& text) {
                float number = 0.f;
                auto end = text.data() + text.size();
                auto parsed = std::from_chars(text.data(), end, number, std::chars_format::fixed);
                if (parsed.ec != std::errc{} || parsed.ptr != end) return;
                auto value = static_cast<int>(std::lround(std::clamp(number, 0.f, 100.f) * 10));
                if (changeRange(ranges_[index], value, false)) updatePreview();
            });
            range.input->setFocusCallback([this, index](TextInput::FocusState focus) {
                if (focus == TextInput::FocusState::Unfocused) syncRange(ranges_[index]);
            });
            m_mainLayer->addChild(range.input);
            m_mainLayer->addChild(caption("%", {366.f, heading.y}, .27f, muted));
        } else {
            range.readout = caption("", {349.f, heading.y}, .27f, mint);
            m_mainLayer->addChild(range.readout);
        }
        syncRange(range);
        return true;
    }

    void setColor(uint32_t rgb, bool syncText) {
        color() = rgb;
        save(colorField(), rgb);
        swatch_->setColor(swatchColor(rgb));
        if (syncText) hex_->setString(fmt::format("{:06X}", rgb));
        updatePreview();
    }

    void reset() {
        dash::OverlayOptions defaults;
        auto const& placement = isCamera() ? defaults.camera : defaults.heartRate;
        changeRange(ranges_[0], placement.position.x);
        changeRange(ranges_[1], placement.position.y);
        changeRange(ranges_[2], placement.widthPercent);
        if (isCamera()) {
            changeRange(ranges_[3], defaults.webcamStyle.borderPixels);
            changeRange(ranges_[4], defaults.webcamStyle.roundingPercent);
            setColor(defaults.webcamStyle.borderRgb, true);
        } else {
            changeRange(ranges_[3], defaults.heartStyle.sizePercent);
            settings_.heartStyle.font = defaults.heartStyle.font;
            save("font", settings_.heartStyle.font);
            font_.text(dash::heartFonts[settings_.heartStyle.font]);
            setColor(defaults.heartStyle.textRgb, true);
        }
    }

    bool init() {
        if (!Popup::init(392.f, 282.f)) return false;
        m_bgSprite->setVisible(false);
        m_mainLayer->addChild(fill(panel, {392.f, 282.f}), -5);
        m_mainLayer->addChild(caption(isCamera() ? "Webcam layout" : "Heart rate layout", {196.f, 257.f}, .48f, ink));
        m_mainLayer->addChild(fill(rail, {previewWidth_ + 2.f, previewHeight_ + 2.f}, previewOrigin_ - CCPoint{1.f, 1.f}));
        m_mainLayer->addChild(fill({12, 39, 50, 255}, {previewWidth_, previewHeight_}, previewOrigin_));
        m_mainLayer->addChild(caption("Drag overlay in 16:9 preview", {17.f, 102.f}, .24f, muted, true));
        preview_ = CCDrawNode::create();
        m_mainLayer->addChild(preview_);
        webcam_ = caption("Webcam", {}, .23f, ink);
        m_mainLayer->addChild(webcam_);
        badge_ = CCSprite::create();
        badge_->setAnchorPoint({0.f, 0.f});
        m_mainLayer->addChild(badge_);

        if (!addRange(0, "X position", {236.f, 229.f}, {303.f, 208.f}, 132.f, tile().position.x,
                "x", 0, dash::overlayPositionMax, "", true) ||
            !addRange(1, "Y position", {236.f, 190.f}, {303.f, 169.f}, 132.f, tile().position.y,
                "y", 0, dash::overlayPositionMax, "", true) ||
            !addRange(2, isCamera() ? "Width" : "Text scale", {236.f, 151.f}, {303.f, 130.f}, 132.f, tile().widthPercent,
                "size", dash::overlayWidthMin, dash::overlayWidthMax, "%")) return false;

        m_mainLayer->addChild(fill(rail, {358.f, 1.f}, {17.f, 93.f}));
        m_mainLayer->addChild(caption(isCamera() ? "Border color" : "Font color", {17.f, 79.f}, .29f, ink, true));
        swatch_ = fill({255, 255, 255, 255}, {12.f, 12.f}, {121.f, 73.f});
        swatch_->setColor(swatchColor(color()));
        m_mainLayer->addChild(swatch_);
        m_mainLayer->addChild(caption("#", {143.f, 79.f}, .29f, muted));
        hex_ = TextInput::create(CCSize{75.f, 17.f}, "RRGGBB");
        if (!hex_) return false;
        hex_->setPosition({189.f, 79.f});
        hex_->setFontScale(.31f);
        hex_->setFilter("0123456789abcdefABCDEF");
        hex_->setMaxCharCount(6);
        hex_->setString(fmt::format("{:06X}", color()));
        hex_->setCallback([this](std::string const& text) {
            if (text.size() != 6) return;
            uint32_t rgb = 0;
            auto parsed = std::from_chars(text.data(), text.data() + text.size(), rgb, 16);
            if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size()) setColor(rgb, false);
        });
        hex_->setFocusCallback([this](TextInput::FocusState focus) {
            if (focus == TextInput::FocusState::Unfocused) hex_->setString(fmt::format("{:06X}", color()));
        });
        m_mainLayer->addChild(hex_);
        constexpr std::array<uint32_t, 5> colors{0xf1f8f9, 0x5bf0c9, 0x6da9ff, 0xff6b76, 0xffcb6b};
        for (size_t i = 0; i < colors.size(); ++i) {
            auto chip = control({244.f + 28.f * i, 79.f}, {18.f, 15.f}, "",
                [this, rgb = colors[i]](auto) { setColor(rgb, true); });
            chip.bg->setColor(swatchColor(colors[i]));
            m_mainLayer->addChild(chip.button);
        }
        auto bottomRange = [&](size_t index, std::string name, float y, int& value, std::string key,
                               int min, int max, std::string suffix) {
            return addRange(index, std::move(name), {17.f, y}, {220.f, y}, 170.f,
                value, std::move(key), min, max, std::move(suffix));
        };
        if (isCamera()) {
            if (!bottomRange(3, "Border width", 55.f, settings_.webcamStyle.borderPixels, "border-width",
                    0, dash::webcamBorderMax, " px") ||
                !bottomRange(4, "Rounding", 34.f, settings_.webcamStyle.roundingPercent, "rounding",
                    0, dash::webcamRoundingMax, "%")) return false;
        } else {
            m_mainLayer->addChild(caption("Font family", {17.f, 55.f}, .29f, ink, true));
            font_ = control({220.f, 55.f}, {172.f, 18.f}, dash::heartFonts[settings_.heartStyle.font], [this](auto) {
                auto& font = settings_.heartStyle.font;
                font = (font + 1) % static_cast<int>(dash::heartFonts.size());
                save("font", font);
                font_.text(dash::heartFonts[font]);
                updatePreview();
            });
            m_mainLayer->addChild(font_.button);
            if (!bottomRange(3, "Font size", 34.f, settings_.heartStyle.sizePercent, "font-size",
                    dash::heartFontSizeMin, dash::heartFontSizeMax, "%")) return false;
        }
        auto reset = control({54.f, 13.f}, {74.f, 18.f}, "Reset", [this](auto) { this->reset(); });
        auto done = control({337.f, 13.f}, {76.f, 18.f}, "Done", [this](auto) { onClose(nullptr); });
        done.style(true, true);
        m_mainLayer->addChild(reset.button);
        m_mainLayer->addChild(done.button);
        auto help = SettingHelp::attach(m_mainLayer, {392.f, 282.f});
        help->add(m_mainLayer, {366.f, 229.f}, "가로 위치입니다. 0은 왼쪽, 100은 오른쪽입니다.",
            "Horizontal placement. 0 is the left edge and 100 is the right edge.");
        help->add(m_mainLayer, {366.f, 190.f}, "세로 위치입니다. 0은 위, 100은 아래입니다.",
            "Vertical placement. 0 is the top edge and 100 is the bottom edge.");
        help->add(m_mainLayer, {366.f, 151.f}, isCamera() ? "영상 너비에서 웹캠이 차지할 비율입니다."
                                                         : "영상에 표시되는 BPM 텍스트의 영역 크기입니다.",
            isCamera() ? "Percentage of the video width used by the webcam."
                       : "Controls the area used by the BPM text in the recording.");
        help->add(m_mainLayer, {106.f, 79.f}, "색상을 고르거나 6자리 RGB 색상 코드(RRGGBB)를 입력합니다.",
            "Choose a swatch or enter a six-digit RGB color code.");
        help->add(m_mainLayer, {118.f, 55.f}, isCamera() ? "테두리 두께입니다. 0은 테두리를 표시하지 않습니다."
                                                        : "BPM을 표시할 글꼴입니다.",
            isCamera() ? "Border thickness. At 0 the webcam border is hidden." : "Typeface used for the BPM text.");
        help->add(m_mainLayer, {118.f, 34.f}, isCamera() ? "숫자가 클수록 웹캠 모서리가 더 둥글게 보입니다."
                                                        : "BPM 글자 자체의 크기를 조절합니다.",
            isCamera() ? "Higher values round the webcam corners more." : "Adjusts the size of the BPM lettering.");
        updatePreview();
        return true;
    }

    CCPoint previewPoint(CCTouch* touch) {
        auto point = m_mainLayer->convertToNodeSpace(touch->getLocation()) - previewOrigin_;
        return {point.x, previewHeight_ - point.y};
    }

    ~OverlayEditor() override { if (open_ == this) open_ = nullptr; }

public:
    static void showEditor(DeviceKind kind) {
        if (open_) return;
        auto editor = new OverlayEditor(kind);
        if (!editor->init()) {
            delete editor;
            return;
        }
        editor->autorelease();
        open_ = editor;
        editor->show();
    }

    static bool closeIfOpen() {
        if (!open_) return false;
        open_->onClose(nullptr);
        return true;
    }

    void onClose(CCObject* sender) override {
        open_ = nullptr;
        Popup::onClose(sender);
    }

    bool ccTouchBegan(CCTouch* touch, CCEvent* event) override {
        auto point = previewPoint(touch);
        auto const& r = activeRect_;
        if (CCRect(r.x, r.y, r.width, r.height).containsPoint(point)) {
            dragOffset_ = point - CCPoint{r.x, r.y};
            return true;
        }
        return Popup::ccTouchBegan(touch, event);
    }

    void ccTouchMoved(CCTouch* touch, CCEvent* event) override {
        if (!dragOffset_) return Popup::ccTouchMoved(touch, event);
        auto point = previewPoint(touch) - *dragOffset_;
        auto position = dash::positionForOverlay(previewWidth_, previewHeight_, activeRect_, point.x, point.y);
        auto changedX = changeRange(ranges_[0], position.x);
        auto changedY = changeRange(ranges_[1], position.y);
        if (changedX || changedY) updatePreview();
    }

    void ccTouchEnded(CCTouch* touch, CCEvent* event) override {
        if (dragOffset_) dragOffset_.reset();
        else Popup::ccTouchEnded(touch, event);
    }

    void ccTouchCancelled(CCTouch* touch, CCEvent* event) override {
        if (dragOffset_) dragOffset_.reset();
        else Popup::ccTouchCancelled(touch, event);
    }
};

class CaptureStats : public Popup {
    static inline CaptureStats* open_ = nullptr;

    bool init(dash::Report const& recording) {
        if (!Popup::init(376.f, 230.f)) return false;
        m_bgSprite->setVisible(false);
        m_mainLayer->addChild(fill(panel, {376.f, 230.f}), -5);
        m_mainLayer->addChild(caption("Last recording", {188.f, 205.f}, .46f, ink));
        auto encoder = CCLabelTTF::create("", "Segoe UI", 13.f);
        encoder->setPosition({188.f, 183.f});
        setDeviceLabel(encoder, recording.encoderName, 324.f);
        encoder->setColor(muted);
        m_mainLayer->addChild(encoder);
        auto row = [&](char const* label, std::string value, float y) {
            m_mainLayer->addChild(caption(label, {24.f, y}, .32f, ink, true));
            auto result = caption(std::move(value), {351.f, y}, .33f, mint);
            result->setAnchorPoint({1.f, .5f});
            result->setLimitLabelWidth(162.f, .33f, .22f);
            m_mainLayer->addChild(result);
        };
        auto repeats = recording.encodedFrames - std::min(recording.encodedFrames, recording.capturedFrames);
        auto share = recording.encodedFrames ? repeats * 100.0 / recording.encodedFrames : 0.0;
        row("Output", fmt::format("{} x {} / {} FPS", recording.outputWidth, recording.outputHeight, recording.outputFps), 154.f);
        row("New frames", fmt::format("{} / {:.1f} per second", recording.capturedFrames,
            recording.seconds > 0 ? recording.capturedFrames / recording.seconds : 0.0), 129.f);
        row("Repeated frames", fmt::format("{} / {:.1f}%", repeats, share), 104.f);
        row("Buffer drops", std::to_string(recording.droppedFrames), 79.f);
        row("Merged captures", std::to_string(recording.coalescedFrames), 54.f);
        row("Save after stop", fmt::format("{} ms", recording.saveMilliseconds), 29.f);
        auto help = SettingHelp::attach(m_mainLayer, {376.f, 230.f});
        help->add(m_mainLayer, {177.f, 104.f}, "새 화면을 받지 못한 시점에 직전 화면을 사용한 횟수입니다.",
            "Times the last image was reused because no fresh capture was ready.");
        help->add(m_mainLayer, {177.f, 79.f}, "녹화 버퍼가 가득 차 새 화면을 복사하지 못한 횟수입니다.",
            "Fresh images skipped when the capture or encoder queue was full.");
        help->add(m_mainLayer, {177.f, 54.f}, "같은 출력 구간에 들어오거나 한번에 몰린 화면 중 최근 화면을 남긴 횟수입니다.",
            "Older source frames dropped in favor of a newer capture for the same slot or after a burst.");
        return true;
    }

    ~CaptureStats() override { if (open_ == this) open_ = nullptr; }

public:
    static void showPanel() {
        if (open_ || lastRecording.file.empty()) return;
        auto popup = new CaptureStats;
        if (!popup->init(lastRecording)) { delete popup; return; }
        popup->autorelease();
        open_ = popup;
        popup->show();
    }

    static bool closeIfOpen() {
        if (!open_) return false;
        open_->onClose(nullptr);
        return true;
    }

    void onClose(CCObject* sender) override {
        open_ = nullptr;
        Popup::onClose(sender);
    }
};

class CapturePanel : public Popup {
    enum class Page { Video, Audio, Overlays, Advanced };
    struct OverlayRow {
        Toggler* enabled = nullptr;
        Control device{}, edit{};
    };

    static inline CapturePanel* open_ = nullptr;
    Label* status_ = nullptr;
    CCLayerColor* progress_ = nullptr;
    SettingHelp* help_ = nullptr;
    Control resolution_{}, frameRate_{}, record_{}, folder_{}, encoder_{}, videoBitrate_{}, audioBitrate_{};
    Control videoTab_{}, audioTab_{}, overlaysTab_{}, advancedTab_{}, presets_{}, lastFile_{}, micSettings_{};
    Control compression_{}, keyframes_{}, timeLimit_{}, startDelay_{}, output_{}, stats_{};
    std::array<Control, 3> codec_{};
    OverlayRow webcam_{}, heartRate_{};
    CCNode* video_ = nullptr;
    CCNode* audio_ = nullptr;
    CCNode* overlays_ = nullptr;
    CCNode* advanced_ = nullptr;
    Toggler* mic_ = nullptr;
    Toggler* mixed_ = nullptr;
    Toggler* cursor_ = nullptr;
    Toggler* highlights_ = nullptr;
    Page page_ = Page::Video;
    std::string lastStatus_;

    void page(Page selected) {
        page_ = selected;
        if (selected != Page::Audio) stopMicTest();
        video_->setVisible(selected == Page::Video);
        audio_->setVisible(selected == Page::Audio);
        overlays_->setVisible(selected == Page::Overlays);
        advanced_->setVisible(selected == Page::Advanced);
        refresh(0);
    }

    void cycle(std::string_view key, std::span<char const* const> choices) {
        auto mod = Mod::get();
        auto old = mod->getSettingValue<std::string>(key);
        auto it = std::find(choices.begin(), choices.end(), old);
        auto index = it == choices.end() ? 0 : (static_cast<size_t>(it - choices.begin()) + 1) % choices.size();
        mod->setSettingValue(key, std::string(choices[index]));
        lastRecordingError.clear();
        refresh(0);
    }

    void chooseCodec(std::string selected) {
        auto mod = Mod::get();
        mod->setSettingValue("codec", selected);
        if (selected != "H.264" && mod->getSettingValue<std::string>("encoder") == "CPU") {
            mod->setSettingValue("encoder", std::string("Auto"));
        }
        lastRecordingError.clear();
        refresh(0);
    }

    void setQuality(int height, int fps) {
        Mod::get()->setSettingValue("quality", fmt::format("{}p{}", height, fps));
        lastRecordingError.clear();
        refresh(0);
    }

    OverlayRow addOverlay(DeviceKind kind, float y) {
        const bool camera = kind == DeviceKind::Webcam;
        overlays_->addChild(caption(camera ? "Webcam" : "Heart rate (BLE)", {25.f, y}, .35f, ink, true));
        help_->add(overlays_, {159.f, y},
            camera ? "웹캠을 영상 위에 올립니다. Choose device로 카메라를 선택하세요."
                   : "블루투스 심박 센서의 BPM을 표시합니다. Choose device에서 연결할 센서를 고르세요.",
            camera ? "Adds a webcam overlay. Use Choose device to select the camera."
                   : "Shows BPM from a Bluetooth LE sensor. Use Choose device to select the sensor.");
        auto enabled = Toggler::createWithStandardSprites(.66f, [camera](auto, bool value) {
            Mod::get()->setSavedValue(camera ? "webcam-enabled" : "heart-rate-enabled", value);
        });
        enabled->setPosition({338.f, y});
        overlays_->addChild(enabled);
        auto device = control({249.f, y}, {123.f, 21.f}, "Choose device", [kind](auto) {
            if (state == State::Idle) DevicePicker::showPicker(kind);
        });
        overlays_->addChild(caption("Position and style", {25.f, y - 25.f}, .27f, muted, true));
        help_->add(overlays_, {159.f, y - 25.f}, "미리보기에서 위치, 크기와 글꼴 또는 테두리 스타일을 편집합니다.",
            "Adjust placement, size, and font or border settings in the preview.");
        auto edit = control({265.f, y - 25.f}, {171.f, 21.f}, "Edit layout  >", [kind](auto) {
            if (state == State::Idle) OverlayEditor::showEditor(kind);
        });
        overlays_->addChild(device.button);
        overlays_->addChild(edit.button);
        return {enabled, device, edit};
    }

    void refreshOverlay(OverlayRow const& row, DeviceKind kind, bool editable) {
        row.enabled->setToggled(Mod::get()->getSavedValue<bool>(overlayKey(kind, "enabled")));
        if (row.enabled->isEnabled() != editable) row.enabled->setEnabled(editable);
        row.device.style(false, editable);
        row.edit.style(false, editable);
    }

    void refresh(float) {
        auto mod = Mod::get();
        auto quality = currentQuality();
        auto microphone = mod->getSettingValue<bool>("microphone");
        auto idle = state == State::Idle;
        auto videoEnabled = idle && page_ == Page::Video;
        auto audioEnabled = idle && page_ == Page::Audio;
        auto overlaysEnabled = idle && page_ == Page::Overlays;
        auto advancedEnabled = idle && page_ == Page::Advanced;
        cursor_->setToggled(mod->getSettingValue<bool>("capture-cursor"));
        if (cursor_->isEnabled() != overlaysEnabled) cursor_->setEnabled(overlaysEnabled);
        auto currentCodec = mod->getSettingValue<std::string>("codec");
        videoTab_.style(page_ == Page::Video, true);
        audioTab_.style(page_ == Page::Audio, true);
        overlaysTab_.style(page_ == Page::Overlays, true);
        advancedTab_.style(page_ == Page::Advanced, true);
        presets_.style(false, idle);
        lastFile_.style(false, idle && !lastRecording.file.empty());
        stats_.style(false, !lastRecording.file.empty());
        resolution_.text(fmt::format("{}p  >", quality.height));
        resolution_.style(false, videoEnabled);
        frameRate_.text(fmt::format("{} FPS  >", quality.fps));
        frameRate_.style(false, videoEnabled);
        refreshOverlay(webcam_, DeviceKind::Webcam, overlaysEnabled);
        refreshOverlay(heartRate_, DeviceKind::HeartRate, overlaysEnabled);
        for (size_t i = 0; i < codec_.size(); ++i) codec_[i].style(currentCodec == dash::codecs[i], videoEnabled);
        encoder_.text(mod->getSettingValue<std::string>("encoder") + "  >");
        encoder_.style(false, videoEnabled);
        auto bitrate = mod->getSettingValue<std::string>("video-mbps");
        videoBitrate_.text((bitrate == "Auto" ? bitrate : bitrate + " Mbps") + "  >");
        videoBitrate_.style(false, videoEnabled);
        compression_.text(bitrate == "Auto" ? mod->getSettingValue<std::string>("compression") + "  >" : "Set video bitrate to Auto");
        compression_.style(false, advancedEnabled && bitrate == "Auto");
        auto keyframes = mod->getSettingValue<std::string>("keyframe-seconds");
        keyframes_.text((keyframes == "Auto" ? keyframes : keyframes + " sec") + "  >");
        keyframes_.style(false, advancedEnabled);
        auto limit = mod->getSettingValue<std::string>("record-limit");
        timeLimit_.text((limit == "Off" ? limit : limit + " min") + "  >");
        timeLimit_.style(false, advancedEnabled);
        auto delay = mod->getSettingValue<std::string>("start-delay");
        startDelay_.text((delay == "Off" ? delay : delay + " sec") + "  >");
        startDelay_.style(false, advancedEnabled);
        highlights_->setToggled(mod->getSettingValue<bool>("highlight-markers"));
        if (highlights_->isEnabled() != advancedEnabled) highlights_->setEnabled(advancedEnabled);
        output_.style(false, advancedEnabled);
        audioBitrate_.text(mod->getSettingValue<std::string>("audio-kbps") + " kbps  >");
        audioBitrate_.style(false, audioEnabled);
        mic_->setToggled(microphone);
        if (mic_->isEnabled() != audioEnabled) mic_->setEnabled(audioEnabled);
        mixed_->setToggled(microphone && mod->getSettingValue<bool>("mix-copy"));
        if (mixed_->isEnabled() != (audioEnabled && microphone)) mixed_->setEnabled(audioEnabled && microphone);

        micSettings_.style(false, audioEnabled);

        std::string message;
        auto color = mint;
        auto percent = downloadProgress.load();
        progress_->setVisible(setup == Setup::Working && percent >= 0);
        if (percent >= 0) progress_->setContentSize({3.16f * percent, 3.f});
        if (setup == Setup::Idle) {
            message = "Preparing FFmpeg...";
        } else if (setup == Setup::Working) {
            if (percent >= 0) message = fmt::format("Downloading FFmpeg  {}%", percent);
            else message = percent == -2 ? "Installing FFmpeg..." : "Checking FFmpeg...";
        } else if (setup == Setup::Failed) {
            message = setupError;
            color = coral;
        } else if (state == State::Starting) {
            auto remaining = std::max<int64_t>(0, countdownDeadline - dash::clock100ns());
            message = remaining ? fmt::format("Recording in {} sec", (remaining + 9'999'999) / 10'000'000)
                                : "Starting capture...";
        } else if (state == State::Recording) {
            auto seconds = captureSession ? captureSession->elapsed(dash::clock100ns()) / 10'000'000 : 0;
            message = "REC " + elapsedTime(seconds);
            if (markedHighlights) message += fmt::format("  /  {} markers", markedHighlights);
            message += "  /  " + activeEncoder;
            color = coral;
        } else if (state == State::Saving) {
            message = "Saving MP4...";
        } else if (!lastRecordingError.empty()) {
            message = lastRecordingError;
            color = coral;
        } else if (!lastRecording.file.empty()) {
            message = fmt::format("Last MP4  /  {} FPS  /  {}  /  {:.1f} MiB", lastRecording.outputFps,
                elapsedTime(static_cast<int64_t>(lastRecording.seconds)),
                lastRecording.bytes / (1024.0 * 1024.0));
        } else {
            message = "Ready to record";
        }
        if (message != lastStatus_) {
            lastStatus_ = message;
            status_->setText(message);
            status_->setLimitLabelWidth(316.f, .34f, .21f);
        }
        status_->setColor(color);

        auto canClick = setup == Setup::Failed || (setup == Setup::Ready && state != State::Saving);
        auto action = setup == Setup::Failed ? "Retry setup" : setup != Setup::Ready ? "Setting up..."
            : state == State::Saving ? "Saving..."
            : idle ? "Start recording" : countdownDeadline ? "Cancel countdown" : "Stop recording";
        record_.text(action);
        record_.style(true, canClick);
        folder_.style(false, true);
    }

    void action() {
        if (setup == Setup::Failed) {
            beginSetup();
            refresh(0);
        } else if (state == State::Idle && setup == Setup::Ready) {
            geode::queueInMainThread([] { toggle(); });
            onClose(nullptr);
        } else {
            toggle();
            refresh(0);
        }
    }

    bool init() {
        if (!Popup::init(376.f, 278.f)) return false;
        m_bgSprite->setVisible(false);
        m_mainLayer->addChild(fill(panel, {376.f, 278.f}), -5);
        m_mainLayer->addChild(fill({26, 111, 109, 255}, {376.f, 2.f}, {0.f, 276.f}), -4);

        auto icon = createModLogo(Mod::get());
        if (icon && icon->getContentSize().width > 0) {
            icon->setScale(32.f / icon->getContentSize().width);
            icon->setPosition({41.f, 247.f});
            m_mainLayer->addChild(icon);
        }
        m_mainLayer->addChild(caption("Dash Capture", {63.f, 248.f}, .58f, ink, true));
        stats_ = control({309.f, 249.f}, {83.f, 22.f}, "Stats", [](auto) { CaptureStats::showPanel(); });
        m_mainLayer->addChild(stats_.button);
        m_mainLayer->addChild(caption("F9 RECORD  /  F10 PANEL", {25.f, 224.f}, .235f, muted, true));
        lastFile_ = control({286.f, 224.f}, {129.f, 21.f}, "Play last MP4", [](auto) {
            if (state != State::Idle || lastRecording.file.empty()) return;
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", lastRecording.file.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
                notify("Could not open the last recording.", NotificationIcon::Error);
            }
        });
        m_mainLayer->addChild(lastFile_.button);
        status_ = caption("", {25.f, 205.f}, .34f, mint, true);
        m_mainLayer->addChild(status_);
        m_mainLayer->addChild(fill(rail, {316.f, 3.f}, {25.f, 192.f}));
        progress_ = fill({91, 240, 201, 255}, {0.f, 3.f}, {25.f, 192.f});
        m_mainLayer->addChild(progress_);
        video_ = CCNode::create();
        audio_ = CCNode::create();
        overlays_ = CCNode::create();
        advanced_ = CCNode::create();
        m_mainLayer->addChild(video_);
        m_mainLayer->addChild(audio_);
        m_mainLayer->addChild(overlays_);
        m_mainLayer->addChild(advanced_);
        help_ = SettingHelp::attach(m_mainLayer, {376.f, 278.f});
        videoTab_ = control({51.f, 172.f}, {52.f, 23.f}, "Video", [this](auto) { page(Page::Video); });
        audioTab_ = control({107.f, 172.f}, {52.f, 23.f}, "Audio", [this](auto) { page(Page::Audio); });
        overlaysTab_ = control({172.f, 172.f}, {70.f, 23.f}, "Overlays", [this](auto) { page(Page::Overlays); });
        advancedTab_ = control({251.f, 172.f}, {80.f, 23.f}, "Advanced", [this](auto) { page(Page::Advanced); });
        presets_ = control({323.f, 172.f}, {56.f, 23.f}, "Presets", [](auto) { PresetPanel::showPanel(); });
        record_ = control({108.f, 16.f}, {166.f, 25.f}, "Start recording", [this](auto) { action(); });
        folder_ = control({279.f, 16.f}, {144.f, 25.f}, "Open recordings", [](auto) { openFolder(); });
        for (auto* button : {videoTab_.button, audioTab_.button, overlaysTab_.button, advancedTab_.button,
                             presets_.button, record_.button, folder_.button}) {
            m_mainLayer->addChild(button);
        }
        webcam_ = addOverlay(DeviceKind::Webcam, 144.f);
        heartRate_ = addOverlay(DeviceKind::HeartRate, 94.f);
        overlays_->addChild(caption("Show cursor outside levels", {25.f, 44.f}, .34f, ink, true));
        cursor_ = Toggler::createWithStandardSprites(.66f, [](auto, bool value) {
            Mod::get()->setSettingValue("capture-cursor", value);
        });
        cursor_->setPosition({338.f, 44.f});
        overlays_->addChild(cursor_);
        help_->add(overlays_, {211.f, 44.f}, "메뉴의 마우스 커서를 녹화에 표시합니다. 레벨에서는 커서가 숨겨집니다.",
            "Shows the mouse pointer in menus. The pointer stays hidden during levels.");

        video_->addChild(caption("Resolution", {25.f, 144.f}, .35f, ink, true));
        video_->addChild(caption("Frame rate", {25.f, 119.f}, .35f, ink, true));
        video_->addChild(caption("Video codec", {25.f, 94.f}, .35f, ink, true));
        video_->addChild(caption("Encoder", {25.f, 69.f}, .35f, ink, true));
        video_->addChild(caption("Video bitrate", {25.f, 44.f}, .35f, ink, true));
        help_->add(video_, {142.f, 144.f}, "영상의 최대 높이입니다. 크게 설정하면 더 선명하고 GPU와 디스크 사용량이 늘어납니다.",
            "Maximum video height. Higher values retain detail and use more GPU time and disk space.");
        help_->add(video_, {142.f, 119.f}, "저장 영상의 고정 FPS입니다. 60은 선명한 움직임과 부하의 균형입니다. CPU 경로는 낮은 FPS를 택할 수 있습니다.",
            "Sets a fixed playback rate. 60 FPS balances motion and load. CPU encoding can select a lower rate.");
        help_->add(video_, {142.f, 94.f}, "H.264는 호환성이 좋고, HEVC와 AV1은 지원 GPU에서 같은 용량으로 더 높은 화질을 낼 수 있습니다.",
            "H.264 plays on more devices. HEVC and AV1 can retain more detail at the same size on supported GPUs.");
        help_->add(video_, {142.f, 69.f}, "영상을 압축하는 장치입니다. Auto는 사용 가능한 별도 GPU를 우선 사용합니다.",
            "Chooses the device that compresses video. Auto prefers a compatible GPU separate from the game.");
        help_->add(video_, {142.f, 44.f}, "1초에 사용하는 영상 데이터입니다. Auto는 장면에 맞춰 조절하고 높은 값은 용량을 늘립니다.",
            "Video data per second. Auto varies it by scene. Higher manual values generally make larger files.");
        resolution_ = control({267.f, 144.f}, {169.f, 21.f}, "1080p  >", [this](auto) {
            auto quality = currentQuality();
            setQuality(nextChoice(resolutions, quality.height), quality.fps);
        });
        frameRate_ = control({267.f, 119.f}, {169.f, 21.f}, "60 FPS  >", [this](auto) {
            auto quality = currentQuality();
            setQuality(quality.height, nextChoice(frameRates, quality.fps));
        });
        for (size_t i = 0; i < codec_.size(); ++i) {
            codec_[i] = control({187.f + 66.f * i, 94.f}, {64.f, 21.f}, dash::codecs[i],
                [this, i](auto) { chooseCodec(dash::codecs[i]); });
            video_->addChild(codec_[i].button);
        }
        encoder_ = control({267.f, 69.f}, {169.f, 21.f}, "Auto  >", [this](auto) {
            auto choices = std::span(dash::encoders);
            cycle("encoder", Mod::get()->getSettingValue<std::string>("codec") == "H.264"
                ? std::span<char const* const>(choices) : choices.first(4));
        });
        videoBitrate_ = control({267.f, 44.f}, {169.f, 21.f}, "Auto  >", [this](auto) { cycle("video-mbps", dash::videoRates); });
        for (auto* button : {resolution_.button, frameRate_.button, encoder_.button, videoBitrate_.button}) {
            video_->addChild(button);
        }

        audio_->addChild(caption("Microphone track", {25.f, 144.f}, .35f, ink, true));
        audio_->addChild(caption("Save a mixed copy", {25.f, 119.f}, .35f, ink, true));
        audio_->addChild(caption("AAC bitrate / track", {25.f, 94.f}, .35f, ink, true));
        mic_ = Toggler::createWithStandardSprites(.66f, [this](auto, bool value) {
            Mod::get()->setSettingValue("microphone", value);
            refresh(0);
        });
        mic_->setPosition({338.f, 144.f});
        audio_->addChild(mic_);
        mixed_ = Toggler::createWithStandardSprites(.66f, [](auto, bool value) {
            Mod::get()->setSettingValue("mix-copy", value);
        });
        mixed_->setPosition({338.f, 119.f});
        audio_->addChild(mixed_);
        audioBitrate_ = control({267.f, 94.f}, {169.f, 21.f}, "160 kbps  >", [this](auto) { cycle("audio-kbps", dash::audioRates); });
        audio_->addChild(audioBitrate_.button);
        audio_->addChild(caption("Mic settings", {25.f, 63.f}, .35f, ink, true));
        help_->add(audio_, {165.f, 144.f}, "마이크 소리를 게임 소리와 별도 트랙에 저장합니다.",
            "Records your microphone as a separate audio track for editing.");
        help_->add(audio_, {165.f, 119.f}, "두 소리가 합쳐진 공유용 MP4도 저장합니다. 파일 하나가 추가됩니다.",
            "Also saves a shareable MP4 with the two audio sources mixed. Uses extra disk space.");
        help_->add(audio_, {165.f, 94.f}, "오디오 트랙 하나당 비트레이트입니다. 높은 값은 소리를 더 세밀하게 보존합니다.",
            "Data rate for each audio track. Higher values can preserve more audio detail.");
        help_->add(audio_, {165.f, 63.f}, "입력 장치와 마이크 음량을 설정하고 스피커로 소리를 테스트합니다.",
            "Choose the input, adjust microphone gain, and listen to a live test.");
        micSettings_ = control({267.f, 63.f}, {169.f, 22.f}, "Configure  >", [](auto) {
            if (state == State::Idle) MicrophonePanel::showPanel();
        });
        audio_->addChild(micSettings_.button);

        auto advancedChoice = [&](char const* label, float y, std::string_view key, std::span<char const* const> choices) {
            advanced_->addChild(caption(label, {25.f, y}, .34f, ink, true));
            auto button = control({267.f, y}, {169.f, 18.f}, "", [this, key, choices](auto) { cycle(key, choices); });
            advanced_->addChild(button.button);
            return button;
        };
        compression_ = advancedChoice("Auto bitrate quality", 146.f, "compression", dash::compressionModes);
        keyframes_ = advancedChoice("Keyframe interval", 125.f, "keyframe-seconds", dash::keyframeIntervals);
        timeLimit_ = advancedChoice("Auto-stop after", 104.f, "record-limit", dash::timeLimits);
        startDelay_ = advancedChoice("Start countdown", 83.f, "start-delay", dash::startDelays);
        advanced_->addChild(caption("Highlight markers", {25.f, 62.f}, .34f, ink, true));
        highlights_ = Toggler::createWithStandardSprites(.66f, [](auto, bool value) {
            Mod::get()->setSettingValue("highlight-markers", value);
        });
        highlights_->setPosition({338.f, 62.f});
        advanced_->addChild(highlights_);
        advanced_->addChild(caption("Recording folder", {25.f, 41.f}, .34f, ink, true));
        output_ = control({267.f, 41.f}, {169.f, 18.f}, "Configure  >", [](auto) { OutputPanel::showPanel(); });
        advanced_->addChild(output_.button);
        help_->add(advanced_, {166.f, 146.f}, "Auto 비트레이트의 용량과 화질 균형을 고릅니다. 수동 비트레이트에는 적용되지 않습니다.",
            "Balances file size and detail for Auto bitrate. Manual bitrate uses its selected value.");
        help_->add(advanced_, {166.f, 125.f}, "짧을수록 영상 탐색이 편하지만 용량이 늘 수 있습니다. Auto는 인코더에 맞는 값을 사용합니다.",
            "Shorter intervals improve seeking and can increase file size. Auto selects an interval for the encoder.");
        help_->add(advanced_, {166.f, 104.f}, "설정한 시간이 지나면 자동으로 녹화를 종료하고 MP4를 저장합니다.",
            "Stops the capture and saves the MP4 when the selected time limit is reached.");
        help_->add(advanced_, {166.f, 83.f}, "녹화 전에 선택한 초만큼 기다립니다. 기다리는 동안 F9를 다시 누르면 취소됩니다.",
            "Waits the selected number of seconds before recording. Press the record key again to cancel.");
        help_->add(advanced_, {166.f, 62.f}, "녹화 중 기본 단축키 F8을 눌러 시점을 기록합니다. MP4 옆 SRT로 저장됩니다.",
            "Press F8 during recording to mark a timestamp. Hotkey markers are saved in an SRT beside the MP4.");
        help_->add(advanced_, {166.f, 41.f}, "MP4와 마커 파일을 저장할 Windows 폴더입니다.",
            "Windows folder for your MP4 recordings and marker files.");

        page(Page::Video);
        schedule(schedule_selector(CapturePanel::refresh), .10f);
        return true;
    }

    ~CapturePanel() override {
        if (open_ == this) {
            stopMicTest();
            open_ = nullptr;
        }
    }
public:
    static void showPanel() {
        if (open_) return;
        auto popup = new CapturePanel;
        if (!popup->init()) {
            delete popup;
            return;
        }
        popup->autorelease();
        open_ = popup;
        popup->show();
    }

    static void togglePanel() {
        if (CaptureStats::closeIfOpen() || PresetPanel::closeIfOpen() || OutputPanel::closeIfOpen()) return;
        if (OverlayEditor::closeIfOpen()) return;
        if (MicrophonePanel::closeIfOpen()) return;
        if (open_) open_->onClose(nullptr);
        else showPanel();
    }

    void onClose(CCObject* sender) override {
        CaptureStats::closeIfOpen();
        PresetPanel::closeIfOpen();
        OutputPanel::closeIfOpen();
        OverlayEditor::closeIfOpen();
        while (MicrophonePanel::closeIfOpen()) {}
        stopMicTest();
        open_ = nullptr;
        Popup::onClose(sender);
    }
};

}

class $modify(CapturePlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        trackedLevel = this;
        levelActive.store(true, std::memory_order_relaxed);
        return true;
    }

    void onExit() {
        PlayLayer::onExit();
        if (trackedLevel == this) {
            trackedLevel = nullptr;
            levelActive.store(false, std::memory_order_relaxed);
        }
    }
};

class $modify(CaptureMenu, MenuLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriorityAfterPost("MenuLayer::init", "geode.loader");
    }

    bool init() {
        if (!MenuLayer::init()) return false;
        auto menu = typeinfo_cast<CCMenu*>(getChildByID("bottom-menu"));
        auto icon = createModLogo(Mod::get());
        if (!menu || !icon || icon->getContentSize().width <= 0) return true;
        icon->setScale(35.f / icon->getContentSize().width);
        auto button = CCMenuItemExt::createSpriteExtra(icon, [](auto*) { CapturePanel::showPanel(); });
        button->setID("dashcapture.recorder/panel-button");
        menu->addChild(button);
        menu->updateLayout();
        return true;
    }
};

$on_mod(Loaded) {
    geode::queueInMainThread([] { beginSetup(); });
    listenForKeybindSettingPresses("toggle", [](geode::Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) toggle();
    });
    listenForKeybindSettingPresses("panel", [](geode::Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) CapturePanel::togglePanel();
    });
    listenForKeybindSettingPresses("mark", [](geode::Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) markHighlight();
    });
    geode::ButtonSettingPressedEventV3(Mod::get(), "action").listen([](std::string_view button) {
        if (button == "panel") CapturePanel::showPanel();
    }).leak();
}
