#include "Common.h"
#include "HostProtocol.h"
#ifdef _WIN32
#include "SettingsDialog.h"
#define TSR_EXPORT // See exports.def.
#else
#define TSR_EXPORT __attribute__((visibility("default")))
#endif
namespace tsr {
#ifdef _WIN32
constexpr NativeChar defaultHost[] = L"TSReplacHost.exe";
#else
constexpr NativeChar defaultHost[] = "TSReplacHost";
#endif
class Writer {
public:
    std::mutex apiMutex;
    bool deleted = false; // apiMutexの下で確定し、検索済みの呼び出しも拒否する。
    ~Writer() { stop(); }
    bool start(const wchar_t* name, bool overwrite) {
        if (!name || !*name) return false;
        stop();
        savePath.clear();
        const auto configured = readSetting(TSR_T("HostPath"), defaultHost);
        const auto host = resolve(configured.empty() ? NativeString(defaultHost) : configured);
        if (!fs::is_regular_file(host)) throw std::runtime_error("HostPath does not name a file");
        if (!launchHost(host, channel)) { channel.reset(); return false; }
        const auto requestedName = fs::absolute(fs::path(toNative(name))).native();
        const size_t chars = requestedName.size() + 1;
        if (chars > 32768) { channel.reset(); return false; }
        std::vector<BYTE> data(sizeof(DWORD) + chars * sizeof(NativeChar));
        const DWORD flag = overwrite ? 1 : 0;
        memcpy(data.data(), &flag, sizeof(flag));
        memcpy(data.data() + sizeof(flag), requestedName.c_str(), chars * sizeof(NativeChar));
        std::vector<BYTE> reply;
        if (!request(Start, data.data(), static_cast<DWORD>(data.size()), reply) || reply.size() < sizeof(NativeChar) || reply.size() % sizeof(NativeChar)) {
            channel.reset(); return false;
        }
        NativeString saved(reinterpret_cast<const NativeChar*>(reply.data()), reply.size() / sizeof(NativeChar));
        if (saved.back() != 0) { channel.reset(); return false; }
        saved.pop_back();
        savePath = toWide(saved);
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
        // Host owns the finalization and its child processes.
        active = false; broken = false;
        channel.reset();
        return ok;
    }
    const std::wstring& path() const { return savePath; }
private:
    Handle channel;
    bool active = false, broken = false;
    std::wstring savePath;
    bool request(uint32_t op, const void* payload, DWORD size, std::vector<BYTE>& result) {
        Packet header; header.operation = op; header.bytes = size;
        if (!channel || !transfer(channel, &header, sizeof(header), true) ||
            (size && !transfer(channel, const_cast<void*>(payload), size, true)) ||
            !transfer(channel, &header, sizeof(header), false) || !valid(header)) return false;
        result.resize(header.bytes);
        if (header.bytes && !transfer(channel, result.data(), header.bytes, false)) return false;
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
template<class F> BOOL callWriter(const std::shared_ptr<Writer>& writer, F operation) {
    if (!writer) return FALSE;
    std::lock_guard<std::mutex> lock(writer->apiMutex);
    if (writer->deleted) return FALSE;
    return operation(*writer) ? TRUE : FALSE;
}
template<class F> BOOL call(DWORD id, F operation) noexcept {
    try {
        return callWriter(find(id), operation);
    } catch (const std::exception& error) {
        debugMessage(std::string("Write_TSReplac: ") + error.what() + "\n");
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
TSR_EXPORT BOOL WINAPI GetPlugInName(wchar_t* name, DWORD* length) noexcept {
    try { return copyString(L"tsreplace 映像圧縮TS出力 PlugIn", name, length); } catch (...) { return FALSE; }
}
#ifdef _WIN32
void WINAPI Setting(HWND parent) noexcept {
    try { showSettingsDialog(parent); }
    catch (...) { MessageBoxW(parent, L"設定画面を開けませんでした。", L"Write_TSReplac", MB_OK | MB_ICONERROR); }
}
#endif
TSR_EXPORT BOOL WINAPI CreateCtrl(DWORD* id) noexcept {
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
TSR_EXPORT BOOL WINAPI DeleteCtrl(DWORD id) noexcept {
    try {
        std::shared_ptr<Writer> writer;
        { std::lock_guard<std::mutex> lock(controlsMutex); auto it = controls.find(id); if (it == controls.end()) return FALSE; writer = std::move(it->second); controls.erase(it); }
        std::lock_guard<std::mutex> lock(writer->apiMutex);
        writer->deleted = true;
        return writer->stop();
    } catch (...) { return FALSE; }
}
TSR_EXPORT BOOL WINAPI StartSave(DWORD id, const wchar_t* name, BOOL overwrite, ULONGLONG /*createSize*/) noexcept {
    return call(id, [&](Writer& w) { return w.start(name, overwrite != FALSE); });
}
TSR_EXPORT BOOL WINAPI StopSave(DWORD id) noexcept { return call(id, [](Writer& w) { return w.stop(); }); }
TSR_EXPORT BOOL WINAPI GetSaveFilePath(DWORD id, wchar_t* path, DWORD* length) noexcept {
    return call(id, [&](Writer& w) { return copyString(w.path(), path, length); });
}
TSR_EXPORT BOOL WINAPI AddTSBuff(DWORD id, BYTE* data, DWORD size, DWORD* consumed) noexcept {
    if (consumed) *consumed = 0;
    return call(id, [&](Writer& w) { return w.add(data, size, consumed); });
}
#ifdef _WIN32
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    // The static CRT needs thread attach/detach notifications.
    if (reason == DLL_PROCESS_ATTACH) moduleHandle = instance;
    return TRUE;
}
#endif
}
