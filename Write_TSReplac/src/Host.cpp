#include "HostPipeline.h"
#include "HostProtocol.h"
#include <fstream>
#include <iostream>
#include <sstream>

using namespace tsr;

namespace {
// Fixed for this recording before worker/watchdog use; never reloaded during finalization.
bool writeStateFile = false;
// Another process reading the state file makes the atomic replacement fail, even when it
// shares delete access. Retry, then fall back to rewriting the file in place.
bool state(const std::wstring& path, const char* status, DWORD timeout) {
    if (!writeStateFile) return true;
    const auto target = path + L".state.txt";
    const auto temporary = target + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    const auto contents = std::string(status) + "\n" + std::to_string(GetCurrentProcessId()) + "\n";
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
void failure(const std::wstring& path) noexcept {
    try {
        std::ofstream file(fs::path(path + L".failed.txt"), std::ios::binary | std::ios::trunc);
        file << "Recording did not finish successfully. See .tsreplace.log and .core.log.\r\n";
        file.close();
        state(path, "FAILED", 2000);
    } catch (...) {}
}
bool reply(HANDLE pipe, bool ok, const void* payload = nullptr, DWORD size = 0) {
    Packet p; p.operation = ok ? 0 : 1; p.bytes = size;
    return blockingTransfer(pipe, &p, sizeof(p), true) &&
        (!size || blockingTransfer(pipe, const_cast<void*>(payload), size, true));
}
int waitForRecording(const wchar_t* filename, DWORD timeout) {
    const auto deadline = GetTickCount64() + timeout;
    auto read = [filename](std::string& status, DWORD& pid) {
        Handle file(CreateFileW((std::wstring(filename) + L".state.txt").c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
        char buffer[128]{};
        DWORD bytes = 0;
        if (file) ReadFile(file.value, buffer, sizeof(buffer) - 1, &bytes, nullptr);
        file.reset();
        std::istringstream contents(std::string(buffer, bytes));
        return static_cast<bool>(contents >> status >> pid);
    };
    while (GetTickCount64() < deadline) {
        std::string status;
        DWORD pid = 0;
        if (read(status, pid)) {
            if (status == "COMPLETED") return 0;
            if (status == "FAILED") return 1;
            Handle host(OpenProcess(SYNCHRONIZE, FALSE, pid));
            const bool gone = host ? WaitForSingleObject(host.value, 0) == WAIT_OBJECT_0 : GetLastError() == ERROR_INVALID_PARAMETER;
            // The Host may have published its final state and exited after the read above.
            if (gone) return read(status, pid) && status == "COMPLETED" ? 0 : 1;
        }
        Sleep(50);
    }
    return 2;
}
struct Watchdog {
    Handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::thread thread;
    Watchdog(const std::wstring& path, DWORD timeout) {
        if (!done) throw std::runtime_error("create watchdog event");
        thread = std::thread([path, timeout, event = done.value] {
            if (WaitForSingleObject(event, timeout) != WAIT_OBJECT_0) {
                failure(path);
                TerminateProcess(GetCurrentProcess(), ERROR_TIMEOUT);
            }
        });
    }
    ~Watchdog() { disarm(); }
    void disarm() { SetEvent(done.value); if (thread.joinable()) thread.join(); }
};
}

int wmain(int argc, wchar_t** argv) {
    moduleHandle = GetModuleHandleW(nullptr);
    if (argc >= 3 && std::wstring(argv[1]) == L"--wait") {
        DWORD seconds = 600;
        // The CLI defaults to the Write DLL's INI rather than TSReplacHost.ini.
        configOverride = modulePath().parent_path() / L"Write_TSReplac.ini";
        bool hasTimeout = false, hasIni = false;
        for (int i = 3; i < argc; ++i) {
            const std::wstring option(argv[i]);
            if (i + 1 >= argc) return 3;
            if (option == L"--timeout" && !hasTimeout) {
                wchar_t* end = nullptr;
                const auto number = wcstoul(argv[++i], &end, 10);
                if (!number || !end || *end || number > 86400) return 3;
                seconds = number;
                hasTimeout = true;
            } else if (option == L"--ini" && !hasIni) {
                configOverride = fs::absolute(argv[++i]);
                hasIni = true;
            } else return 3;
        }
        if (!stateFilesEnabled()) {
            fwprintf(stderr, L"State file output is disabled. Set [SET] WriteStateFile=1 in \"%ls\" to use --wait.\n", iniPath().c_str());
            return 5;
        }
        return waitForRecording(argv[2], seconds * 1000);
    }
    if (argc != 5 || std::wstring(argv[1]) != L"--pipe" || std::wstring(argv[3]) != L"--ini") return 3;
    configOverride = argv[4];
    // A Host is dedicated to one recording. Its descendants inherit this job;
    // unloading the Write DLL never closes the job or kills a finishing recording.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
        !AssignProcessToJobObject(job, GetCurrentProcess())) return 4;
    // Keep the job handle until process exit. Closing it here would kill this Host.
    Handle channel(CreateFileW(argv[2], GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!channel) return 4;
    std::wstring path;
    std::unique_ptr<Writer> owner;
    try {
        owner = std::make_unique<Writer>();
        auto& writer = *owner;
        bool started = false, acceptedFinish = false;
        DWORD stopTimeout = 60000;
        for (;;) {
            Packet p;
            if (!blockingTransfer(channel.value, &p, sizeof(p), false)) break;
            if (!valid(p)) break;
            std::vector<BYTE> body(p.bytes);
            if (p.bytes && !blockingTransfer(channel.value, body.data(), p.bytes, false)) break;
            if (p.operation == Start && !started && p.bytes >= 8 && p.bytes % sizeof(wchar_t) == 0) {
                DWORD overwrite = 0;
                memcpy(&overwrite, body.data(), sizeof(overwrite));
                auto filename = reinterpret_cast<const wchar_t*>(body.data() + sizeof(DWORD));
                const auto characters = (body.size() - sizeof(DWORD)) / sizeof(wchar_t);
                if (filename[characters - 1] || wcsnlen(filename, characters) != characters - 1) break;
                if (!writer.start(filename, overwrite != 0)) { reply(channel.value, false); return 1; }
                started = true;
                path = writer.path();
                stopTimeout = writer.stopTimeout();
                writeStateFile = writer.writesStateFile();
                DeleteFileW((path + L".failed.txt").c_str());
                // An overwritten TS must not retain a previous recording's COMPLETED state.
                if (!writeStateFile && !DeleteFileW((path + L".state.txt").c_str())) {
                    const auto error = GetLastError();
                    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                        throw std::runtime_error("remove previous recording state");
                }
                // Nothing is captured yet, and a stale COMPLETED state must not survive.
                if (!state(path, "RECORDING", 2000)) throw std::runtime_error("publish recording state");
                if (!reply(channel.value, true, path.c_str(), static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t)))) break;
            } else if (p.operation == Data && started && p.bytes) {
                DWORD consumed = 0;
                bool ok = writer.add(body.data(), p.bytes, &consumed) && consumed == p.bytes;
                if (!reply(channel.value, ok) || !ok) break;
            } else if (p.operation == Finish && started && !p.bytes) {
                acceptedFinish = writer.seal();
                reply(channel.value, acceptedFinish);
                break;
            } else { reply(channel.value, false); break; }
        }
        channel.reset();
        if (!started) return 1;
        // Disconnect/crash without Finish also seals captured input, but is reported as failed.
        writer.seal();
        Watchdog watchdog(path, stopTimeout);
        state(path, "FINALIZING", 500); // Informational; never give up captured input because of it.
        bool ok = writer.stop() && acceptedFinish;
        watchdog.disarm(); // The recording is settled; only its state remains to be published.
        if (ok) state(path, "COMPLETED", 10000); else failure(path);
        return ok ? 0 : 1;
    } catch (...) {
        if (!path.empty()) failure(path);
        // Never unwind through a possibly blocked encoder destructor on a fatal Host error.
        TerminateProcess(GetCurrentProcess(), 1);
        return 1;
    }
}
