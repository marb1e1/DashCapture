#include "setup.hpp"
#include "platform.hpp"
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <memory>
#include <string>

namespace dash {
namespace {

namespace fs = std::filesystem;
constexpr uint64_t archiveSize = 36'671'021;
constexpr uint64_t exeSize = 110'590'976;
constexpr auto archiveHash = "835b9a733445ba7a56a37a26cf7bde84e2f3ce7da2a8ec984276bb2abb1b922c";
constexpr auto exeHash = "ed8f66cb877087a96f5bbb40a2944f0e764f2ad8870d5cb647360d912e62bc07";
constexpr auto entry = L"ffmpeg-9.1-essentials_build/bin/ffmpeg.exe";

bool verified(fs::path const& file, uint64_t bytes, std::string_view sha) {
    std::error_code error;
    if (fs::file_size(file, error) != bytes || error) return false;
    struct Hash {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE value = nullptr;
        ~Hash() {
            if (value) BCryptDestroyHash(value);
            if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
        }
    } hash;
    if (BCryptOpenAlgorithmProvider(&hash.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
        BCryptCreateHash(hash.algorithm, &hash.value, nullptr, 0, nullptr, 0, 0) < 0) {
        throw std::runtime_error("Could not initialize FFmpeg file verification.");
    }
    std::ifstream input(file, std::ios::binary);
    std::array<unsigned char, 64 * 1024> buffer{};
    while (input.read(reinterpret_cast<char*>(buffer.data()), buffer.size()) || input.gcount() > 0) {
        if (BCryptHashData(hash.value, buffer.data(), static_cast<ULONG>(input.gcount()), 0) < 0) {
            throw std::runtime_error("Could not verify the FFmpeg file.");
        }
    }
    std::array<unsigned char, 32> digest{};
    if (!input.eof() || BCryptFinishHash(hash.value, digest.data(), digest.size(), 0) < 0) return false;
    constexpr char hex[] = "0123456789abcdef";
    std::string actual;
    for (auto byte : digest) {
        actual += hex[byte >> 4];
        actual += hex[byte & 0x0f];
    }
    return actual == sha;
}

struct InternetCloser {
    void operator()(void* handle) const { WinHttpCloseHandle(handle); }
};
using Internet = std::unique_ptr<void, InternetCloser>;

void download(wchar_t const* host, wchar_t const* urlPath, fs::path const& target, std::function<void(int)> const& progress) {
    Internet session{WinHttpOpen(L"Dash Capture/0.2", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session) throw std::runtime_error("Could not open the FFmpeg download connection.");
    WinHttpSetTimeouts(session.get(), 8000, 8000, 10000, 15000);
    Internet connection{WinHttpConnect(session.get(), host, INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (!connection) throw std::runtime_error("Could not connect to the FFmpeg publisher.");
    Internet request{WinHttpOpenRequest(connection.get(), L"GET", urlPath, nullptr, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
    if (!request || !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(request.get(), nullptr)) {
        throw std::runtime_error("FFmpeg download could not connect. Check your connection and retry.");
    }
    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX) || status != 200) {
        throw std::runtime_error("The FFmpeg download returned HTTP " + std::to_string(status) + ".");
    }

    std::ofstream output;
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output.open(target, std::ios::binary | std::ios::trunc);
    std::array<char, 64 * 1024> buffer{};
    uint64_t total = 0;
    auto deadline = GetTickCount64() + 10 * 60 * 1000;
    progress(0);
    for (;;) {
        DWORD bytes = 0;
        if (GetTickCount64() > deadline || !WinHttpReadData(request.get(), buffer.data(), buffer.size(), &bytes)) {
            throw std::runtime_error("The FFmpeg download was interrupted. Retry setup.");
        }
        if (!bytes) break;
        total += bytes;
        if (total > archiveSize) throw std::runtime_error("FFmpeg download has an unexpected size.");
        output.write(buffer.data(), bytes);
        progress(static_cast<int>(total * 100 / archiveSize));
    }
    output.close();
    if (!verified(target, archiveSize, archiveHash)) {
        throw std::runtime_error("FFmpeg download failed its SHA-256 check.");
    }
}

void extractEncoder(fs::path const& archive, fs::path const& target) {
    std::array<wchar_t, MAX_PATH> system{};
    auto count = GetSystemDirectoryW(system.data(), system.size());
    if (!count || count >= system.size()) throw std::runtime_error("Could not locate Windows tar.");
    auto tar = fs::path(system.data()) / L"tar.exe";
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    Handle file{CreateFileW(target.c_str(), GENERIC_WRITE, 0, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    Handle null{CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &inherit, OPEN_EXISTING, 0, nullptr)};
    if (!file || !null) throw std::runtime_error("Could not open the temporary FFmpeg file.");

    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    auto storage = std::make_unique<std::byte[]>(bytes);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &bytes)) {
        throw std::runtime_error("Could not create the FFmpeg extraction process.");
    }
    std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>, decltype(&DeleteProcThreadAttributeList)>
        cleanup(attrs, &DeleteProcThreadAttributeList);
    HANDLE handles[] = {file.get(), null.get()};
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr)) {
        throw std::runtime_error("Could not prepare the FFmpeg extraction handles.");
    }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = startup.StartupInfo.hStdError = null.get();
    startup.StartupInfo.hStdOutput = file.get();
    startup.lpAttributeList = attrs;
    PROCESS_INFORMATION process{};
    std::wstring cmd = L"\"" + tar.native() + L"\" -xOf \"" + archive.native() + L"\" \"" + entry + L"\"";
    if (!CreateProcessW(tar.c_str(), cmd.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT,
            nullptr, nullptr, &startup.StartupInfo, &process)) {
        throw std::runtime_error("Windows tar could not start. Check that Windows is up to date.");
    }
    Handle child{process.hProcess};
    CloseHandle(process.hThread);
    if (WaitForSingleObject(child.get(), 120000) != WAIT_OBJECT_0) {
        TerminateProcess(child.get(), 1);
        WaitForSingleObject(child.get(), 2500);
        throw std::runtime_error("FFmpeg extraction timed out.");
    }
    DWORD status = 1;
    if (!GetExitCodeProcess(child.get(), &status) || status) throw std::runtime_error("Could not extract ffmpeg.exe.");
}

}

fs::path prepareEncoder(fs::path const& saveDir, std::function<void(int)> progress) {
    auto dir = fs::absolute(saveDir) / L"ffmpeg-9.1";
    auto exe = dir / L"ffmpeg.exe";
    progress(-1);
    if (verified(exe, exeSize, exeHash)) return exe;
    fs::create_directories(dir);
    auto stem = std::to_wstring(GetCurrentProcessId());
    auto archive = dir / (stem + L".download.7z");
    auto pending = dir / (stem + L".ffmpeg.tmp");
    struct TemporaryFiles {
        fs::path archive;
        fs::path pending;
        ~TemporaryFiles() {
            std::error_code error;
            fs::remove(archive, error);
            fs::remove(pending, error);
        }
    } temporary{archive, pending};

    try {
        download(L"github.com", L"/GyanD/codexffmpeg/releases/download/9.1/ffmpeg-9.1-essentials_build.7z", archive, progress);
    } catch (std::exception const&) {
        download(L"www.gyan.dev", L"/ffmpeg/builds/ffmpeg-release-essentials.7z", archive, progress);
    }
    progress(-2);
    extractEncoder(archive, pending);
    if (!verified(pending, exeSize, exeHash)) throw std::runtime_error("Extracted FFmpeg failed its SHA-256 check.");
    if (!MoveFileExW(pending.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
        && !verified(exe, exeSize, exeHash)) {
        throw std::runtime_error("Could not save FFmpeg in the mod's data folder.");
    }
    return exe;
}

}
