#include "overlay.hpp"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Storage.Streams.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>

namespace dash {
namespace {

namespace ble = winrt::Windows::Devices::Bluetooth;
namespace adv = ble::Advertisement;
namespace gatt = ble::GenericAttributeProfile;
namespace devices = winrt::Windows::Devices::Enumeration;
using winrt::Windows::Foundation::AsyncStatus;

struct Apartment {
    Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    ~Apartment() { winrt::uninit_apartment(); }
};

struct Foundation {
    Foundation() {
        static const bool available = [] {
            for (auto name : {L"mfplat.dll", L"mf.dll", L"mfreadwrite.dll"}) {
                auto module = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (!module) return false;
                FreeLibrary(module);
            }
            return true;
        }();
        if (!available) throw std::runtime_error("Windows Media Foundation is unavailable.");
        winrt::check_hresult(MFStartup(MF_VERSION));
    }
    ~Foundation() { MFShutdown(); }
};

struct CameraList {
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    CameraList() {
        winrt::com_ptr<IMFAttributes> attrs;
        winrt::check_hresult(MFCreateAttributes(attrs.put(), 1));
        winrt::check_hresult(attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));
        winrt::check_hresult(MFEnumDeviceSources(attrs.get(), &devices, &count));
    }
    ~CameraList() {
        for (UINT32 i = 0; i < count; ++i) devices[i]->Release();
        CoTaskMemFree(devices);
    }
};

std::string attribute(IMFActivate* device, GUID const& key) {
    wchar_t* value = nullptr;
    UINT32 length = 0;
    winrt::check_hresult(device->GetAllocatedString(key, &value, &length));
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(value, &CoTaskMemFree);
    return winrt::to_string(std::wstring_view(value, length));
}

struct CameraCallback : winrt::implements<CameraCallback, IMFSourceReaderCallback> {
    Handle ready = makeEvent();
    std::mutex mutex;
    HRESULT result = S_OK;
    DWORD flags = 0;
    winrt::com_ptr<IMFSample> sample;

    HRESULT STDMETHODCALLTYPE OnReadSample(HRESULT status, DWORD, DWORD streamFlags, LONGLONG, IMFSample* frame) noexcept final {
        std::lock_guard guard(mutex);
        result = status;
        flags = streamFlags;
        sample.copy_from(frame);
        SetEvent(ready.get());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnFlush(DWORD) noexcept final { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnEvent(DWORD, IMFMediaEvent*) noexcept final { return S_OK; }
};

constexpr DWORD cameraStream = MF_SOURCE_READER_FIRST_VIDEO_STREAM;

void setCameraFormat(IMFSourceReader* reader) {
    winrt::com_ptr<IMFMediaType> best;
    auto bestScore = std::numeric_limits<int64_t>::max();
    for (DWORD i = 0;; ++i) {
        winrt::com_ptr<IMFMediaType> type;
        auto hr = reader->GetNativeMediaType(cameraStream, i, type.put());
        if (hr == MF_E_NO_MORE_TYPES) break;
        winrt::check_hresult(hr);
        UINT32 w = 0, h = 0, num = 0, den = 0;
        if (FAILED(MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &w, &h)) || !w || !h) continue;
        auto fps = SUCCEEDED(MFGetAttributeRatio(type.get(), MF_MT_FRAME_RATE, &num, &den)) && den ? num / den : 30;
        auto score = std::abs(static_cast<int64_t>(w) - 640) + std::abs(static_cast<int64_t>(h) - 480)
            + 8 * std::abs(static_cast<int64_t>(fps) - 30) + (fps > 30 ? 250 : 0);
        if (score < bestScore) {
            bestScore = score;
            best = std::move(type);
        }
    }
    if (best) winrt::check_hresult(reader->SetCurrentMediaType(cameraStream, nullptr, best.get()));
    winrt::com_ptr<IMFMediaType> rgb;
    winrt::check_hresult(MFCreateMediaType(rgb.put()));
    winrt::check_hresult(rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    winrt::check_hresult(rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32));
    UINT32 w = 0, h = 0;
    if (best && SUCCEEDED(MFGetAttributeSize(best.get(), MF_MT_FRAME_SIZE, &w, &h)) && w && h &&
        (w > 640 || h > 480)) {
        const auto scale = std::min(640.0 / w, 480.0 / h);
        winrt::check_hresult(MFSetAttributeSize(rgb.get(), MF_MT_FRAME_SIZE,
            std::max<UINT32>(2, static_cast<UINT32>(w * scale) & ~1u),
            std::max<UINT32>(2, static_cast<UINT32>(h * scale) & ~1u)));
        if (SUCCEEDED(reader->SetCurrentMediaType(cameraStream, nullptr, rgb.get()))) return;
        winrt::check_hresult(rgb->DeleteItem(MF_MT_FRAME_SIZE));
    }
    winrt::check_hresult(reader->SetCurrentMediaType(cameraStream, nullptr, rgb.get()));
}

struct CameraFormat {
    UINT32 width = 0;
    UINT32 height = 0;
    LONG stride = 0;
};

CameraFormat readCameraFormat(IMFSourceReader* reader) {
    winrt::com_ptr<IMFMediaType> type;
    winrt::check_hresult(reader->GetCurrentMediaType(cameraStream, type.put()));
    CameraFormat format;
    winrt::check_hresult(MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &format.width, &format.height));
    if (!format.width || !format.height || format.width > 4096 || format.height > 2160) {
        throw std::runtime_error("Unsupported webcam format.");
    }
    UINT32 stride = 0;
    if (SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride))) format.stride = static_cast<LONG>(stride);
    else winrt::check_hresult(MFGetStrideForBitmapInfoHeader(MFVideoFormat_RGB32.Data1, format.width, &format.stride));
    return format;
}

