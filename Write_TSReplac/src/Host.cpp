#include "HostPipeline.h"
#include "HostProtocol.h"
#include <fstream>
#include <iostream>
#include <sstream>

using namespace tsr;

namespace {
// Fixed for this recording before worker/watchdog use; never reloaded during finalization.
bool writeStateFile = false;
std::mutex stateFileMutex;
bool state(const NativeString& path, const char* status, DWORD timeout) {
    if (!writeStateFile) return true;
    std::lock_guard<std::mutex> lock(stateFileMutex);
    return replaceFile(sidecar(path, TSR_T(".state.txt")), std::string(status) + "\n" + std::to_string(processId()) + "\n", timeout);
}
void failure(const NativeString& path) noexcept {
    try {
        {
            std::lock_guard<std::mutex> lock(stateFileMutex);
            std::ofstream file(sidecar(path, TSR_T(".failed.txt")), std::ios::binary | std::ios::trunc);
            file << logText("Recording did not finish successfully. See .tsreplace.log and .core.log.\r\n");
            file.close();
        }
        state(path, "FAILED", 2000);
    } catch (...) {}
}
bool reply(const Handle& pipe, bool ok, const void* payload = nullptr, DWORD size = 0) {
    Packet p; p.operation = ok ? 0 : 1; p.bytes = size;
    return blockingTransfer(pipe, &p, sizeof(p), true) &&
        (!size || blockingTransfer(pipe, const_cast<void*>(payload), size, true));
}
int waitForRecording(const NativeChar* filename, DWORD timeout) {
    const auto deadline = tickMs() + timeout;
    const auto stateFile = sidecar(filename, TSR_T(".state.txt"));
    auto read = [&stateFile](std::string& status, DWORD& pid) {
        std::istringstream contents(readSmallFile(stateFile));
        return static_cast<bool>(contents >> status >> pid);
    };
    while (tickMs() < deadline) {
        std::string status;
        DWORD pid = 0;
        if (read(status, pid)) {
            if (status == "COMPLETED") return 0;
            if (status == "FAILED") return 1;
            // The Host may have published its final state and exited after the read above.
            if (processGone(pid)) return read(status, pid) && status == "COMPLETED" ? 0 : 1;
        }
        sleepMs(50);
    }
    return 2;
}
struct Watchdog {
    Event done;
    std::thread thread;
    Watchdog(const NativeString& path, DWORD timeout) {
        thread = std::thread([this, path, timeout] {
            if (!done.wait(timeout)) {
                failure(path);
                terminateHost(timeoutExitCode);
            }
        });
    }
    ~Watchdog() { disarm(); }
    void disarm() { done.set(); if (thread.joinable()) thread.join(); }
};
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    moduleHandle = GetModuleHandleW(nullptr);
#else
int main(int argc, char** argv) {
    hostProgram = true;
#endif
    if (argc >= 3 && NativeString(argv[1]) == TSR_T("--wait")) {
        DWORD seconds = 600;
        configOverride = pluginIniPath();
        bool hasTimeout = false, hasIni = false;
        for (int i = 3; i < argc; ++i) {
            const NativeString option(argv[i]);
            if (i + 1 >= argc) return 3;
            if (option == TSR_T("--timeout") && !hasTimeout) {
                const NativeString value(argv[++i]);
                size_t used = 0;
                try { seconds = static_cast<DWORD>((std::clamp)(std::stol(value, &used), 0l, 86401l)); } catch (const std::exception&) {}
                if (!used || used != value.size() || !seconds || seconds > 86400) return 3;
                hasTimeout = true;
            } else if (option == TSR_T("--ini") && !hasIni) {
                configOverride = fs::absolute(argv[++i]);
                hasIni = true;
            } else return 3;
        }
        if (!stateFilesEnabled()) {
            printError(TSR_T("State file output is disabled. Set [SET] WriteStateFile=1 in \"") + iniPath().native() + TSR_T("\" to use --wait.\n"));
            return 5;
        }
        return waitForRecording(argv[2], seconds * 1000);
    }
    if (argc != 5 || NativeString(argv[1]) != TSR_T("--pipe") || NativeString(argv[3]) != TSR_T("--ini")) return 3;
    configOverride = argv[4];
    if (!ownChildren()) return 4;
    Handle channel = openChannel(argv[2]);
    if (!channel) return 4;
    NativeString path;
    std::unique_ptr<Writer> owner;
    try {
        owner = std::make_unique<Writer>();
        auto& writer = *owner;
        bool started = false, acceptedFinish = false;
        DWORD stopTimeout = 60000;
        for (;;) {
            Packet p;
            if (!blockingTransfer(channel, &p, sizeof(p), false)) break;
            if (!valid(p)) break;
            std::vector<BYTE> body(p.bytes);
            if (p.bytes && !blockingTransfer(channel, body.data(), p.bytes, false)) break;
            if (p.operation == Start && !started && p.bytes >= sizeof(DWORD) + 2 * sizeof(NativeChar) && p.bytes % sizeof(NativeChar) == 0) {
                DWORD overwrite = 0;
                memcpy(&overwrite, body.data(), sizeof(overwrite));
                auto filename = reinterpret_cast<const NativeChar*>(body.data() + sizeof(DWORD));
                const auto characters = (body.size() - sizeof(DWORD)) / sizeof(NativeChar);
                if (filename[characters - 1] || NativeString(filename).size() != characters - 1) break;
                if (!writer.start(filename, overwrite != 0)) { reply(channel, false); return 1; }
                started = true;
                path = writer.path();
                stopTimeout = writer.stopTimeout();
                writeStateFile = writer.writesStateFile();
                removeFile(sidecar(path, TSR_T(".failed.txt")));
                // An overwritten TS must not retain a previous recording's COMPLETED state.
                if (!writeStateFile && !removeFile(sidecar(path, TSR_T(".state.txt")))) throw std::runtime_error("remove previous recording state");
                // Nothing is captured yet, and a stale COMPLETED state must not survive.
                if (!state(path, "RECORDING", 2000)) throw std::runtime_error("publish recording state");
                if (!reply(channel, true, path.c_str(), static_cast<DWORD>((path.size() + 1) * sizeof(NativeChar)))) break;
            } else if (p.operation == Data && started && p.bytes) {
                DWORD consumed = 0;
                bool ok = writer.add(body.data(), p.bytes, &consumed) && consumed == p.bytes;
                if (!reply(channel, ok) || !ok) break;
            } else if (p.operation == Finish && started && !p.bytes) {
                acceptedFinish = writer.seal();
                reply(channel, acceptedFinish);
                break;
            } else { reply(channel, false); break; }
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
        terminateHost(1);
        return 1;
    }
}
