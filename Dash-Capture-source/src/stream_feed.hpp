#pragma once

#include "platform.hpp"
#include "fragment_timing.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <thread>

namespace dash {

// Keeps the recovery files on disk while feeding the same bytes to the muxer.
// Only these workers wait for pipe I/O, never the video or audio capture threads.
class GrowingFileFeed {
    struct FileBox { uint64_t end; uint32_t type; };
    std::filesystem::path file_;
    std::wstring name_;
    bool mp4_;
    HANDLE finished_;
    HANDLE cancel_;
    Handle pipe_;
    std::unique_ptr<FragmentTiming> timing_;
    std::thread thread_;
    std::atomic_bool complete_{false};

    bool await(OVERLAPPED& operation, DWORD& bytes) const {
        HANDLE events[]{cancel_, operation.hEvent};
        if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
            CancelIoEx(pipe_.get(), &operation);
            GetOverlappedResult(pipe_.get(), &operation, &bytes, TRUE);
            return false;
        }
        return GetOverlappedResult(pipe_.get(), &operation, &bytes, FALSE) != FALSE;
    }

    bool connect(HANDLE ready) const {
        OVERLAPPED operation{};
        operation.hEvent = ready;
        if (ConnectNamedPipe(pipe_.get(), &operation)) return true;
        auto error = GetLastError();
        DWORD unused = 0;
        return error == ERROR_PIPE_CONNECTED || (error == ERROR_IO_PENDING && await(operation, unused));
    }

    bool send(BYTE const* data, DWORD length, HANDLE ready) const {
        while (length) {
            if (WaitForSingleObject(cancel_, 0) != WAIT_TIMEOUT) return false;
            ResetEvent(ready);
            OVERLAPPED operation{};
            operation.hEvent = ready;
            DWORD written = 0;
            if (!WriteFile(pipe_.get(), data, length, &written, &operation) &&
                (GetLastError() != ERROR_IO_PENDING || !await(operation, written))) return false;
            if (!written) return false;
            data += written;
            length -= written;
        }
        return true;
    }

    static bool seek(HANDLE file, uint64_t offset) {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        return SetFilePointerEx(file, position, nullptr, FILE_BEGIN) != FALSE;
    }

    static bool read(HANDLE file, uint64_t offset, BYTE* data, DWORD length) {
        DWORD got = 0;
        return seek(file, offset) && ReadFile(file, data, length, &got, nullptr) && got == length;
    }

    static FileBox nextBox(HANDLE file, uint64_t offset, uint64_t size, bool ended) {
        // A producer can still be writing the payload or patching the size.
        // Forward only complete top-level MP4 boxes to the non-seekable reader.
        BYTE header[16]{};
        auto available = size - offset;
        if (available < 8 || !read(file, offset, header, 8)) return {offset, 0};
        auto boxSize = readBigEndian(header, 4);
        auto type = static_cast<uint32_t>(readBigEndian(header + 4, 4));
        uint64_t headerLength = 8;
        if (boxSize == 1) {
            headerLength = 16;
            if (available < headerLength || !read(file, offset + 8, header + 8, 8)) return {offset, 0};
            boxSize = readBigEndian(header + 8, 8);
        }
        if (!boxSize && ended) boxSize = available;
        if (boxSize < headerLength || boxSize > available) return {offset, 0};
        return {offset + boxSize, type};
    }

    static void readTimingBox(HANDLE file, uint64_t offset, FileBox box, std::vector<BYTE>& into,
        FragmentTiming& timing) {
        auto size = box.end - offset;
        if (size > 4 * 1024 * 1024) throw std::runtime_error("GPU MP4 timing metadata is too large.");
        into.resize(static_cast<size_t>(size));
        if (!read(file, offset, into.data(), static_cast<DWORD>(size))) {
            throw std::runtime_error("Could not read GPU MP4 timing metadata.");
        }
        timing.rewrite(into);
    }