std::shared_ptr<OverlayBitmap> readCameraFrame(IMFSample* sample, CameraFormat format, uint64_t now) {
    auto frame = std::make_shared<OverlayBitmap>();
    frame->width = static_cast<int>(format.width);
    frame->height = static_cast<int>(format.height);
    frame->receivedAt = now;
    frame->pixels.resize(static_cast<size_t>(format.width) * format.height);
    winrt::com_ptr<IMFMediaBuffer> buffer;
    winrt::check_hresult(sample->ConvertToContiguousBuffer(buffer.put()));
    auto bytes = static_cast<size_t>(format.width) * sizeof(uint32_t);
    auto copy = [&](BYTE* firstRow, LONG pitch) {
        if (std::abs(static_cast<int64_t>(pitch)) < bytes) return false;
        for (UINT32 y = 0; y < format.height; ++y) {
            std::memcpy(frame->pixels.data() + static_cast<size_t>(y) * format.width,
                firstRow + static_cast<int64_t>(y) * pitch, bytes);
        }
        return true;
    };
    BYTE* data = nullptr;
    if (auto surface = buffer.try_as<IMF2DBuffer>()) {
        LONG pitch = 0;
        winrt::check_hresult(surface->Lock2D(&data, &pitch));
        auto copied = copy(data, pitch);
        surface->Unlock2D();
        if (!copied) throw std::runtime_error("Invalid webcam row length.");
    } else {
        DWORD length = 0;
        winrt::check_hresult(buffer->Lock(&data, nullptr, &length));
        auto pitch = std::abs(static_cast<int64_t>(format.stride));
        auto lastRow = pitch * (format.height - 1);
        auto copied = lastRow + bytes <= length &&
            copy(data + (format.stride < 0 ? lastRow : 0), format.stride);
        buffer->Unlock();
        if (!copied) throw std::runtime_error("Incomplete webcam frame.");
    }
    return frame;
}

