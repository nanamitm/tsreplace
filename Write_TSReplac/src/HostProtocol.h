#pragma once
#include <cstdint>

namespace tsr {
constexpr uint32_t protocolMagic = 0x48525354; // TSRH
constexpr uint32_t protocolVersion = 1;
constexpr uint32_t maxPayload = 1024 * 1024;
enum Operation : uint32_t { Start = 1, Data = 2, Finish = 3 };
struct Packet {
    uint32_t magic = protocolMagic;
    uint32_t version = protocolVersion;
    uint32_t operation = 0;
    uint32_t bytes = 0;
};
static_assert(sizeof(Packet) == 16);
inline bool valid(const Packet& p) {
    return p.magic == protocolMagic && p.version == protocolVersion && p.bytes <= maxPayload;
}
}
