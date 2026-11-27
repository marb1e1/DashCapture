#pragma once

#include "platform.hpp"
#include <audioclient.h>
#include <winrt/base.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace dash {

std::vector<InputDevice> listMicrophones();
void testMicrophone(HANDLE stop, std::string_view device, std::atomic_int const& volume,
    std::function<void(float)> onPeak);

class AudioTrack {
    Handle ready_ = makeEvent();
    winrt::com_ptr<IAudioClient> client_;
    winrt::com_ptr<IAudioCaptureClient> capture_;
    std::ofstream wave_;
    UINT64 samples_ = 0;
    UINT32 rate_ = 0;
    WORD block_ = 0;
    std::streamoff sizeOffset_ = 0;
    std::vector<char> zeros_;
    bool running_ = false;

    void writeSilence(UINT64 frames);
    void writeFrames(BYTE const* data, UINT64 frames);

public:
    AudioTrack(std::filesystem::path const& path, bool mic, std::string_view device = {});
    ~AudioTrack();
    HANDLE event() const { return ready_.get(); }
    void start();
    void drain(int64_t epoch, int64_t end = 0);
    void padTo(int64_t elapsed);
    void padSilence(int64_t epoch);
    void finish();
};

}