    bool transfer() {
        auto ready = makeEvent(true);
        if (!connect(ready.get())) return false;
        Handle file;
        uint64_t offset = 0, limit = 0;
        std::array<BYTE, 128 * 1024> buffer;
        std::vector<BYTE> metadata;
        while (WaitForSingleObject(cancel_, 0) == WAIT_TIMEOUT) {
            auto ended = WaitForSingleObject(finished_, 0) == WAIT_OBJECT_0;
            if (!file) {
                file.reset(CreateFileW(file_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
            }
            if (file) {
                LARGE_INTEGER length{};
                if (!GetFileSizeEx(file.get(), &length) || length.QuadPart < 0) return false;
                auto size = static_cast<uint64_t>(length.QuadPart);
                if (size < offset) return false;
                if (offset == limit) {
                    auto box = mp4_ ? nextBox(file.get(), offset, size, ended) : FileBox{size, 0};
                    limit = box.end;
                    if (timing_ && (box.type == boxType("moov") || box.type == boxType("moof"))) {
                        readTimingBox(file.get(), offset, box, metadata, *timing_);
                        if (!send(metadata.data(), static_cast<DWORD>(metadata.size()), ready.get())) return false;
                        offset = limit;
                        continue;
                    }
                }
                if (offset < limit) {
                    auto count = static_cast<DWORD>(std::min<uint64_t>(limit - offset, buffer.size()));
                    if (!read(file.get(), offset, buffer.data(), count) ||
                        !send(buffer.data(), count, ready.get())) return false;
                    offset += count;
                    continue;
                }
                if (ended) return offset == size && offset != 0 && (!timing_ || timing_->complete());
            } else if (ended) {
                return false;
            }
            HANDLE events[]{cancel_, finished_};
            if (WaitForMultipleObjects(2, events, FALSE, 20) == WAIT_OBJECT_0) return false;
        }
        return false;
    }

public:
    GrowingFileFeed(std::filesystem::path file, bool mp4, HANDLE finished, HANDLE cancel, FrameTimeline const* timeline = nullptr)
        : file_(std::move(file)), mp4_(mp4), finished_(finished), cancel_(cancel) {
        if (timeline) timing_ = std::make_unique<FragmentTiming>(*timeline);
        static std::atomic_uint64_t sequence{0};
        name_ = L"\\\\.\\pipe\\DashCapture-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(++sequence);
        pipe_.reset(CreateNamedPipeW(name_.c_str(),
            PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 256 * 1024, 0, 0, nullptr));
        if (!pipe_) throw std::runtime_error("Could not create the live MP4 pipe.");
    }

    ~GrowingFileFeed() { if (thread_.joinable()) thread_.join(); }
    GrowingFileFeed(GrowingFileFeed const&) = delete;
    GrowingFileFeed& operator=(GrowingFileFeed const&) = delete;

    void start() {
        thread_ = std::thread([this] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            try { complete_.store(transfer()); } catch (...) {}
            // Closing the writer gives FFmpeg EOF without discarding queued bytes.
            pipe_.reset();
        });
    }

    std::wstring const& name() const { return name_; }
    bool complete() const { return complete_.load(); }

    static void restoreVideoTiming(std::filesystem::path const& path, FrameTimeline const& timeline) {
        Handle file{CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, 0, nullptr)};
        LARGE_INTEGER length{};
        if (!file || !GetFileSizeEx(file.get(), &length) || length.QuadPart <= 0) {
            throw std::runtime_error("Could not open GPU video for timing recovery.");
        }
        FragmentTiming timing(timeline);
        struct Patch { uint64_t offset; std::vector<BYTE> bytes; };
        std::vector<Patch> patches;
        std::vector<BYTE> header;
        for (uint64_t offset = 0, size = length.QuadPart; offset < size;) {
            auto box = nextBox(file.get(), offset, size, true);
            if (box.end == offset) throw std::runtime_error("Incomplete GPU MP4 recovery file.");
            if (box.type == boxType("moov")) readTimingBox(file.get(), offset, box, header, timing);
            if (box.type == boxType("moof")) {
                auto& patch = patches.emplace_back(Patch{offset, {}});
                readTimingBox(file.get(), offset, box, patch.bytes, timing);
            }
            if (box.type == boxType("mfra")) {
                // The seek table references the old fragment clock. Let readers use the corrected runs.
                patches.push_back({offset + 4, {'f', 'r', 'e', 'e'}});
            }
            offset = box.end;
        }
        if (!timing.complete()) throw std::runtime_error("GPU MP4 frame count differs from the capture timeline.");
        for (auto const& patch : patches) {
            DWORD written = 0;
            auto bytes = static_cast<DWORD>(patch.bytes.size());
            if (!seek(file.get(), patch.offset) || !WriteFile(file.get(), patch.bytes.data(), bytes, &written, nullptr)
                || written != bytes) throw std::runtime_error("Could not restore GPU MP4 timing.");
        }
    }
};

}
