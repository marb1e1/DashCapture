#pragma once

#include "platform.hpp"
#include "frame_clock.hpp"

#include <atomic>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace dash {

// Media Foundation's fragmented sink can collapse gaps at fragment boundaries.
// Keep the end time of each submitted frame so the compressed samples retain the capture clock.
class FrameTimeline {
    std::optional<FrameClock> fixed_;
    std::atomic_size_t published_{0};
    mutable std::mutex mutex_;
    std::vector<int64_t> ends_;

public:
    FrameTimeline() = default;
    explicit FrameTimeline(int fps) : fixed_(fps) {}

    void append(int64_t end) {
        if (fixed_) {
            published_.fetch_add(1, std::memory_order_release);
            return;
        }
        std::lock_guard lock(mutex_);
        ends_.push_back(end);
    }

    void read(size_t first, size_t count, std::vector<int64_t>& into) const {
        if (fixed_) {
            auto frames = size();
            if (first > frames || count > frames - first) {
                throw std::runtime_error("MP4 fragment has more frames than the capture timeline.");
            }
            into.resize(count);
            for (size_t i = 0; i < count; ++i) into[i] = fixed_->time(first + i + 1);
            return;
        }
        std::lock_guard lock(mutex_);
        if (first > ends_.size() || count > ends_.size() - first) {
            throw std::runtime_error("MP4 fragment has more frames than the capture timeline.");
        }
        into.assign(ends_.begin() + first, ends_.begin() + first + count);
    }

    size_t size() const {
        if (fixed_) return published_.load(std::memory_order_acquire);
        std::lock_guard lock(mutex_);
        return ends_.size();
    }
};

inline uint64_t readBigEndian(BYTE const* bytes, size_t count) {
    uint64_t value = 0;
    for (size_t i = 0; i < count; ++i) value = (value << 8) | bytes[i];
    return value;
}

inline void writeBigEndian(BYTE* bytes, size_t count, uint64_t value) {
    while (count) {
        bytes[--count] = static_cast<BYTE>(value);
        value >>= 8;
    }
}

constexpr uint32_t boxType(char const (&name)[5]) {
    return (static_cast<uint32_t>(name[0]) << 24) | (static_cast<uint32_t>(name[1]) << 16) |
        (static_cast<uint32_t>(name[2]) << 8) | static_cast<uint32_t>(name[3]);
}

class FragmentTiming {
    struct Box {
        uint32_t type;
        std::span<BYTE> data;
    };

    FrameTimeline const& timeline_;
    uint32_t scale_ = 0;
    size_t sample_ = 0;
    uint64_t previous_ = 0;
    std::vector<int64_t> ends_;

    static Box take(std::span<BYTE>& bytes) {
        if (bytes.size() < 8) throw std::runtime_error("Incomplete MP4 box header.");
        uint64_t size = readBigEndian(bytes.data(), 4);
        auto type = static_cast<uint32_t>(readBigEndian(bytes.data() + 4, 4));
        size_t header = 8;
        if (size == 1) {
            header = 16;
            if (bytes.size() < header) throw std::runtime_error("Incomplete extended MP4 box header.");
            size = readBigEndian(bytes.data() + 8, 8);
        }
        if (size == 0) size = bytes.size();
        if (size < header || size > bytes.size()) throw std::runtime_error("Invalid MP4 box size.");
        auto data = bytes.subspan(header, static_cast<size_t>(size) - header);
        bytes = bytes.subspan(static_cast<size_t>(size));
        return {type, data};
    }

    static std::span<BYTE> child(std::span<BYTE> bytes, uint32_t type) {
        while (!bytes.empty()) {
            auto item = take(bytes);
            if (item.type == type) return item.data;
        }
        return {};
    }

    uint64_t ticks(int64_t time) const {
        auto elapsed = static_cast<uint64_t>(time);
        return elapsed / 10'000'000 * scale_ + (elapsed % 10'000'000 * scale_ + 5'000'000) / 10'000'000;
    }

    void rewriteRun(std::span<BYTE> run) {
        if (run.size() < 8) throw std::runtime_error("Incomplete MP4 track run.");
        auto flags = readBigEndian(run.data() + 1, 3);
        auto count = static_cast<size_t>(readBigEndian(run.data() + 4, 4));
        auto first = size_t{8} + (flags & 1 ? 4 : 0) + (flags & 4 ? 4 : 0);
        if (!(flags & 0x100)) throw std::runtime_error("GPU MP4 fragment has no per-sample durations.");
        auto stride = size_t{4} + (flags & 0x200 ? 4 : 0) + (flags & 0x400 ? 4 : 0) + (flags & 0x800 ? 4 : 0);
        if (first > run.size() || count > (run.size() - first) / stride) {
            throw std::runtime_error("Invalid GPU MP4 sample table.");
        }
        timeline_.read(sample_, count, ends_);
        for (size_t i = 0; i < count; ++i) {
            auto entry = run.data() + first + i * stride;
            if ((flags & 0x800) && readBigEndian(entry + stride - 4, 4)) {
                throw std::runtime_error("GPU MP4 encoder reordered frames.");
            }
            auto end = ticks(ends_[i]);
            if (end <= previous_ || end - previous_ > UINT32_MAX) {
                throw std::runtime_error("Invalid captured video duration.");
            }
            writeBigEndian(entry, 4, end - previous_);
            previous_ = end;
        }
        sample_ += count;
    }

public:
    explicit FragmentTiming(FrameTimeline const& timeline) : timeline_(timeline) {}

    void rewrite(std::span<BYTE> bytes) {
        auto box = take(bytes);
        if (box.type == boxType("moov")) {
            auto track = child(box.data, boxType("trak"));
            auto header = child(child(track, boxType("mdia")), boxType("mdhd"));
            if (header.empty() || header[0] > 1) throw std::runtime_error("Missing GPU MP4 track clock.");
            auto offset = size_t{header[0] == 1 ? 20u : 12u};
            if (header.size() < offset + 4) throw std::runtime_error("Incomplete GPU MP4 track clock.");
            scale_ = static_cast<uint32_t>(readBigEndian(header.data() + offset, 4));
            if (!scale_) throw std::runtime_error("Invalid GPU MP4 track clock.");
            return;
        }

        auto track = child(box.data, boxType("traf"));
        if (!scale_ || track.empty()) throw std::runtime_error("Missing GPU MP4 fragment track.");
        auto base = child(track, boxType("tfdt"));
        if (!base.empty()) {
            size_t length = base[0] == 1 ? 8 : 4;
            if (base[0] > 1 || base.size() < 4 + length || (length == 4 && previous_ > UINT32_MAX)) {
                throw std::runtime_error("Invalid GPU MP4 base decode time.");
            }
            writeBigEndian(base.data() + 4, length, previous_);
        }
        auto begin = sample_;
        while (!track.empty()) {
            auto item = take(track);
            if (item.type == boxType("trun")) rewriteRun(item.data);
        }
        if (sample_ == begin) throw std::runtime_error("GPU MP4 fragment contains no video frames.");
    }

    bool complete() const { return sample_ != 0 && sample_ == timeline_.size(); }
};

}
