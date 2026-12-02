#pragma once
#include <cstdint>
#include <functional>

struct BuiltinEncoderSettings {
    int bitrateKbps = 4000;
    int gop = 60;
    int threads = 0;
    int service = 0; // positive service ID, negative ordinal, zero = first program
};

// Read: positive bytes, zero for EOF, negative for cancellation.
// Write: return the number of bytes, or a negative error.
void runBuiltinEncoder(const BuiltinEncoderSettings& settings,
    const std::function<int(uint8_t*, int)>& read,
    const std::function<int(const uint8_t*, int)>& write,
    const std::function<bool()>& aborted);
