#pragma once
// Standalone implementation of the EDCB Write plugin ABI.
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "BuiltinEncoder.h"
#include "Platform.h"

namespace tsr {
constexpr NativeChar defaultEncoderOptions[] = TSR_T("-i - --input-format mpegts --tff --vpp-deinterlace normal -c h264 --icq 23 --gop-len 90 --output-format mpegts -o -");
// The encoder analyses up to 2 MiB before tsreplace can start draining its queue.
constexpr unsigned minQueueMiB = 16, maxQueueMiB = 1024;
inline bool stateFilesEnabled() {
    return readNumber(TSR_T("WriteStateFile"), 0) != 0;
}
inline bool passthroughEnabled() {
    return readNumber(TSR_T("PassthroughNonMpeg2"), 1) != 0;
}
inline bool dataBroadcastEnabled() {
    return readNumber(TSR_T("SaveDataBroadcast"), 1) != 0;
}
// The sample INI contains an empty EncoderOptions key; treat it like a missing one.
inline NativeString readEncoderOptions() {
    auto value = readSetting(TSR_T("EncoderOptions"), TSR_T(""));
    return value.empty() ? NativeString(defaultEncoderOptions) : value;
}
// Values of BuiltinEncoder on this platform, in the order of the settings dialog. Anything else means auto.
struct BackendName { BuiltinBackend backend; const NativeChar* name; };
constexpr BackendName backendNames[] = {{BuiltinBackend::Auto, TSR_T("auto")}, {BuiltinBackend::Nvenc, TSR_T("nvenc")},
    {BuiltinBackend::Amf, TSR_T("amf")},
#ifdef _WIN32
    {BuiltinBackend::Qsv, TSR_T("qsv")},
#else
    {BuiltinBackend::Vaapi, TSR_T("vaapi")},
#endif
    {BuiltinBackend::Cpu, TSR_T("cpu")}};
inline const NativeChar* backendName(BuiltinBackend backend) {
    for (const auto& entry : backendNames)
        if (entry.backend == backend) return entry.name;
    return backendNames[0].name;
}
inline BuiltinBackend readBackend() {
    const auto value = readSetting(TSR_T("BuiltinEncoder"), TSR_T(""));
    for (const auto& entry : backendNames)
        if (sameText(value, entry.name)) return entry.backend;
    return BuiltinBackend::Auto;
}
inline fs::path resolve(const NativeString& value) {
    fs::path path(value);
    return path.is_absolute() ? path : baseDirectory() / path;
}
inline void parseTsOptions(const NativeString& options, bool useBuiltin, BuiltinEncoderSettings& builtin) {
    // Prevent overriding the pipe endpoints or the internally supplied encoder.
    const auto args = splitArguments(options);
    bool invalid = false;
    for (size_t i = 0; i < args.size(); ++i) {
        auto arg = args[i];
        const auto eq = arg.find(TSR_T('='));
        if (eq != NativeString::npos) arg.resize(eq);
        if (arg == TSR_T("-i") || arg == TSR_T("--input") || arg == TSR_T("-o") || arg == TSR_T("--output") ||
            arg == TSR_T("-e") || arg == TSR_T("--encoder") || arg == TSR_T("-r") || arg == TSR_T("--replace")) invalid = true;
        if (useBuiltin && (arg == TSR_T("--cut-list") || arg == TSR_T("--replace-delay") || arg == TSR_T("--end-at-replace-eof"))) invalid = true;
        if ((arg == TSR_T("--service") || arg == TSR_T("-s")) && i + 1 < args.size()) {
            const auto& value = args[++i];
            size_t used = 0;
            long number = -1;
            const bool hex = value.rfind(TSR_T("0x"), 0) == 0 || value.rfind(TSR_T("0X"), 0) == 0;
            try { number = std::stol(value, &used, hex ? 16 : 10); } catch (const std::exception&) {}
            if (number == 0 && used == value.size()) {
                builtin.service = 0;
            } else if (number > 0 && number <= 65535) {
                if (used == value.size()) builtin.service = static_cast<int>(number);
                else if (!hex) builtin.service = -static_cast<int>(number);
            }
        }
    }
    if (invalid) throw std::runtime_error("reserved option");
}
struct Config {
    fs::path encoder;
    NativeString options, encoderOptions;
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
        auto encoderPath = readSetting(TSR_T("EncoderPath"), TSR_T(""));
        useBuiltin = encoderPath.empty();
        if (!useBuiltin) encoder = resolve(encoderPath);
        options = readSetting(TSR_T("TsreplaceOptions"), TSR_T(""));
        encoderOptions = readEncoderOptions();
        capacity = static_cast<size_t>(std::clamp(readNumber(TSR_T("QueueMiB"), 64), minQueueMiB, maxQueueMiB)) * 1024 * 1024;
        timeout = std::clamp(readNumber(TSR_T("StopTimeoutSec"), 60), 1u, 600u) * 1000;
        builtin.backend = readBackend();
#ifndef _WIN32
        builtin.vaapiDevice = readSetting(TSR_T("VaapiDevice"), TSR_T(""));
#endif
        builtin.bitrateKbps = static_cast<int>(std::clamp(readNumber(TSR_T("BuiltinBitrateKbps"), 4000), 100u, 50000u));
        builtin.gop = static_cast<int>(std::clamp(readNumber(TSR_T("BuiltinGop"), 60), 1u, 600u));
        builtin.threads = static_cast<int>(std::min(readNumber(TSR_T("BuiltinThreads"), 0), 16u));
        parseTsOptions(options, useBuiltin, builtin);
    }
};

} // namespace tsr
