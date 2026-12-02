#pragma once
#include <windows.h>
#include <algorithm>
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
// Only the DLL uses overlapped I/O. No helper thread or code remains in an unloaded DLL.
inline bool transfer(HANDLE pipe, void* buffer, DWORD size, bool write, DWORD timeout = 10000) {
    auto ptr = static_cast<BYTE*>(buffer);
    const ULONGLONG deadline = GetTickCount64() + timeout;
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event) return false;
    bool ok = true;
    while (size && ok) {
        OVERLAPPED ol{}; ol.hEvent = event;
        ResetEvent(event);
        DWORD count = 0;
        BOOL result = write ? WriteFile(pipe, ptr, size, &count, &ol) : ReadFile(pipe, ptr, size, &count, &ol);
        if (!result && GetLastError() == ERROR_IO_PENDING) {
            const auto now = GetTickCount64();
            DWORD left = now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
            if (WaitForSingleObject(event, left) != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ol);
                GetOverlappedResult(pipe, &ol, &count, TRUE); // OVERLAPPED must stay alive until cancellation completes.
                ok = false;
            } else result = GetOverlappedResult(pipe, &ol, &count, FALSE);
        }
        if (!result || !count) ok = false;
        if (ok) { ptr += count; size -= count; }
    }
    CloseHandle(event);
    return ok;
}
inline bool blockingTransfer(HANDLE pipe, void* buffer, DWORD size, bool write) {
    auto ptr = static_cast<BYTE*>(buffer);
    while (size) {
        DWORD count = 0;
        if (!(write ? WriteFile(pipe, ptr, size, &count, nullptr) : ReadFile(pipe, ptr, size, &count, nullptr)) || !count) return false;
        ptr += count; size -= count;
    }
    return true;
}
}
