#pragma once
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define TSR_T(text) L##text
namespace tsr {
namespace fs = std::filesystem;
using NativeChar = wchar_t;
using NativeString = std::wstring;
inline HMODULE moduleHandle;
inline fs::path configOverride;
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

// ---- Module, settings and strings ----
inline fs::path modulePath() {
    std::vector<wchar_t> path(32768);
    DWORD n = GetModuleFileNameW(moduleHandle, path.data(), static_cast<DWORD>(path.size()));
    if (!n || n == path.size()) throw std::runtime_error("module path");
    return fs::path(std::wstring(path.data(), n));
}
inline fs::path iniPath() { if (!configOverride.empty()) return configOverride; auto path = modulePath(); return path.replace_extension(L".ini"); }
// The CLI uses the Write DLL's INI rather than TSReplacHost.ini.
inline fs::path pluginIniPath() { return modulePath().parent_path() / L"Write_TSReplac.ini"; }
// Relative HostPath and EncoderPath values start here.
inline fs::path baseDirectory() { return iniPath().parent_path(); }
inline std::wstring readSetting(const wchar_t* key, const wchar_t* fallback) {
    std::vector<wchar_t> value(32768);
    DWORD n = GetPrivateProfileStringW(L"SET", key, fallback, value.data(), static_cast<DWORD>(value.size()), iniPath().c_str());
    if (n >= value.size() - 1) throw std::runtime_error("INI value too long");
    return std::wstring(value.data(), n);
}
inline unsigned readNumber(const wchar_t* key, int fallback) { return GetPrivateProfileIntW(L"SET", key, fallback, iniPath().c_str()); }
inline bool sameText(const std::wstring& a, const wchar_t* b) { return _wcsicmp(a.c_str(), b) == 0; }
inline std::vector<std::wstring> splitArguments(const std::wstring& line) {
    int count = 0;
    auto list = CommandLineToArgvW((L"program " + line).c_str(), &count);
    if (!list) throw std::runtime_error("options");
    std::vector<std::wstring> result(list + 1, list + count);
    LocalFree(list);
    return result;
}
inline std::wstring quote(const fs::path& path) {
    // Executable paths cannot contain quotes. They name a file, not a shell command.
    if (path.native().find(L'"') != std::wstring::npos) throw std::runtime_error("quoted path");
    return L"\"" + path.native() + L"\"";
}
inline std::wstring toNative(const wchar_t* text) { return text; }
inline std::wstring toWide(const std::wstring& text) { return text; }
inline void debugMessage(const std::string& text) { OutputDebugStringA(text.c_str()); }
inline void printError(const std::wstring& text) { fwprintf(stderr, L"%ls", text.c_str()); }

// ---- Time, events and threads ----
inline ULONGLONG tickMs() { return GetTickCount64(); }
inline void sleepMs(DWORD ms) { Sleep(ms); }
inline DWORD lastError() { return GetLastError(); }
inline DWORD processId() { return GetCurrentProcessId(); }
struct Event { // Stays set.
    Handle handle{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Event() { if (!handle) throw std::runtime_error("create event"); }
    void set() { SetEvent(handle.value); }
    bool wait(DWORD ms) { return WaitForSingleObject(handle.value, ms) == WAIT_OBJECT_0; }
};
struct Worker {
    std::thread thread;
    template<class F> void start(F operation) { thread = std::thread(std::move(operation)); }
    bool joinable() const { return thread.joinable(); }
    void join() { thread.join(); }
    bool wait(DWORD ms) { return !thread.joinable() || WaitForSingleObject(thread.native_handle(), ms) == WAIT_OBJECT_0; }
    void cancelIo() { if (thread.joinable()) CancelSynchronousIo(thread.native_handle()); }
};

// ---- Files ----
inline bool writeAll(HANDLE handle, const BYTE* data, size_t size) {
    while (size) {
        DWORD written = 0;
        if (!WriteFile(handle, data, static_cast<DWORD>(std::min<size_t>(size, 1024 * 1024)), &written, nullptr) || !written) return false;
        data += written;
        size -= written;
    }
    return true;
}
inline Handle createFile(const fs::path& path) {
    return Handle(CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
}
// Sets taken when another name has to be tried.
inline Handle createRecording(const fs::path& path, bool overwrite, bool& taken) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, overwrite ? CREATE_ALWAYS : CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    taken = file == INVALID_HANDLE_VALUE && (GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS);
    return Handle(file);
}
inline bool flushFile(const Handle& file) { return FlushFileBuffers(file.value) != FALSE; }
// Also succeeds if there is no such file.
inline bool removeFile(const fs::path& path) {
    return DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
}
inline fs::path sidecar(const std::wstring& recording, const wchar_t* suffix) { return recording + suffix; }
inline std::string logText(const std::string& text) { return text; }
// Another process reading the file makes the atomic replacement fail, even when it
// shares delete access. Retry, then fall back to rewriting the file in place.
inline bool replaceFile(const fs::path& target, const std::string& contents, DWORD timeout) {
    static std::atomic<unsigned long> serial{0};
    const auto temporary = target.native() + L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++serial) + L".tmp";
    const auto bytes = reinterpret_cast<const BYTE*>(contents.data());
    const auto started = GetTickCount64();
    for (;;) {
        bool written = false;
        {
            Handle file(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
            written = file && writeAll(file.value, bytes, contents.size());
        }
        if (written && MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        const auto elapsed = GetTickCount64() - started;
        if (elapsed >= 200) {
            // One write, then truncation: a concurrent reader always sees a complete status and PID first.
            Handle file(CreateFileW(target.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, 0, nullptr));
            if (file && writeAll(file.value, bytes, contents.size()) && SetEndOfFile(file.value)) {
                DeleteFileW(temporary.c_str());
                return true;
            }
        }
        if (elapsed >= timeout) {
            DeleteFileW(temporary.c_str());
            return false;
        }
        Sleep(10);
    }
}
inline std::string readSmallFile(const fs::path& path) {
    Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    char buffer[128]{};
    DWORD bytes = 0;
    if (file) ReadFile(file.value, buffer, sizeof(buffer) - 1, &bytes, nullptr);
    return std::string(buffer, bytes);
}

// ---- Pipes inside the Host ----
inline bool createPipe(Handle& read, Handle& write) {
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, nullptr, 65536)) return false;
    read.reset(rd); write.reset(wr);
    return true;
}
// The stream takes the handle over. Returns null on failure.
inline FILE* openStream(Handle& pipe, bool write) {
    int fd = _open_osfhandle(reinterpret_cast<intptr_t>(pipe.value), (write ? _O_WRONLY : _O_RDONLY) | _O_BINARY);
    if (fd < 0) return nullptr;
    pipe.release();
    FILE* stream = _fdopen(fd, write ? "wb" : "rb");
    if (!stream) _close(fd);
    return stream;
}
// Blocked calls end through Worker::cancelIo().
inline bool writePipe(const Handle& pipe, const BYTE* data, size_t size, Event&) { return writeAll(pipe.value, data, size); }
// Returns the number of bytes, zero at the end, or a negative value on failure.
inline int readPipe(const Handle& pipe, BYTE* data, size_t size, Event&) {
    DWORD count = 0;
    if (ReadFile(pipe.value, data, static_cast<DWORD>(size), &count, nullptr)) return static_cast<int>(count);
    return GetLastError() == ERROR_BROKEN_PIPE || GetLastError() == ERROR_SUCCESS ? 0 : -1;
}
// Carries the output of the built-in encoder to the tsreplace core, which opens it by name.
class ReplacementPipe {
public:
    bool create() {
        static std::atomic<unsigned long> pipeId{0};
        pipeName = L"\\\\.\\pipe\\Write_TSReplac_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(++pipeId);
        pipe.reset(CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 262144, 0, 0, nullptr));
        return static_cast<bool>(pipe);
    }
    const std::wstring& name() const { return pipeName; }
    // Waiting ends when either event is set.
    void connect(Event& abort, Event& coreDone) {
        Event event;
        OVERLAPPED ol{}; ol.hEvent = event.handle.value;
        if (!ConnectNamedPipe(pipe.value, &ol)) {
            DWORD error = GetLastError();
            if (error != ERROR_PIPE_CONNECTED) {
                if (error != ERROR_IO_PENDING || !complete(ol, abort, coreDone)) throw std::runtime_error("connect replacement pipe cancelled");
                DWORD ignored = 0;
                if (!GetOverlappedResult(pipe.value, &ol, &ignored, FALSE)) throw std::runtime_error("connect replacement pipe failed");
            }
        }
    }
    bool write(const BYTE* data, size_t size, Event& abort, Event& coreDone) {
        Event event;
        OVERLAPPED ol{}; ol.hEvent = event.handle.value;
        DWORD written = 0;
        if (!WriteFile(pipe.value, data, static_cast<DWORD>(size), &written, &ol)) {
            if (GetLastError() != ERROR_IO_PENDING || !complete(ol, abort, coreDone) ||
                !GetOverlappedResult(pipe.value, &ol, &written, FALSE)) return false;
        }
        return written == size;
    }
    // Closing the server end (endOfFile) delivers all buffered bytes to the client before EOF
    // without risking an indefinite synchronous block in FlushFileBuffers if the reader stalls.
    bool flush() { return static_cast<bool>(pipe); }
    void endOfFile() { pipe.reset(); }
    void close() { pipe.reset(); }
private:
    Handle pipe;
    std::wstring pipeName;
    bool complete(OVERLAPPED& ol, Event& abort, Event& coreDone) {
        HANDLE events[]{abort.handle.value, ol.hEvent, coreDone.handle.value};
        if (WaitForMultipleObjects(3, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
            CancelIoEx(pipe.value, &ol);
            WaitForSingleObject(ol.hEvent, INFINITE);
            return false;
        }
        return true;
    }
};

// ---- Host process ----
// A Host is dedicated to one recording. Its descendants inherit this job;
// unloading the Write DLL never closes the job or kills a finishing recording.
inline bool ownChildren() {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    // Keep the job handle until process exit. Closing it here would kill this Host.
    return job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
        AssignProcessToJobObject(job, GetCurrentProcess());
}
inline void terminateHost(DWORD code) { TerminateProcess(GetCurrentProcess(), code); }
constexpr DWORD timeoutExitCode = ERROR_TIMEOUT;
inline Handle openChannel(const wchar_t* name) {
    return Handle(CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr));
}
inline bool blockingTransfer(const Handle& channel, void* buffer, DWORD size, bool write) {
    auto ptr = static_cast<BYTE*>(buffer);
    while (size) {
        DWORD count = 0;
        if (!(write ? WriteFile(channel.value, ptr, size, &count, nullptr) : ReadFile(channel.value, ptr, size, &count, nullptr)) || !count) return false;
        ptr += count; size -= count;
    }
    return true;
}
inline bool processGone(DWORD pid) {
    Handle process(OpenProcess(SYNCHRONIZE, FALSE, pid));
    return process ? WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0 : GetLastError() == ERROR_INVALID_PARAMETER;
}

