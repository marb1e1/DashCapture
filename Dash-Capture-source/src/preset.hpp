#pragma once

#include <matjson.hpp>

#include <array>
#include <filesystem>
#include <span>

namespace dash {

inline constexpr std::array resolutions{360, 480, 540, 720, 900, 1080, 1440, 2160};
inline constexpr std::array frameRates{24, 30, 48, 60, 90, 120};
inline constexpr std::array codecs{"H.264", "HEVC", "AV1"};
inline constexpr std::array encoders{"Auto", "NVIDIA NVENC", "Intel Quick Sync", "AMD AMF", "CPU"};
inline constexpr std::array videoRates{"Auto", "3", "6", "10", "16", "24", "32", "48", "64", "96"};
inline constexpr std::array audioRates{"96", "160", "256", "320"};
inline constexpr std::array compressionModes{"Balanced", "Smaller files", "More detail"};
inline constexpr std::array keyframeIntervals{"Auto", "1", "2", "4"};
inline constexpr std::array timeLimits{"Off", "1", "5", "15", "30", "60"};
inline constexpr std::array startDelays{"Off", "3", "5", "10"};

struct PresetChoice {
    std::string_view key;
    std::span<char const* const> choices;
    std::string_view defaultValue;
    bool missingUsesDefault = false;
};
inline constexpr std::array presetChoices{
    PresetChoice{"codec", codecs, "H.264"}, PresetChoice{"encoder", encoders, "Auto"},
    PresetChoice{"video-mbps", videoRates, "Auto"}, PresetChoice{"audio-kbps", audioRates, "160"},
    PresetChoice{"compression", compressionModes, "Balanced"}, PresetChoice{"keyframe-seconds", keyframeIntervals, "Auto"},
    PresetChoice{"record-limit", timeLimits, "Off"}, PresetChoice{"start-delay", startDelays, "Off", true}
};
inline constexpr std::array presetToggles{"capture-cursor", "microphone", "mix-copy", "highlight-markers"};
inline constexpr std::array presetOverlayToggles{"webcam-enabled", "heart-rate-enabled"};
struct PresetNumber { std::string_view key; int low, high; };
std::span<PresetNumber const> presetOverlayNumbers();

inline constexpr size_t presetLibraryLimit = 32;
matjson::Value makePreset(std::string name, matjson::Value settings);
matjson::Value validatePreset(matjson::Value const& value);
matjson::Value importPreset(std::filesystem::path const& path);
void exportPreset(std::filesystem::path path, matjson::Value const& value);

}
