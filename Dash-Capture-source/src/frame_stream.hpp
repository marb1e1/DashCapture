#pragma once

#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <vector>

namespace dash {

// FFmpeg reads this live Matroska stream as raw BGRA or NV12. Each packet carries a
// timestamp, so FFmpeg can fill capture gaps internally using the last image.
class FrameStream {
    using Bytes = std::vector<char>;

    static void uint(Bytes& out, uint64_t value, unsigned bytes) {
        while (bytes) out.push_back(static_cast<char>(value >> (8 * --bytes)));
    }

    static unsigned width(uint64_t value) {
        unsigned bytes = 1;
        for (; value > 0xff; value >>= 8) ++bytes;
        return bytes;
    }

    static void size(Bytes& out, uint64_t value) {
        unsigned bytes = 1;
        while (value >= ((uint64_t{1} << (7 * bytes)) - 1)) ++bytes;
        uint(out, (uint64_t{1} << (7 * bytes)) | value, bytes);
    }

    static void idSize(Bytes& out, uint32_t id, uint64_t bytes) {
        uint(out, id, width(id));
        size(out, bytes);
    }

    static void number(Bytes& out, uint32_t id, uint64_t value) {
        auto bytes = width(value);
        idSize(out, id, bytes);
        uint(out, value, bytes);
    }

    static void text(Bytes& out, uint32_t id, std::string_view value) {
        idSize(out, id, value.size());
        out.insert(out.end(), value.begin(), value.end());
    }

    static void group(Bytes& out, uint32_t id, Bytes const& body) {
        idSize(out, id, body.size());
        out.insert(out.end(), body.begin(), body.end());
    }

public:
    static constexpr int64_t ticksPerSecond = 10000;

    static Bytes header(int w, int h, int fps, bool nv12) {
        Bytes result, ebml, info, video, track, tracks;
        number(ebml, 0x4286, 1); // EBMLVersion
        number(ebml, 0x42F7, 1);
        number(ebml, 0x42F2, 4);
        number(ebml, 0x42F3, 8);
        text(ebml, 0x4282, "matroska");
        number(ebml, 0x4287, 4);
        number(ebml, 0x4285, 2);
        group(result, 0x1A45DFA3, ebml);
        uint(result, 0x18538067, 4); // Segment with an unknown final length
        uint(result, 0x01FFFFFFFFFFFFFF, 8);

        number(info, 0x2AD7B1, 1'000'000'000 / ticksPerSecond);
        text(info, 0x4D80, "Dash Capture");
        text(info, 0x5741, "Dash Capture");
        group(result, 0x1549A966, info);

        number(video, 0xB0, w);
        number(video, 0xBA, h);
        text(video, 0x2EB524, nv12 ? "NV12" : "BGRA");
        number(track, 0xD7, 1);
        number(track, 0x73C5, 1);
        number(track, 0x83, 1);
        number(track, 0x23E383, 1'000'000'000 / fps);
        text(track, 0x86, "V_UNCOMPRESSED");
        group(track, 0xE0, video);
        group(tracks, 0xAE, track);
        group(result, 0x1654AE6B, tracks);
        return result;
    }

    static void packet(Bytes& result, Bytes& cluster, uint64_t timestamp, size_t bytes) {
        result.clear();
        cluster.clear();
        number(cluster, 0xE7, timestamp);
        idSize(cluster, 0xA3, bytes + 4);
        uint(cluster, 0x81000080, 4); // Track 1, zero relative timestamp, key frame
        idSize(result, 0x1F43B675, cluster.size() + bytes);
        result.insert(result.end(), cluster.begin(), cluster.end());
    }
};

}