void captureCamera(std::string const& id, HANDLE stop, std::atomic<std::shared_ptr<OverlayBitmap const>>& latest) {
    Foundation foundation;
    CameraList list;
    IMFActivate* selected = nullptr;
    for (UINT32 i = 0; i < list.count; ++i) {
        if (id.empty() || attribute(list.devices[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK) == id) {
            selected = list.devices[i];
            break;
        }
    }
    if (!selected) throw std::runtime_error("No matching webcam. Check the Overlays settings.");
    winrt::com_ptr<IMFMediaSource> source;
    winrt::check_hresult(selected->ActivateObject(__uuidof(IMFMediaSource), source.put_void()));
    struct Shutdown { IMFMediaSource* source; ~Shutdown() { source->Shutdown(); } } shutdown{source.get()};
    auto callback = winrt::make_self<CameraCallback>();
    winrt::com_ptr<IMFAttributes> attrs;
    winrt::check_hresult(MFCreateAttributes(attrs.put(), 2));
    winrt::check_hresult(attrs->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, callback.get()));
    winrt::check_hresult(attrs->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE));
    winrt::com_ptr<IMFSourceReader> reader;
    winrt::check_hresult(MFCreateSourceReaderFromMediaSource(source.get(), attrs.get(), reader.put()));
    winrt::check_hresult(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE));
    winrt::check_hresult(reader->SetStreamSelection(cameraStream, TRUE));
    setCameraFormat(reader.get());
    auto format = readCameraFormat(reader.get());
    uint64_t lastFrame = 0;
    HANDLE events[]{stop, callback->ready.get()};
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        winrt::check_hresult(reader->ReadSample(cameraStream, 0, nullptr, nullptr, nullptr, nullptr));
        auto wait = WaitForMultipleObjects(2, events, FALSE, 5000);
        if (wait == WAIT_OBJECT_0) break;
        if (wait != WAIT_OBJECT_0 + 1) throw std::runtime_error("Webcam stopped sending frames.");
        winrt::com_ptr<IMFSample> sample;
        DWORD flags = 0;
        {
            std::lock_guard guard(callback->mutex);
            winrt::check_hresult(callback->result);
            flags = callback->flags;
            sample = std::move(callback->sample);
        }
        if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) {
            throw std::runtime_error("Webcam disconnected.");
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) format = readCameraFormat(reader.get());
        auto now = GetTickCount64();
        if (sample && now - lastFrame >= 30) {
            latest.store(readCameraFrame(sample.get(), format, now));
            lastFrame = now;
        }
    }
}

struct InputStopped {};

template<class Async>
auto resultBefore(Async const& operation, HANDLE stop, DWORD timeout) {
    auto deadline = GetTickCount64() + timeout;
    while (operation.Status() == AsyncStatus::Started) {
        if (!stop) Sleep(50);
        else if (WaitForSingleObject(stop, 50) == WAIT_OBJECT_0) {
            operation.Cancel();
            throw InputStopped{};
        }
        if (GetTickCount64() >= deadline) {
            operation.Cancel();
            throw std::runtime_error("Bluetooth discovery or connection timed out.");
        }
    }
    return operation.GetResults();
}

auto heartServices(HANDLE stop) {
    return resultBefore(devices::DeviceInformation::FindAllAsync(
        gatt::GattDeviceService::GetDeviceSelectorFromUuid(gatt::GattServiceUuids::HeartRate())), stop, 7000);
}

ble::BluetoothLEDevice discoverHeartSensor(HANDLE stop) {
    struct Candidate {
        Handle ready = makeEvent(true);
        std::mutex mutex;
        uint64_t address = 0;
        ble::BluetoothAddressType type{};
    };
    auto found = std::make_shared<Candidate>();
    adv::BluetoothLEAdvertisementWatcher watcher;
    watcher.ScanningMode(adv::BluetoothLEScanningMode::Active);
    watcher.AdvertisementFilter().Advertisement().ServiceUuids().Append(gatt::GattServiceUuids::HeartRate());
    auto subscription = watcher.Received(winrt::auto_revoke, [found](auto const&, auto const& packet) {
        std::lock_guard guard(found->mutex);
        if (found->address) return;
        found->address = packet.BluetoothAddress();
        found->type = packet.BluetoothAddressType();
        SetEvent(found->ready.get());
    });
    watcher.Start();
    HANDLE events[]{stop, found->ready.get()};
    auto wait = WaitForMultipleObjects(2, events, FALSE, 5000);
    watcher.Stop();
    if (wait == WAIT_OBJECT_0) throw InputStopped{};
    if (wait != WAIT_OBJECT_0 + 1) return nullptr;
    uint64_t address = 0;
    ble::BluetoothAddressType type{};
    {
        std::lock_guard guard(found->mutex);
        address = found->address;
        type = found->type;
    }
    return resultBefore(ble::BluetoothLEDevice::FromBluetoothAddressAsync(address, type), stop, 8000);
}

