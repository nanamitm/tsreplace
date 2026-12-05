#pragma once
#include <cstdint>
#include <functional>
#include <string>

// Auto tries NVENC, AMF, QSV (Windows only), VAAPI (Linux only) and then the CPU.
// The values are not stored anywhere: the INI and the settings dialog use names (see Common.h).
enum class BuiltinBackend { Auto, Nvenc, Amf, Cpu, Vaapi, Qsv };
struct BuiltinEncoderSettings {
    BuiltinBackend backend = BuiltinBackend::Auto;
    int bitrateKbps = 4000;
    int gop = 60;
    int threads = 0;
    int service = 0; // positive service ID, negative ordinal, zero = first program
    std::string vaapiDevice; // Such as /dev/dri/renderD128. Empty = the first one that can encode.
};

// Read: positive bytes, zero for EOF, negative for cancellation.
// Write: return the number of bytes, or a negative error.
// Log: the encoder in use, and damaged input that was skipped without ending the recording.
// Returns false when a substantial part of the video had to be dropped.
bool runBuiltinEncoder(const BuiltinEncoderSettings& settings,
    const std::function<int(uint8_t*, int)>& read,
    const std::function<int(const uint8_t*, int)>& write,
    const std::function<bool()>& aborted,
    const std::function<void(const std::string&)>& log);
