#pragma once
// Standalone implementation of the EDCB Write plugin ABI.
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "BuiltinEncoder.h"

namespace tsr {
namespace fs = std::filesystem;
inline HMODULE moduleHandle;
inline fs::path configOverride;
constexpr wchar_t defaultEncoderOptions[] = L"-i - --input-format mpegts --tff --vpp-deinterlace normal -c h264 --icq 23 --gop-len 90 --output-format mpegts -o -";
// The encoder analyses up to 2 MiB before tsreplace can start draining its queue.
constexpr unsigned minQueueMiB = 16, maxQueueMiB = 1024;
struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE h) : value(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    void reset(HANDLE h = nullptr) { if (value) CloseHandle(value); value = h == INVALID_HANDLE_VALUE ? nullptr : h; }
    HANDLE release() { HANDLE h = value; value = nullptr; return h; }
    explicit operator bool() const { return value != nullptr; }
};
inline fs::path modulePath() {
    std::vector<wchar_t> path(32768);
    DWORD n = GetModuleFileNameW(moduleHandle, path.data(), static_cast<DWORD>(path.size()));
    if (!n || n == path.size()) throw std::runtime_error("module path");
    return fs::path(std::wstring(path.data(), n));
}
inline fs::path iniPath() { if (!configOverride.empty()) return configOverride; auto path = modulePath(); return path.replace_extension(L".ini"); }
inline bool stateFilesEnabled() {
    return GetPrivateProfileIntW(L"SET", L"WriteStateFile", 0, iniPath().c_str()) != 0;
}
inline bool passthroughEnabled() {
    return GetPrivateProfileIntW(L"SET", L"PassthroughNonMpeg2", 1, iniPath().c_str()) != 0;
}
inline bool dataBroadcastEnabled() {
    return GetPrivateProfileIntW(L"SET", L"SaveDataBroadcast", 1, iniPath().c_str()) != 0;
}
inline std::wstring readSetting(const wchar_t* key, const wchar_t* fallback) {
    std::vector<wchar_t> value(32768);
    DWORD n = GetPrivateProfileStringW(L"SET", key, fallback, value.data(), static_cast<DWORD>(value.size()), iniPath().c_str());
    if (n >= value.size() - 1) throw std::runtime_error("INI value too long");
    return std::wstring(value.data(), n);
}
// The sample INI contains an empty EncoderOptions key; treat it like a missing one.
inline std::wstring readEncoderOptions() {
    auto value = readSetting(L"EncoderOptions", L"");
    return value.empty() ? std::wstring(defaultEncoderOptions) : value;
}
// Values of BuiltinEncoder, in the order of BuiltinBackend. Anything else means auto.
constexpr const wchar_t* backendNames[] = {L"auto", L"nvenc", L"amf", L"cpu"};
inline BuiltinBackend readBackend() {
    const auto value = readSetting(L"BuiltinEncoder", L"");
    for (int i = 0; i <= static_cast<int>(BuiltinBackend::Cpu); ++i)
        if (_wcsicmp(value.c_str(), backendNames[i]) == 0) return static_cast<BuiltinBackend>(i);
    return BuiltinBackend::Auto;
}
inline fs::path resolve(const std::wstring& value) {
    fs::path path(value);
    return path.is_absolute() ? path : iniPath().parent_path() / path;
}
inline std::wstring quote(const fs::path& path) {
    // Executable paths cannot contain quotes. They name a file, not a shell command.
    if (path.native().find(L'"') != std::wstring::npos) throw std::runtime_error("quoted path");
    return L"\"" + path.native() + L"\"";
}
inline bool writeAll(HANDLE handle, const BYTE* data, size_t size) {
    while (size) {
        DWORD written = 0;
        if (!WriteFile(handle, data, static_cast<DWORD>(std::min<size_t>(size, 1024 * 1024)), &written, nullptr) || !written) return false;
        data += written;
        size -= written;
    }
    return true;
}
inline void parseTsOptions(const std::wstring& options, bool useBuiltin, BuiltinEncoderSettings& builtin) {
    // Prevent overriding the pipe endpoints or the internally supplied encoder.
    int argc = 0;
    auto args = CommandLineToArgvW((L"config " + options).c_str(), &argc);
    if (!args) throw std::runtime_error("options");
    bool invalid = false;
    for (int i = 1; i < argc; ++i) {
        std::wstring arg(args[i]);
        auto eq = arg.find(L'=');
        if (eq != std::wstring::npos) arg.resize(eq);
        if (arg == L"-i" || arg == L"--input" || arg == L"-o" || arg == L"--output" ||
            arg == L"-e" || arg == L"--encoder" || arg == L"-r" || arg == L"--replace") invalid = true;
        if (useBuiltin && (arg == L"--cut-list" || arg == L"--replace-delay" || arg == L"--end-at-replace-eof")) invalid = true;
        if ((arg == L"--service" || arg == L"-s") && i + 1 < argc) {
            std::wstring value(args[i + 1]);
            wchar_t* end = nullptr;
            long number = wcstol(value.c_str(), &end, value.rfind(L"0x", 0) == 0 ? 16 : 10);
            if (end != value.c_str() && number > 0 && number <= 65535)
                builtin.service = *end ? -static_cast<int>(number) : static_cast<int>(number);
        }
    }
    LocalFree(args);
    if (invalid) throw std::runtime_error("reserved option");
}
struct Config {
    fs::path encoder;
    std::wstring options, encoderOptions;
    size_t capacity;
    DWORD timeout;
    BuiltinEncoderSettings builtin;
    bool useBuiltin = false;
    bool writeStateFile = false;
    bool passthrough = true; // Store video other than MPEG-2 without re-encoding it.
    bool dataBroadcast = true; // --(no-)remove-typed in TsreplaceOptions takes precedence.
    Config() {
        writeStateFile = stateFilesEnabled();
        passthrough = passthroughEnabled();
        dataBroadcast = dataBroadcastEnabled();
        auto encoderPath = readSetting(L"EncoderPath", L"");
        useBuiltin = encoderPath.empty();
        if (!useBuiltin) encoder = resolve(encoderPath);
        options = readSetting(L"TsreplaceOptions", L"");
        encoderOptions = readEncoderOptions();
        capacity = static_cast<size_t>(std::clamp(GetPrivateProfileIntW(L"SET", L"QueueMiB", 64, iniPath().c_str()), minQueueMiB, maxQueueMiB)) * 1024 * 1024;
        timeout = std::clamp(GetPrivateProfileIntW(L"SET", L"StopTimeoutSec", 60, iniPath().c_str()), 1u, 600u) * 1000;
        builtin.backend = readBackend();
        builtin.bitrateKbps = static_cast<int>(std::clamp(GetPrivateProfileIntW(L"SET", L"BuiltinBitrateKbps", 4000, iniPath().c_str()), 100u, 50000u));
        builtin.gop = static_cast<int>(std::clamp(GetPrivateProfileIntW(L"SET", L"BuiltinGop", 60, iniPath().c_str()), 1u, 600u));
        builtin.threads = static_cast<int>(std::min(GetPrivateProfileIntW(L"SET", L"BuiltinThreads", 0, iniPath().c_str()), 16u));
        parseTsOptions(options, useBuiltin, builtin);
    }
};

} // namespace tsr