void captureHeartRate(std::string const& id, HANDLE stop, std::shared_ptr<std::atomic_uint64_t> reading,
    std::function<void(std::string)> const& warn) {
    ble::BluetoothLEDevice device{nullptr};
    gatt::GattDeviceService service{nullptr};
    if (!id.empty()) {
        service = resultBefore(gatt::GattDeviceService::FromIdAsync(winrt::to_hstring(id)), stop, 8000);
    } else {
        device = discoverHeartSensor(stop);
        if (device) {
            auto found = resultBefore(device.GetGattServicesForUuidAsync(gatt::GattServiceUuids::HeartRate()), stop, 8000);
            if (found.Status() == gatt::GattCommunicationStatus::Success && found.Services().Size()) {
                service = found.Services().GetAt(0);
            }
        }
        if (!service) {
            auto known = heartServices(stop);
            if (known.Size()) service = resultBefore(gatt::GattDeviceService::FromIdAsync(known.GetAt(0).Id()), stop, 8000);
        }
    }
    if (!service) throw std::runtime_error("No Bluetooth LE heart rate service found.");
    auto found = resultBefore(service.GetCharacteristicsForUuidAsync(gatt::GattCharacteristicUuids::HeartRateMeasurement()),
        stop, 8000);
    if (found.Status() != gatt::GattCommunicationStatus::Success || !found.Characteristics().Size()) {
        throw std::runtime_error("Heart rate sensor is unavailable.");
    }
    auto characteristic = found.Characteristics().GetAt(0);
    auto subscription = characteristic.ValueChanged(winrt::auto_revoke, [reading](auto const&, auto const& received) {
        try {
            auto value = received.CharacteristicValue();
            if (!value || value.Length() < 2) return;
            auto bpm = readHeartRate(value.data(), value.Length());
            reading->store(bpm ? (GetTickCount64() << 16) | static_cast<uint64_t>(bpm) : 0);
        } catch (...) {}
    });
    auto status = resultBefore(characteristic.WriteClientCharacteristicConfigurationDescriptorAsync(
        gatt::GattClientCharacteristicConfigurationDescriptorValue::Notify), stop, 8000);
    if (status != gatt::GattCommunicationStatus::Success) {
        throw std::runtime_error("Could not subscribe to heart rate measurements.");
    }
    auto started = GetTickCount64();
    bool reported = false;
    while (WaitForSingleObject(stop, 1000) == WAIT_TIMEOUT) {
        auto timestamp = reading->load() >> 16;
        if (!reported && GetTickCount64() - (timestamp ? timestamp : started) >= 10000) {
            if (warn) warn("No heart rate signal. Check the sensor connection.");
            reported = true;
        }
    }
    subscription.revoke();
    try {
        auto disable = characteristic.WriteClientCharacteristicConfigurationDescriptorAsync(
            gatt::GattClientCharacteristicConfigurationDescriptorValue::None);
        resultBefore(disable, nullptr, 1000);
    } catch (...) {}
    reading->store(0);
}

template<class Work>
void runInput(std::string_view name, std::function<void(std::string)> const& warn, Work work) {
    auto message = [&](std::string error) {
        if (warn) warn(std::string(name) + ": " + std::move(error));
    };
    try {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        Apartment apartment;
        work();
    } catch (InputStopped const&) {
    } catch (winrt::hresult_error const& error) {
        message(winrt::to_string(error.message()));
    } catch (std::exception const& error) {
        message(error.what());
    }
}

}

