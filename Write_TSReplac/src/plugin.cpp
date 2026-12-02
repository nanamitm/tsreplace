#include "Common.h"
#include "HostProtocol.h"
namespace tsr {
class Writer {
public:
    std::mutex apiMutex;
    ~Writer() { stop(); }
    bool start(const wchar_t* name, bool overwrite) {
        if (!name || !*name) return false;
        stop();
        const auto host = resolve(readSetting(L"HostPath", L"TSReplacHost.exe"));
        if (!fs::is_regular_file(host)) return false;
        static std::atomic<unsigned long> serial{0};
        const auto pipeName = L"\\\\.\\pipe\\TSReplacHost_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(++serial);
        pipe.reset(CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, maxPayload, maxPayload, 0, nullptr));
        if (!pipe) return false;
        Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event) { pipe.reset(); return false; }
        OVERLAPPED ol{}; ol.hEvent = event.value;
        BOOL connected = ConnectNamedPipe(pipe.value, &ol);
        const DWORD connectError = connected ? ERROR_SUCCESS : GetLastError();
        if (!connected && connectError != ERROR_IO_PENDING && connectError != ERROR_PIPE_CONNECTED) { pipe.reset(); return false; }
        auto command = quote(host) + L" --pipe " + quote(fs::path(pipeName)) + L" --ini " + quote(iniPath());
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(host.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, modulePath().parent_path().c_str(), &startup, &pi)) {
            CancelIoEx(pipe.value, &ol);
            if (connectError == ERROR_IO_PENDING) { DWORD n; GetOverlappedResult(pipe.value, &ol, &n, TRUE); }
            pipe.reset(); return false;
        }
        process.reset(pi.hProcess); CloseHandle(pi.hThread);
        bool ready = true;
        if (connectError == ERROR_IO_PENDING) {
            HANDLE handles[]{event.value, process.value};
            DWORD n = 0;
            ready = WaitForMultipleObjects(2, handles, FALSE, 10000) == WAIT_OBJECT_0 && GetOverlappedResult(pipe.value, &ol, &n, FALSE);
            if (!ready) { CancelIoEx(pipe.value, &ol); GetOverlappedResult(pipe.value, &ol, &n, TRUE); }
        }
        ULONG clientPid = 0;
        ready = ready && GetNamedPipeClientProcessId(pipe.value, &clientPid) && clientPid == pi.dwProcessId;
        if (!ready) { pipe.reset(); process.reset(); return false; }
        const auto requestedName = fs::absolute(fs::path(name)).native();
        const size_t chars = requestedName.size() + 1;
        if (chars > 32768) { pipe.reset(); process.reset(); return false; }
        std::vector<BYTE> data(sizeof(DWORD) + chars * sizeof(wchar_t));
        const DWORD flag = overwrite ? 1 : 0;
        memcpy(data.data(), &flag, sizeof(flag));
        memcpy(data.data() + sizeof(flag), requestedName.c_str(), chars * sizeof(wchar_t));
        std::vector<BYTE> reply;
        if (!request(Start, data.data(), static_cast<DWORD>(data.size()), reply) || reply.size() < sizeof(wchar_t) || reply.size() % sizeof(wchar_t)) {
            pipe.reset(); process.reset(); return false;
        }
        savePath.assign(reinterpret_cast<const wchar_t*>(reply.data()), reply.size() / sizeof(wchar_t));
        if (savePath.back() != L'\0') { pipe.reset(); process.reset(); return false; }
        savePath.pop_back();
        active = true;
        return true;
    }
    bool add(const BYTE* data, DWORD size, DWORD* consumed) {
        if (!consumed) return false;
        *consumed = 0;
        if (!active || !data || !size || broken) return false;
        while (*consumed < size) {
            DWORD count = std::min<DWORD>(maxPayload, size - *consumed);
            std::vector<BYTE> reply;
            if (!request(Data, data + *consumed, count, reply)) { broken = true; return false; }
            *consumed += count;
        }
        return true;
    }
    bool stop() {
        bool ok = !broken;
        if (active) {
            std::vector<BYTE> reply;
            if (!request(Finish, nullptr, 0, reply)) ok = false;
        }
        // Closing a process handle does not terminate it. Host owns the finalization and child job.
        active = false; broken = false;
        pipe.reset(); process.reset();
        return ok;
    }
    const std::wstring& path() const { return savePath; }
