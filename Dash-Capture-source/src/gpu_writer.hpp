#pragma once

#include "recorder.hpp"
#include <d3d11.h>
#include <mfidl.h>
#include <winrt/base.h>

namespace dash {

class FrameTimeline;

class GpuVideoWriter {
    struct Impl;
    std::unique_ptr<Impl> impl_;

public:
    struct Frame {
        winrt::com_ptr<IMFSample> sample;
        winrt::com_ptr<ID3D11Texture2D> texture;
        UINT subresource = 0;
    };

    static bool available();
    GpuVideoWriter(ID3D11Device* device, std::filesystem::path const& output, Options const& options, int width, int height,
        bool fragmented = false, bool compact = false);
    ~GpuVideoWriter();
    bool adaptiveRate() const;
    Frame acquire();
    void submit(Frame frame, int64_t time);
    void advance(int64_t elapsed);
    void finish(int64_t end);
    uint64_t frames() const;
    uint64_t freshFrames() const;
    std::shared_ptr<FrameTimeline const> timeline() const;
};

}