std::vector<InputDevice> listCameras() {
    Apartment apartment;
    Foundation foundation;
    CameraList list;
    std::vector<InputDevice> result;
    for (UINT32 i = 0; i < list.count; ++i) {
        result.push_back({
            attribute(list.devices[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK),
            attribute(list.devices[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME)
        });
    }
    return result;
}

std::vector<InputDevice> listHeartRateSensors() {
    Apartment apartment;
    auto stop = makeEvent(true);
    auto known = heartServices(stop.get());
    std::vector<InputDevice> result;
    for (auto const& item : known) result.push_back({winrt::to_string(item.Id()), winrt::to_string(item.Name())});
    return result;
}

int readHeartRate(uint8_t const* data, size_t size) {
    if (size < 2 || (data[0] & 0x06) == 0x04) return 0;
    if (!(data[0] & 0x01)) return data[1];
    return size >= 3 ? data[1] | (static_cast<int>(data[2]) << 8) : 0;
}

namespace {

constexpr int heartTextReferenceWidth = 152;
constexpr int heartTextReferenceHeight = 32;

OverlayRect placeOverlay(float width, float height, OverlayPosition const& position, float w, float h) {
    auto padding = std::min(width, height) * .025f;
    if (h > height * .90f) {
        w *= height * .90f / h;
        h = height * .90f;
    }
    auto shift = [&](float travel, int axis) {
        auto fraction = std::clamp(axis, 0, overlayPositionMax) / static_cast<float>(overlayPositionMax);
        return padding + std::max(0.f, travel - padding * 2) * fraction;
    };
    return {shift(width - w, position.x), shift(height - h, position.y), w, h};
}

}

OverlayRect overlayLayout(float width, float height, OverlayTile const& tile, float imageWidth, float imageHeight) {
    auto w = width * std::clamp(tile.widthPercent, overlayWidthMin, overlayWidthMax) / 100.f;
    return placeOverlay(width, height, tile.position, w, w * imageHeight / imageWidth);
}

OverlayRect heartRateLayout(float width, float height, OverlayTile const& tile, float textWidth, float textHeight) {
    // Keep the font scale stable as the reading gains or loses a digit.
    auto scale = width * std::clamp(tile.widthPercent, overlayWidthMin, overlayWidthMax)
        / (100.f * heartTextReferenceWidth);
    return placeOverlay(width, height, tile.position, textWidth * scale, textHeight * scale);
}

OverlayPosition positionForOverlay(float width, float height, OverlayRect const& rect, float x, float y) {
    auto padding = std::min(width, height) * .025f;
    auto position = [&](float offset, float travel) {
        auto fraction = (offset - padding) / std::max(.001f, travel - padding * 2);
        return static_cast<int>(std::lround(std::clamp(fraction, 0.f, 1.f) * overlayPositionMax));
    };
    return {position(x, width - rect.width), position(y, height - rect.height)};
}

float webcamBorderWidth(float videoHeight, OverlayRect const& rect, WebcamStyle const& style) {
    auto pixels = std::clamp(style.borderPixels, 0, webcamBorderMax) * videoHeight / 1080.f;
    return std::min(pixels, std::min(rect.width, rect.height) * .25f);
}

float webcamRadius(OverlayRect const& rect, WebcamStyle const& style) {
    return std::min(rect.width, rect.height) * std::clamp(style.roundingPercent, 0, webcamRoundingMax) / 100.f;
}

namespace {

bool drawHeartFont(OverlayBitmap& badge, std::wstring const& text, HeartStyle const& style) {
    struct Surface {
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = nullptr;
        HGDIOBJ previous = nullptr;
        ~Surface() {
            if (previous) SelectObject(dc, previous);
            if (bitmap) DeleteObject(bitmap);
            if (dc) DeleteDC(dc);
        }
    } surface;
    if (!surface.dc) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = badge.width;
    info.bmiHeader.biHeight = -badge.height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    surface.bitmap = CreateDIBSection(surface.dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!surface.bitmap || !pixels) return false;
    auto previous = SelectObject(surface.dc, surface.bitmap);
    if (!previous || previous == HGDI_ERROR) return false;
    surface.previous = previous;
    std::fill_n(static_cast<uint32_t*>(pixels), badge.pixels.size(), 0);
    auto font = std::clamp(style.font, 1, static_cast<int>(heartFonts.size()) - 1);
    auto family = winrt::to_hstring(heartFonts[font]);
    auto color = style.textRgb & 0xffffff;
    // GDI renders a white glyph mask. Convert its coverage to alpha before tinting.
    SetBkMode(surface.dc, TRANSPARENT);
    SetTextColor(surface.dc, RGB(255, 255, 255));
    auto size = 20 * std::clamp(style.sizePercent, heartFontSizeMin, heartFontSizeMax) / 100;
    const auto len = static_cast<int>(text.size());
    const int maxWidth = badge.width - 36;
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto face = CreateFontW(-size, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, family.c_str());
        if (!face) return false;
        auto oldFont = SelectObject(surface.dc, face);
        SIZE extent{};
        auto measured = GetTextExtentPoint32W(surface.dc, text.c_str(), len, &extent);
        const bool fits = measured && extent.cx <= maxWidth && extent.cy <= badge.height - 3;
        auto drawn = fits && TextOutW(surface.dc, 3, (badge.height - extent.cy) / 2 + 1, text.c_str(), len);
        if (oldFont && oldFont != HGDI_ERROR) SelectObject(surface.dc, oldFont);
        DeleteObject(face);
        if (drawn) {
            if (!GdiFlush()) return false;
            std::transform(static_cast<uint32_t const*>(pixels),
                static_cast<uint32_t const*>(pixels) + badge.pixels.size(), badge.pixels.begin(),
                [color](auto pixel) { return color | ((pixel & 255u) << 24); });
            return true;
        }
        if (!measured || !extent.cx || !extent.cy) break;
        size = std::max(1L, std::min(size * maxWidth / extent.cx, size * (badge.height - 3) / extent.cy) - 1);
    }
    return false;
}

OverlayBitmap trimHeartText(OverlayBitmap const& bitmap) {
    int left = bitmap.width, top = bitmap.height, right = 0, bottom = 0;
    for (int y = 0; y < bitmap.height; ++y) {
        for (int x = 0; x < bitmap.width; ++x) {
            if (!(bitmap.pixels[y * bitmap.width + x] >> 24)) continue;
            left = std::min(left, x);
            top = std::min(top, y);
            right = std::max(right, x + 1);
            bottom = std::max(bottom, y + 1);
        }
    }
    if (left >= right || top >= bottom) return bitmap;
    // Keep one transparent texel around the text for linear filtering.
    left = std::max(0, left - 1);
    top = std::max(0, top - 1);
    right = std::min(bitmap.width, right + 1);
    bottom = std::min(bitmap.height, bottom + 1);
    OverlayBitmap trimmed{right - left, bottom - top, {}};
    trimmed.pixels.reserve(static_cast<size_t>(trimmed.width) * trimmed.height);
    for (int y = top; y < bottom; ++y) {
        auto first = bitmap.pixels.begin() + y * bitmap.width + left;
        trimmed.pixels.insert(trimmed.pixels.end(), first, first + trimmed.width);
    }
    return trimmed;
}

}

OverlayBitmap heartRateBadge(int bpm, HeartStyle const& style) {
    constexpr std::array<uint16_t, 13> glyphs{
        0b111101101101111, 0b010110010010111, 0b111001111100111, 0b111001111001111, 0b101101111001001,
        0b111100111001111, 0b111100111101111, 0b111001001001001, 0b111101111101111, 0b111101111001111,
        0b110101110101110, 0b111101111100100, 0b101111111101101
    };
    auto number = std::to_string(std::clamp(bpm, 0, 65535));
    constexpr int height = heartTextReferenceHeight;
    constexpr int width = heartTextReferenceWidth;
    const auto rgb = style.textRgb & 0xffffff;
    OverlayBitmap badge{width, height, std::vector<uint32_t>(width * height, rgb)};
    if (style.font != 0 &&
        drawHeartFont(badge, std::to_wstring(std::clamp(bpm, 0, 65535)) + L" BPM", style)) {
        return trimHeartText(badge);
    }
    auto color = 0xff000000u | rgb;
    auto scale = std::clamp(style.sizePercent, heartFontSizeMin, heartFontSizeMax) / 100.f;
    auto digit = [&](int glyph, float x, float y, float size) {
        for (int row = 0; row < 5; ++row) {
            for (int col = 0; col < 3; ++col) {
                if (glyphs[glyph] & (1 << (14 - row * 3 - col))) {
                    auto left = static_cast<int>(std::lround(x + col * size));
                    auto right = static_cast<int>(std::lround(x + (col + 1) * size));
                    auto top = static_cast<int>(std::lround(y + row * size));
                    auto bottom = static_cast<int>(std::lround(y + (row + 1) * size));
                    for (int rowY = top; rowY < bottom; ++rowY) {
                        std::fill_n(badge.pixels.data() + rowY * width + left, right - left, color);
                    }
                }
            }
        }
    };
    scale = std::min(scale, (width - 36.f) / (12.f * number.size() + 30.f));
    auto x = 2.f;
    for (char c : number) {
        digit(c - '0', x, (height - 15.f * scale) / 2.f, 3 * scale);
        x += 12 * scale;
    }
    x += 6 * scale;
    for (int glyph = 10; glyph < 13; ++glyph, x += 8 * scale) digit(glyph, x, height / 2.f - 3 * scale, 2 * scale);
    return trimHeartText(badge);
}

OverlayBitmap cursorBitmap() {
    constexpr std::array shape{
        "#", "##", "#o#", "#oo#", "#ooo#", "#oooo#", "#ooooo#", "#oooooo#",
        "#ooooooo#", "#oooooooo#", "#ooooooooo#", "#ooooo######", "#oo#oo#",
        "#o# #oo#", "##  #oo#", "#    #oo#", "     #oo#", "      ##"
    };
    OverlayBitmap bitmap{12, static_cast<int>(shape.size()), std::vector<uint32_t>(12 * shape.size())};
    for (size_t y = 0; y < shape.size(); ++y) {
        auto row = std::string_view(shape[y]);
        for (size_t x = 0; x < row.size(); ++x) {
            if (row[x] != ' ') bitmap.pixels[y * bitmap.width + x] = row[x] == 'o' ? 0xffffffff : 0xff000000;
        }
    }
    return bitmap;
}

OverlayInputs::OverlayInputs(OverlayOptions const& options) {
    try {
        if (options.camera.enabled) {
            cameraThread_ = std::jthread([this, id = options.camera.device, warn = options.onWarning] {
                runInput("Webcam", warn, [&] { captureCamera(id, stop_.get(), camera_); });
                camera_.store(nullptr);
            });
        }
        if (options.heartRate.enabled) {
            heartThread_ = std::jthread([this, id = options.heartRate.device, warn = options.onWarning] {
                runInput("Heart rate", warn, [&] { captureHeartRate(id, stop_.get(), heartRate_, warn); });
            });
        }
    } catch (...) {
        SetEvent(stop_.get());
        throw;
    }
}

OverlayInputs::~OverlayInputs() { requestStop(); }

void OverlayInputs::requestStop() { SetEvent(stop_.get()); }

std::shared_ptr<OverlayBitmap const> OverlayInputs::camera(uint64_t now) const {
    auto frame = camera_.load();
    if (frame && now > frame->receivedAt + 2500) return {};
    return frame;
}

int OverlayInputs::bpm(uint64_t now) const {
    auto sample = heartRate_->load();
    if (now > (sample >> 16) + 5000) return 0;
    return static_cast<int>(sample & 0xffff);
}

}
