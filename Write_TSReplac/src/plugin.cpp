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

namespace {
namespace fs = std::filesystem;
HMODULE moduleHandle;
constexpr wchar_t defaultEncoderOptions[] = L"-i - --input-format mpegts --tff --vpp-deinterlace normal -c h264 --icq 23 --gop-len 90 --output-format mpegts -o -";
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
fs::path modulePath() {
    std::vector<wchar_t> path(32768);
    DWORD n = GetModuleFileNameW(moduleHandle, path.data(), static_cast<DWORD>(path.size()));
    if (!n || n == path.size()) throw std::runtime_error("module path");
    return fs::path(std::wstring(path.data(), n));
}
fs::path iniPath() { auto path = modulePath(); return path.replace_extension(L".ini"); }
std::wstring readSetting(const wchar_t* key, const wchar_t* fallback) {
    std::vector<wchar_t> value(32768);
    DWORD n = GetPrivateProfileStringW(L"SET", key, fallback, value.data(), static_cast<DWORD>(value.size()), iniPath().c_str());
    if (n >= value.size() - 1) throw std::runtime_error("INI value too long");
    return std::wstring(value.data(), n);
}
fs::path resolve(const std::wstring& value) {
    fs::path path(value);
    return path.is_absolute() ? path : modulePath().parent_path() / path;
}
std::wstring quote(const fs::path& path) {
    // Executable paths cannot contain quotes. They name a file, not a shell command.
    if (path.native().find(L'"') != std::wstring::npos) throw std::runtime_error("quoted path");
    return L"\"" + path.native() + L"\"";
}
bool writeAll(HANDLE handle, const BYTE* data, size_t size) {
    while (size) {
        DWORD written = 0;
        if (!WriteFile(handle, data, static_cast<DWORD>(std::min<size_t>(size, 1024 * 1024)), &written, nullptr) || !written) return false;
        data += written;
        size -= written;
    }
    return true;
}
struct Config {
    fs::path tsreplace, encoder;
    std::wstring options, encoderOptions;
    size_t capacity;
    DWORD timeout;
    Config() {
        tsreplace = resolve(readSetting(L"TsreplacePath", L"tsreplace.exe"));
        encoder = resolve(readSetting(L"EncoderPath", L"QSVEncC64.exe"));
        options = readSetting(L"TsreplaceOptions", L"");
        encoderOptions = readSetting(L"EncoderOptions", defaultEncoderOptions);
        capacity = static_cast<size_t>(std::clamp(GetPrivateProfileIntW(L"SET", L"QueueMiB", 64, iniPath().c_str()), 1u, 1024u)) * 1024 * 1024;
        timeout = std::clamp(GetPrivateProfileIntW(L"SET", L"StopTimeoutSec", 60, iniPath().c_str()), 1u, 600u) * 1000;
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
        }
        LocalFree(args);
        if (invalid) throw std::runtime_error("reserved option");
    }
};
class Writer {
public:
    // Public calls are serialized per control. Workers never acquire this mutex.
    std::mutex apiMutex;
    ~Writer() { stop(); }
    bool start(const wchar_t* name, bool overwrite) {
        if (!name || !*name) return false;
        stop();
        config = std::make_unique<Config>();
        if (!fs::is_regular_file(config->tsreplace) || !fs::is_regular_file(config->encoder)) return false;
        failed = false;
        stopping = false;
        accepted = sent = produced = 0;
        savePath.clear();
        fs::path requested(name);
        if (!requested.parent_path().empty()) fs::create_directories(requested.parent_path());
        for (int i = 0; i < 1000; ++i) {
            fs::path path = requested;
            if (i) path = requested.parent_path() / (requested.stem().native() + L"-(" + std::to_wstring(i) + L")" + requested.extension().native());
            output.reset(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, overwrite ? CREATE_ALWAYS : CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (output) { savePath = path.native(); break; }
            if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) return false;
        }
        if (!output) return false;
        log.reset(CreateFileW((savePath + L".tsreplace.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!log) { output.reset(); return false; }
        note("Starting tsreplace; input accounting uses original TS bytes.\r\n");
        if (!launch()) {
            fail("Failed to launch tsreplace/job/pipes", GetLastError());
            finishResources();
            return false;
        }
        active = true;
        try {
            sender = std::thread([this] { guarded([this] { sendLoop(); }); });
            receiver = std::thread([this] { guarded([this] { receiveLoop(); }); });
            logger = std::thread([this] { guarded([this] { logLoop(); }); });
        } catch (...) {
            fail("Failed to create worker thread", 0);
            stop();
            return false;
        }
        return true;
    }
    bool add(const BYTE* data, DWORD size, DWORD* consumed) {
        if (!consumed) return false;
        *consumed = 0;
        if (!active || !data || !size || failed) return false;
        if (WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT) {
            fail("tsreplace exited before input EOF", 0);
            return false;
        }
        std::unique_lock<std::mutex> lock(queueMutex);
        if (stopping || failed) return false;
        if (size > config->capacity - queued) {
            lock.unlock();
            fail("Input queue full; recording cannot keep up", 0);
            return false;
        }
        queue.emplace_back(data, data + size);
        queued += size;
        accepted += size;
        *consumed = size;
        lock.unlock();
        queueChanged.notify_one();
        return true;
    }
    bool stop() {
        if (!active) return !failed;
        { std::lock_guard<std::mutex> lock(queueMutex); stopping = true; }
        queueChanged.notify_all();
        const ULONGLONG deadline = GetTickCount64() + config->timeout;
        if (failed) abortWorkers();
        // The sender closes stdin only after all accepted input has been delivered.
        if (!waitThread(sender, deadline)) { fail("Timeout draining input", 0); abortWorkers(); }
        if (sender.joinable()) sender.join();
        input.reset(); // Also needed if sender creation failed.
        DWORD remaining = timeLeft(deadline);
        if (WaitForSingleObject(process.value, remaining) != WAIT_OBJECT_0) {
            fail("Timeout waiting for tsreplace", 0);
            abortWorkers();
        }
        DWORD exitCode = STILL_ACTIVE;
        if (!GetExitCodeProcess(process.value, &exitCode) || exitCode != 0) fail("tsreplace returned nonzero exit code", exitCode);
        if (!waitThread(receiver, deadline) || !waitThread(logger, deadline)) {
            fail("Timeout draining output/log pipes", 0);
            abortWorkers();
        }
        if (receiver.joinable()) receiver.join();
        if (logger.joinable()) logger.join();
        if (sent != accepted) fail("Accepted input was not completely sent", 0);
        if (produced == 0 || produced % 188 != 0) fail("Output is empty or not a whole number of TS packets", 0);
        if (!FlushFileBuffers(output.value)) fail("Flush output failed", GetLastError());
        note("Summary: accepted=" + std::to_string(accepted.load()) + " sent=" + std::to_string(sent.load()) + " output=" + std::to_string(produced.load()) + " status=" + (failed ? "FAILED\r\n" : "OK\r\n"));
        if (failed) {
            Handle marker(CreateFileW((savePath + L".failed.txt").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
            const std::string message = "Incomplete recording. See the .tsreplace.log file. Accepted asynchronous input cannot be replayed.\r\n";
            if (marker) writeAll(marker.value, reinterpret_cast<const BYTE*>(message.data()), message.size());
        } else {
            DeleteFileW((savePath + L".failed.txt").c_str());
        }
        active = false;
        finishResources();
        return !failed;
    }
    const std::wstring& path() const { return savePath; }
private:
    std::unique_ptr<Config> config;
    Handle process, job, input, stream, errors, output, log;
    std::thread sender, receiver, logger;
    std::mutex queueMutex, logMutex;
    std::condition_variable queueChanged;
    std::deque<std::vector<BYTE>> queue;
    size_t queued = 0; // Includes the block currently being sent.
    bool active = false, stopping = false;
    std::atomic<bool> failed{false};
    std::atomic<unsigned long long> accepted{0}, sent{0}, produced{0};
    std::wstring savePath;
    void note(const std::string& message) {
        std::lock_guard<std::mutex> lock(logMutex);
        if (log && !writeAll(log.value, reinterpret_cast<const BYTE*>(message.data()), message.size())) failed = true;
    }
    void fail(const char* message, DWORD error) {
        failed = true;
        note(std::string("ERROR: ") + message + " (code=" + std::to_string(error) + ")\r\n");
        queueChanged.notify_all();
    }
    template<class F> void guarded(F operation) noexcept {
        try { operation(); } catch (...) { failed = true; queueChanged.notify_all(); }
    }
    static DWORD timeLeft(ULONGLONG deadline) {
        auto now = GetTickCount64();
        return now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
    }
    static bool waitThread(std::thread& thread, ULONGLONG deadline) {
        return !thread.joinable() || WaitForSingleObject(thread.native_handle(), timeLeft(deadline)) == WAIT_OBJECT_0;
    }
    void abortWorkers() {
        if (job) TerminateJobObject(job.value, ERROR_OPERATION_ABORTED);
        if (sender.joinable()) CancelSynchronousIo(sender.native_handle());
        if (receiver.joinable()) CancelSynchronousIo(receiver.native_handle());
        if (logger.joinable()) CancelSynchronousIo(logger.native_handle());
        queueChanged.notify_all();
    }
    void finishResources() {
        job.reset(); process.reset(); input.reset(); stream.reset(); errors.reset(); output.reset(); log.reset();
        std::lock_guard<std::mutex> lock(queueMutex);
        queue.clear(); queued = 0;
    }
    bool launch() {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        Handle childIn, childOut, childErr;
        HANDLE a = nullptr, b = nullptr;
        if (!CreatePipe(&a, &b, &sa, 65536)) return false;
        childIn.reset(a); input.reset(b);
        if (!SetHandleInformation(input.value, HANDLE_FLAG_INHERIT, 0)) return false;
        if (!CreatePipe(&a, &b, &sa, 65536)) return false;
        stream.reset(a); childOut.reset(b);
        if (!SetHandleInformation(stream.value, HANDLE_FLAG_INHERIT, 0)) return false;
        if (!CreatePipe(&a, &b, &sa, 65536)) return false;
        errors.reset(a); childErr.reset(b);
        if (!SetHandleInformation(errors.value, HANDLE_FLAG_INHERIT, 0)) return false;
        job.reset(CreateJobObjectW(nullptr, nullptr));
        if (!job) return false;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return false;
        // Inherit only the three child pipe endpoints; never EDCB's other handles.
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<BYTE> storage(bytes);
        auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) return false;
        struct AttributeGuard { LPPROC_THREAD_ATTRIBUTE_LIST p; ~AttributeGuard() { DeleteProcThreadAttributeList(p); } } guard{attributes};
        HANDLE inherited[]{childIn.value, childOut.value, childErr.value};
        if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr)) return false;
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = childIn.value;
        startup.StartupInfo.hStdOutput = childOut.value;
        startup.StartupInfo.hStdError = childErr.value;
        startup.lpAttributeList = attributes;
        auto command = quote(config->tsreplace) + L" -i - -o - " + config->options + L" -e " + quote(config->encoder) + L" " + config->encoderOptions;
        if (command.size() >= 32767) { SetLastError(ERROR_BAD_LENGTH); return false; }
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(config->tsreplace.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, modulePath().parent_path().c_str(), &startup.StartupInfo, &pi)) return false;
        process.reset(pi.hProcess);
        Handle thread(pi.hThread);
        if (!AssignProcessToJobObject(job.value, process.value) || ResumeThread(thread.value) == static_cast<DWORD>(-1)) {
            DWORD error = GetLastError();
            TerminateProcess(process.value, ERROR_OPERATION_ABORTED);
            SetLastError(error);
            return false;
        }
        return true;
    }
    void sendLoop() {
        for (;;) {
            std::vector<BYTE> block;
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                queueChanged.wait(lock, [this] { return failed || stopping || !queue.empty(); });
                if (failed || queue.empty()) break;
                block = std::move(queue.front()); queue.pop_front();
            }
            if (!writeAll(input.value, block.data(), block.size())) { fail("Encoder input pipe failed", GetLastError()); break; }
            sent += block.size();
            { std::lock_guard<std::mutex> lock(queueMutex); queued -= block.size(); }
        }
        input.reset();
    }
    void receiveLoop() {
        BYTE buffer[188 * 1024];
        DWORD count = 0;
        while (ReadFile(stream.value, buffer, sizeof(buffer), &count, nullptr) && count) {
            if (!writeAll(output.value, buffer, count)) { fail("Output write failed", GetLastError()); return; }
            produced += count;
        }
        DWORD error = GetLastError();
        if (error != ERROR_BROKEN_PIPE && error != ERROR_SUCCESS) fail("Output pipe read failed", error);
    }
    void logLoop() {
        BYTE buffer[8192];
        DWORD count = 0;
        while (ReadFile(errors.value, buffer, sizeof(buffer), &count, nullptr) && count)
            note(std::string(reinterpret_cast<char*>(buffer), count));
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
} // namespace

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
            std::wstring text = L"\xFEFF[SET]\r\nTsreplacePath=tsreplace.exe\r\nTsreplaceOptions=\r\nEncoderPath=QSVEncC64.exe\r\nEncoderOptions=";
            text += defaultEncoderOptions;
            text += L"\r\nQueueMiB=64\r\nStopTimeoutSec=60\r\n";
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