// ---- Plugin side of the connection ----
// Only the DLL uses overlapped I/O. No helper thread or code remains in an unloaded DLL.
inline bool transfer(const Handle& channel, void* buffer, DWORD size, bool write, DWORD timeout = 10000) {
    const HANDLE pipe = channel.value;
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
// Starts a Host connected to the channel. The Host keeps running when this process ends.
inline bool launchHost(const fs::path& host, Handle& channel) {
    static std::atomic<unsigned long> serial{0};
    const auto pipeName = L"\\\\.\\pipe\\TSReplacHost_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(++serial);
    constexpr DWORD bufferSize = 1024 * 1024;
    Handle pipe(CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, bufferSize, bufferSize, 0, nullptr));
    if (!pipe) return false;
    Event event;
    OVERLAPPED ol{}; ol.hEvent = event.handle.value;
    BOOL connected = ConnectNamedPipe(pipe.value, &ol);
    const DWORD connectError = connected ? ERROR_SUCCESS : GetLastError();
    if (!connected && connectError != ERROR_IO_PENDING && connectError != ERROR_PIPE_CONNECTED) return false;
    DWORD n = 0;
    auto cancel = [&] { CancelIoEx(pipe.value, &ol); GetOverlappedResult(pipe.value, &ol, &n, TRUE); };
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION pi{};
    try {
        auto command = quote(host) + L" --pipe " + quote(fs::path(pipeName)) + L" --ini " + quote(iniPath());
        if (!CreateProcessW(host.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, modulePath().parent_path().c_str(), &startup, &pi)) {
            if (connectError == ERROR_IO_PENDING) cancel();
            return false;
        }
    } catch (...) {
        if (connectError == ERROR_IO_PENDING) cancel(); // The OVERLAPPED is about to go away.
        throw;
    }
    // Closing a process handle does not terminate it. Host owns the finalization and child job.
    Handle process(pi.hProcess);
    CloseHandle(pi.hThread);
    if (connectError == ERROR_IO_PENDING) {
        HANDLE handles[]{event.handle.value, process.value};
        if (WaitForMultipleObjects(2, handles, FALSE, 10000) != WAIT_OBJECT_0) { cancel(); return false; }
        if (!GetOverlappedResult(pipe.value, &ol, &n, FALSE)) return false;
    }
    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipe.value, &clientPid) || clientPid != pi.dwProcessId) return false;
    channel.reset(pipe.release());
    return true;
}
} // namespace tsr
