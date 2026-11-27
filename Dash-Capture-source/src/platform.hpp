#pragma once

#include <windows.h>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

namespace dash {

struct InputDevice {
    std::string id;
    std::string name;
};

class Handle {
    HANDLE value_ = nullptr;
public:
    Handle() = default;
    explicit Handle(HANDLE value) : value_(value) {}
    Handle(Handle const&) = delete;
    Handle& operator=(Handle const&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) reset(std::exchange(other.value_, nullptr));
        return *this;
    }
    ~Handle() { reset(); }
    void reset(HANDLE next = nullptr) noexcept {
        if (*this) CloseHandle(value_);
        value_ = next;
    }
    HANDLE get() const { return value_; }
    explicit operator bool() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
};

inline Handle makeEvent(bool manualReset = false) {
    Handle event{CreateEventW(nullptr, manualReset, false, nullptr)};
    if (!event) throw std::runtime_error("Could not create a Windows event.");
    return event;
}

inline int64_t clock100ns() {
    static auto const frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart / frequency * 10'000'000
        + counter.QuadPart % frequency * 10'000'000 / frequency;
}

}
