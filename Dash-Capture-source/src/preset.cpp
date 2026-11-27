#include "preset.hpp"
#include "overlay.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>

namespace dash {
namespace {

constexpr std::string_view format = "dashcapture-preset";
constexpr size_t maxPresetBytes = 64 * 1024;

[[noreturn]] void invalid(std::string_view key) {
    throw std::runtime_error(std::format("Invalid preset field: {}.", key));
}

std::string stringField(matjson::Value const& json, std::string_view key) {
    auto field = json.get<std::string>(key);
    if (!field) invalid(key);
    return std::move(field).unwrap();
}

int numberField(matjson::Value const& json, PresetNumber const& field) {
    auto value = json.get(field.key);
    if (!value || !(value.unwrap().isExactlyInt() || value.unwrap().isExactlyUInt())) invalid(field.key);
    auto number = value.unwrap().asInt();
    if (!number || number.unwrap() < field.low || number.unwrap() > field.high) invalid(field.key);
    return static_cast<int>(number.unwrap());
}

bool validQuality(std::string const& quality) {
    auto p = quality.find('p');
    if (p == quality.npos || p == 0 || p + 1 == quality.size()) return false;
    int height = 0, fps = 0;
    auto start = quality.data(), end = start + quality.size();
    auto parsedHeight = std::from_chars(start, start + p, height);
    auto parsedFps = std::from_chars(start + p + 1, end, fps);
    return parsedHeight.ec == std::errc{} && parsedFps.ec == std::errc{} &&
        parsedHeight.ptr == start + p && parsedFps.ptr == end &&
        std::ranges::find(resolutions, height) != resolutions.end() &&
        std::ranges::find(frameRates, fps) != frameRates.end() &&
        quality == std::format("{}p{}", height, fps);
}

}

std::span<PresetNumber const> presetOverlayNumbers() {
    static constexpr PresetNumber fields[]{
        {"webcam-x", 0, overlayPositionMax}, {"webcam-y", 0, overlayPositionMax},
        {"webcam-size", overlayWidthMin, overlayWidthMax},
        {"webcam-border-color", 0, 0xffffff}, {"webcam-border-width", 0, webcamBorderMax},
        {"webcam-rounding", 0, webcamRoundingMax},
        {"heart-rate-x", 0, overlayPositionMax}, {"heart-rate-y", 0, overlayPositionMax},
        {"heart-rate-size", overlayWidthMin, overlayWidthMax},
        {"heart-rate-font", 0, static_cast<int>(heartFonts.size()) - 1},
        {"heart-rate-font-size", heartFontSizeMin, heartFontSizeMax}, {"heart-rate-text-color", 0, 0xffffff}
    };
    return fields;
}

matjson::Value makePreset(std::string name, matjson::Value settings) {
    return validatePreset(matjson::makeObject({
        {"format", format}, {"version", 1}, {"name", std::move(name)}, {"settings", std::move(settings)}
    }));
}

matjson::Value validatePreset(matjson::Value const& value) {
    if (stringField(value, "format") != format) throw std::runtime_error("This is not a Dash Capture preset.");
    numberField(value, {"version", 1, 1});
    auto name = stringField(value, "name");
    auto first = name.find_first_not_of(' ');
    if (first == name.npos || name.size() > 96 ||
        std::ranges::any_of(name, [](unsigned char c) { return c < 32 || c == 127; }) ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0)) {
        throw std::runtime_error("Enter a preset name between 1 and 96 UTF-8 bytes.");
    }
    name = name.substr(first, name.find_last_not_of(' ') - first + 1);
    auto const& settings = value["settings"];
    if (!settings.isObject()) invalid("settings");
    matjson::Value clean = matjson::Value::object();
    auto quality = stringField(settings, "quality");
    if (!validQuality(quality)) invalid("quality");
    clean.set("quality", std::move(quality));
    for (auto const& field : presetChoices) {
        auto choice = field.missingUsesDefault && !settings.contains(field.key)
            ? std::string(field.defaultValue) : stringField(settings, field.key);
        if (std::ranges::find(field.choices, choice) == field.choices.end()) invalid(field.key);
        clean.set(field.key, std::move(choice));
    }
    if (clean["codec"].asString().unwrap() != "H.264" && clean["encoder"].asString().unwrap() == "CPU") invalid("encoder");
    auto copyToggle = [&](std::string_view key) {
        auto field = settings.get<bool>(key);
        if (!field) invalid(key);
        clean.set(key, field.unwrap());
    };
    for (auto key : presetToggles) copyToggle(key);
    for (auto key : presetOverlayToggles) copyToggle(key);
    clean.set("mic-volume", numberField(settings, {"mic-volume", 0, 200}));
    for (auto const& field : presetOverlayNumbers()) clean.set(field.key, numberField(settings, field));
    return matjson::makeObject({{"format", format}, {"version", 1}, {"name", std::move(name)}, {"settings", std::move(clean)}});
}

matjson::Value importPreset(std::filesystem::path const& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Could not open the preset file.");
    std::string text(maxPresetBytes + 1, '\0');
    input.read(text.data(), text.size());
    if (input.bad() || input.gcount() > maxPresetBytes) throw std::runtime_error("Could not read a preset within 64 KiB.");
    text.resize(static_cast<size_t>(input.gcount()));
    std::string_view json(text);
    if (json.starts_with("\xef\xbb\xbf")) json.remove_prefix(3);
    matjson::ParseOpts rules;
    rules.maxDepth = 8;
    auto parsed = matjson::Value::parse(json, rules);
    if (!parsed) throw std::runtime_error("The preset file has invalid JSON.");
    return validatePreset(parsed.unwrap());
}

void exportPreset(std::filesystem::path path, matjson::Value const& value) {
    auto extension = path.extension().native();
    const bool appendExtension = extension.empty();
    if (appendExtension) path += L".json";
    else if (CompareStringOrdinal(extension.c_str(), -1, L".json", -1, TRUE) != CSTR_EQUAL) {
        throw std::runtime_error("Choose a .json file for the preset.");
    }
    auto text = validatePreset(value).dump(2) + "\n";
    auto temporary = path.parent_path() / std::format(L".dash-preset-{}-{}.tmp", GetCurrentProcessId(), GetTickCount64());
    Handle output{CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (!output) throw std::runtime_error("Could not open a temporary file in the export folder.");
    DWORD written = 0;
    auto complete = WriteFile(output.get(), text.data(), static_cast<DWORD>(text.size()), &written, nullptr)
        && written == text.size() && FlushFileBuffers(output.get());
    output.reset();
    auto flags = MOVEFILE_WRITE_THROUGH | (appendExtension ? 0 : MOVEFILE_REPLACE_EXISTING);
    if (!complete || !MoveFileExW(temporary.c_str(), path.c_str(), flags)) {
        DeleteFileW(temporary.c_str());
        throw std::runtime_error("Could not save the preset. Check the export file and folder.");
    }
}

}