private:
    Handle pipe, process;
    bool active = false, broken = false;
    std::wstring savePath;
    bool request(uint32_t op, const void* payload, DWORD size, std::vector<BYTE>& result) {
        Packet header; header.operation = op; header.bytes = size;
        if (!pipe || !transfer(pipe.value, &header, sizeof(header), true) ||
            (size && !transfer(pipe.value, const_cast<void*>(payload), size, true)) ||
            !transfer(pipe.value, &header, sizeof(header), false) || !valid(header)) return false;
        result.resize(header.bytes);
        if (header.bytes && !transfer(pipe.value, result.data(), header.bytes, false)) return false;
        return header.operation == 0;
    }
};
std::mutex controlsMutex;
std::map<DWORD, std::shared_ptr<Writer>> controls;
DWORD nextId = 0;
std::shared_ptr<Writer> find(DWORD id) {
    std::lock_guard<std::mutex> lock(controlsMutex);
    auto it = controls.find(id);
    return it == controls.end() ? nullptr : it->second;
}
template<class F> BOOL call(DWORD id, F operation) noexcept {
    try {
        auto writer = find(id);
        if (!writer) return FALSE;
        std::lock_guard<std::mutex> lock(writer->apiMutex);
        return operation(*writer) ? TRUE : FALSE;
    } catch (const std::exception& error) {
        OutputDebugStringA((std::string("Write_TSReplac: ") + error.what() + "\n").c_str());
        return FALSE;
    } catch (...) { return FALSE; }
}
bool copyString(const std::wstring& value, wchar_t* buffer, DWORD* length) {
    if (!length) return false;
    DWORD required = static_cast<DWORD>(value.size() + 1);
    DWORD available = buffer ? *length : 0;
    *length = required;
    if (!buffer) return true;
    if (available < required) return false;
    std::copy(value.c_str(), value.c_str() + required, buffer);
    return true;
}
} // namespace tsr

using namespace tsr;
extern "C" {
BOOL WINAPI GetPlugInName(wchar_t* name, DWORD* length) noexcept {
    try { return copyString(L"tsreplace 映像圧縮TS出力 PlugIn", name, length); } catch (...) { return FALSE; }
}
void WINAPI Setting(HWND parent) noexcept {
    try {
        auto path = iniPath();
        if (!fs::exists(path)) {
            // Profile APIs recognize UTF-16LE. Preserve non-ASCII executable paths.
            Handle ini(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
            std::wstring text = L"\xFEFF[SET]\r\nHostPath=TSReplacHost.exe\r\nTsreplaceOptions=\r\nEncoderPath=\r\nEncoderOptions=\r\nBuiltinBitrateKbps=4000\r\nBuiltinGop=60\r\nBuiltinThreads=0\r\nQueueMiB=64\r\nStopTimeoutSec=60\r\nWriteStateFile=0\r\n";
            if (ini) writeAll(ini.value, reinterpret_cast<const BYTE*>(text.data()), text.size() * sizeof(wchar_t));
        }
        ShellExecuteW(parent, L"open", L"notepad.exe", quote(path).c_str(), nullptr, SW_SHOWNORMAL);
    } catch (...) {}
}
BOOL WINAPI CreateCtrl(DWORD* id) noexcept {
    if (!id) return FALSE;
    try {
        auto writer = std::make_shared<Writer>();
        std::lock_guard<std::mutex> lock(controlsMutex);
        do { ++nextId; } while (!nextId || controls.count(nextId));
        controls.emplace(nextId, std::move(writer));
        *id = nextId;
        return TRUE;
    } catch (...) { return FALSE; }
}
BOOL WINAPI DeleteCtrl(DWORD id) noexcept {
    try {
        std::shared_ptr<Writer> writer;
        { std::lock_guard<std::mutex> lock(controlsMutex); auto it = controls.find(id); if (it == controls.end()) return FALSE; writer = std::move(it->second); controls.erase(it); }
        std::lock_guard<std::mutex> lock(writer->apiMutex);
        return writer->stop();
    } catch (...) { return FALSE; }
}
BOOL WINAPI StartSave(DWORD id, const wchar_t* name, BOOL overwrite, ULONGLONG /*createSize*/) noexcept {
    return call(id, [&](Writer& w) { return w.start(name, overwrite != FALSE); });
}
BOOL WINAPI StopSave(DWORD id) noexcept { return call(id, [](Writer& w) { return w.stop(); }); }
BOOL WINAPI GetSaveFilePath(DWORD id, wchar_t* path, DWORD* length) noexcept {
    return call(id, [&](Writer& w) { return copyString(w.path(), path, length); });
}
BOOL WINAPI AddTSBuff(DWORD id, BYTE* data, DWORD size, DWORD* consumed) noexcept {
    if (consumed) *consumed = 0;
    return call(id, [&](Writer& w) { return w.add(data, size, consumed); });
}
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    // The static CRT needs thread attach/detach notifications.
    if (reason == DLL_PROCESS_ATTACH) moduleHandle = instance;
    return TRUE;
}
}
