#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
struct Api {
    HMODULE dll;
    BOOL (WINAPI *name)(wchar_t*, DWORD*);
    BOOL (WINAPI *create)(DWORD*);
    BOOL (WINAPI *remove)(DWORD);
    BOOL (WINAPI *start)(DWORD, const wchar_t*, BOOL, ULONGLONG);
    BOOL (WINAPI *stop)(DWORD);
    BOOL (WINAPI *path)(DWORD, wchar_t*, DWORD*);
    BOOL (WINAPI *add)(DWORD, BYTE*, DWORD, DWORD*);
    explicit Api(const fs::path& p) {
        dll = LoadLibraryW(p.c_str()); check(dll != nullptr, "load DLL");
#define BIND(member, symbol) member = reinterpret_cast<decltype(member)>(GetProcAddress(dll, symbol)); check(member != nullptr, symbol)
        BIND(name, "GetPlugInName"); BIND(create, "CreateCtrl"); BIND(remove, "DeleteCtrl");
        BIND(start, "StartSave"); BIND(stop, "StopSave"); BIND(path, "GetSaveFilePath"); BIND(add, "AddTSBuff");
#undef BIND
        for (WORD i = 1; i <= 8; ++i) check(GetProcAddress(dll, MAKEINTRESOURCEA(i)) != nullptr, "ordinal export");
    }
    ~Api() { FreeLibrary(dll); }
    std::wstring saved(DWORD id) {
        DWORD n = 0; check(path(id, nullptr, &n) && n > 0, "path length");
        std::vector<wchar_t> b(n); check(path(id, b.data(), &n) != FALSE, "path"); return b.data();
    }
};
struct ControlGuard {
    Api& api;
    DWORD first = 0, second = 0;
    ~ControlGuard() { if (first) api.remove(first); if (second) api.remove(second); }
};
std::vector<BYTE> load(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<BYTE>(std::istreambuf_iterator<char>(in), {});
}
void setting(const fs::path& ini, const wchar_t* key, const std::wstring& value) {
    check(WritePrivateProfileStringW(L"SET", key, value.c_str(), ini.c_str()) != FALSE, "INI write");
}
int waitForHost(const fs::path& host, const fs::path& output, const fs::path& ini = {}) {
    std::wstring command = L"\"" + host.native() + L"\" --wait \"" + output.native() + L"\" --timeout 10";
    if (!ini.empty()) command += L" --ini \"" + ini.native() + L"\"";
    STARTUPINFOW si{sizeof(si)}; PROCESS_INFORMATION pi{};
    if (!CreateProcessW(host.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return 9;
    CloseHandle(pi.hThread);
    DWORD result = 9;
    if (WaitForSingleObject(pi.hProcess, 12000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &result);
    else TerminateProcess(pi.hProcess, 9);
    CloseHandle(pi.hProcess);
    return static_cast<int>(result);
}
int wmain(int argc, wchar_t** argv) {
    const bool parallel = argc == 6 && std::wstring(argv[1]) == L"--builtin-parallel";
    const bool builtin = parallel || (argc == 6 && std::wstring(argv[1]) == L"--builtin");
    if (builtin || (argc == 7 && std::wstring(argv[1]) == L"--real")) {
        try {
            auto dll = fs::absolute(argv[2]); auto ini = dll; ini.replace_extension(L".ini");
            setting(ini, L"HostPath", fs::absolute(argv[3]).native());
            setting(ini, L"EncoderPath", builtin ? L"" : fs::absolute(argv[4]).native());
            setting(ini, L"EncoderOptions", builtin ? L"" : L"-y -f mpegts -i - -copyts -start_at_zero -map 0:v:0 -an -c:v libx264 -preset veryfast -crf 28 -g 30 -f mpegts -");
            setting(ini, L"BuiltinBitrateKbps", L"1000");
            setting(ini, L"BuiltinThreads", L"2");
            setting(ini, L"TsreplaceOptions", L"--service 101");
            setting(ini, L"QueueMiB", L"64");
            setting(ini, L"StopTimeoutSec", L"30");
            setting(ini, L"WriteStateFile", L"1");
            Api api(dll); ControlGuard guard{api};
            DWORD& id = guard.first; DWORD& second = guard.second;
            check(api.create(&id), "create real pipeline");
            auto bytes = load(argv[builtin ? 4 : 5]); check(!bytes.empty(), "real input exists");
            auto output = fs::absolute(argv[builtin ? 5 : 6]);
            check(api.start(id, output.c_str(), FALSE, bytes.size()), "real start");
            if (parallel) {
                check(api.create(&second), "create second built-in pipeline");
                check(api.start(second, (output.native() + L".parallel.ts").c_str(), FALSE, bytes.size()), "parallel built-in start");
            }
            auto tick = GetTickCount64();
            for (size_t pos = 0; pos < bytes.size();) {
                auto size = static_cast<DWORD>(std::min<size_t>(188 * 256, bytes.size() - pos));
                DWORD consumed = 0;
                check(api.add(id, bytes.data() + pos, size, &consumed) && consumed == size, "real input enqueue");
                if (parallel) check(api.add(second, bytes.data() + pos, size, &consumed) && consumed == size, "parallel built-in enqueue");
                pos += size;
                // The generated fixture is eight seconds long; emulate live arrivals.
                auto due = tick + 8000ULL * pos / bytes.size();
                auto now = GetTickCount64(); if (due > now) Sleep(static_cast<DWORD>(due - now));
            }
            bool stopped = api.stop(id) != FALSE;
            if (parallel) stopped = api.stop(second) != FALSE && stopped;
            api.remove(id); id = 0;
            if (second) { api.remove(second); second = 0; }
            check(stopped, "real stop/drain (see output .tsreplace.log)");
            check(waitForHost(fs::absolute(argv[3]), output, ini) == 0, "Host completion");
            if (parallel) check(waitForHost(fs::absolute(argv[3]), fs::path(output.native() + L".parallel.ts"), ini) == 0, "parallel Host completion");
            std::cout << "PASS: real pipeline, elapsed_ms=" << GetTickCount64() - tick << "\n";
            return 0;
        } catch (const std::exception& e) { std::cerr << "FAIL: " << e.what() << "\n"; return 1; }
    }
    if (argc != 3) return 2;
    fs::path root;
    try {
        wchar_t temp[MAX_PATH]; GetTempPathW(MAX_PATH, temp);
        root = fs::path(temp) / (L"Write_TSReplac_Host_" + std::to_wstring(GetCurrentProcessId())) / L"空白 日本語";
        fs::create_directories(root);
        const auto dll = root / L"Write_TSReplac.dll";
        const auto host = root / L"TSReplacHost.exe";
        fs::copy_file(fs::absolute(argv[1]), dll);
        fs::copy_file(fs::absolute(argv[2]), host);
        auto ini = dll; ini.replace_extension(L".ini");
        { std::ofstream f(ini, std::ios::binary); f.write("\xff\xfe", 2); }
        setting(ini, L"StopTimeoutSec", L"2");
        setting(ini, L"WriteStateFile", L"1");
        setting(ini, L"BuiltinThreads", L"1");
        std::vector<fs::path> outputs;
        {
            Api api(dll); ControlGuard guard{api};
            DWORD nameLength = 0, count = 99;
            check(api.name(nullptr, &nameLength) && nameLength > 1, "name query");
            wchar_t tiny[1]; DWORD tinyLength = 1;
            check(!api.name(tiny, &tinyLength) && tinyLength == nameLength, "short name buffer");
            check(!api.create(nullptr) && !api.remove(9999), "invalid controls");
            check(!api.add(9999, nullptr, 1, &count) && count == 0, "invalid input count");
            check(api.create(&guard.first) && api.create(&guard.second), "create");
            const auto output = root / L"録画.ts";
            check(api.start(guard.first, output.c_str(), FALSE, 10000000), "start");
            check(api.start(guard.second, output.c_str(), FALSE, 0), "parallel duplicate start");
            outputs.push_back(api.saved(guard.first)); outputs.push_back(api.saved(guard.second));
            check(outputs[0] != outputs[1], "duplicate filename");
            auto tick = GetTickCount64();
            check(api.stop(guard.first), "seal first empty input");
            check(GetTickCount64() - tick < 500, "stop waits only for acknowledgement");
            check(api.remove(guard.second), "DeleteCtrl seals active input"); guard.second = 0;
            const auto relative = fs::path(L"host-relative-" + std::to_wstring(GetCurrentProcessId()) + L".ts");
            check(api.start(guard.first, relative.c_str(), FALSE, 0), "restart with relative path during finalization");
            check(api.saved(guard.first) == fs::absolute(relative).native(), "relative path uses client working directory");
            outputs.push_back(api.saved(guard.first));
            check(api.stop(guard.first), "stop restarted control");
            setting(ini, L"TsreplaceOptions", L"--output forbidden.ts");
            check(!api.start(guard.first, (root / L"bad.ts").c_str(), FALSE, 0), "reserved endpoint rejected");
            for (const auto options : {L"--service -12", L"--service 101abc", L"--service"}) {
                setting(ini, L"TsreplaceOptions", options);
                check(!api.start(guard.first, (root / L"bad.ts").c_str(), FALSE, 0), "invalid service rejected");
            }
            setting(ini, L"TsreplaceOptions", L"");
            setting(ini, L"EncoderPath", L"missing.exe");
            check(!api.start(guard.first, (root / L"bad.ts").c_str(), FALSE, 0), "missing encoder rejected");
            setting(ini, L"EncoderPath", L"");
            setting(ini, L"HostPath", L"missing.exe");
            check(!api.start(guard.first, (root / L"bad.ts").c_str(), FALSE, 0), "missing Host rejected");
        } // FreeLibrary before Host completion.
        for (const auto& output : outputs) {
            check(waitForHost(host, output) == 1, "empty TS fails asynchronously");
            check(fs::exists(output.native() + L".failed.txt"), "Host failure marker");
        }
        // Programs that keep the state file open must not stop the Host from finishing a recording.
        setting(ini, L"HostPath", L"TSReplacHost.exe");
        for (DWORD share : {FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_SHARE_READ}) {
            const auto held = root / (L"state-held-" + std::to_wstring(share) + L".ts");
            Api api(dll); ControlGuard guard{api};
            check(api.create(&guard.first) && api.start(guard.first, held.c_str(), FALSE, 0), "start with observed state");
            HANDLE reader = CreateFileW((held.native() + L".state.txt").c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, 0, nullptr);
            check(reader != INVALID_HANDLE_VALUE, "hold state file open");
            const bool stopped = api.stop(guard.first) != FALSE;
            std::string log;
            for (const auto deadline = GetTickCount64() + 8000; GetTickCount64() < deadline; Sleep(10)) {
                const auto bytes = load(held.native() + L".tsreplace.log");
                log.assign(bytes.begin(), bytes.end());
                if (log.find("StopTiming end:") != std::string::npos) break;
            }
            CloseHandle(reader);
            check(stopped && log.find("StopTiming end:") != std::string::npos, "Host finalizes while the state file is open");
            check(waitForHost(host, held) == 1, "final state published after contention");
            const auto bytes = load(held.native() + L".state.txt");
            check(std::string(bytes.begin(), bytes.end()).rfind("FAILED\n", 0) == 0, "final state contents");
        }
        // Legacy INIs without the key and an explicit zero both disable state output.
        for (int mode = 0; mode < 2; ++mode) {
            setting(ini, L"HostPath", L"TSReplacHost.exe");
            if (mode == 0) check(WritePrivateProfileStringW(L"SET", L"WriteStateFile", nullptr, ini.c_str()) != FALSE, "unset state setting");
            else setting(ini, L"WriteStateFile", L"0");
            const auto disabled = root / (mode == 0 ? L"state-default-off.ts" : L"state-explicit-off.ts");
            const auto stateFile = disabled.native() + L".state.txt";
            { std::ofstream stale(stateFile); stale << "COMPLETED\n0\n"; }
            const auto tick = GetTickCount64();
            check(waitForHost(host, disabled) == 5, "disabled wait fails despite stale COMPLETED state");
            check(GetTickCount64() - tick < 1000, "disabled wait returns immediately");
            {
                Api api(dll); ControlGuard guard{api};
                check(api.create(&guard.first), "create state-disabled control");
                check(api.start(guard.first, disabled.c_str(), FALSE, 0), "start without state output");
                check(!fs::exists(stateFile), "old state cleared at recording start");
                check(api.stop(guard.first), "stop without state output");
            }
            const auto deadline = GetTickCount64() + 10000;
            bool finished = false;
            while (GetTickCount64() < deadline) {
                const auto bytes = load(disabled.native() + L".tsreplace.log");
                if (std::string(bytes.begin(), bytes.end()).find("StopTiming end:") != std::string::npos) { finished = true; break; }
                Sleep(10);
            }
            check(finished, "Host finishes without a state file");
            Sleep(25);
            check(!fs::exists(stateFile), "no state output after finalization/failure");
            check(fs::exists(disabled.native() + L".failed.txt"), "disabled state preserves failure marker");
        }
        std::cout << "PASS: ABI, Unicode, duplicate/parallel controls, fast stop, restart, DeleteCtrl, DLL unload, async failure, missing executables, reserved options, default/explicit state disable and immediate wait rejection\n";
        // Leave diagnostics in the temporary folder for failed Windows CI investigation.
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << " (artifacts: " << root.string() << ")\n";
        return 1;
    }
}
