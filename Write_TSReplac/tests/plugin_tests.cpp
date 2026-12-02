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
std::vector<BYTE> load(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<BYTE>(std::istreambuf_iterator<char>(in), {});
}
void setting(const fs::path& ini, const wchar_t* key, const std::wstring& value) {
    check(WritePrivateProfileStringW(L"SET", key, value.c_str(), ini.c_str()) != FALSE, "INI write");
}
int child(int argc, wchar_t** argv) {
    std::wstring mode;
    for (int i = 1; i < argc; ++i) {
        std::wstring arg(argv[i]);
        if (arg.find(L"--mock-") == 0) mode = arg;
    }
    if (mode == L"--mock-stall") { Sleep(30000); return 0; }
    if (mode == L"--mock-exit") return 7;
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE), err = GetStdHandle(STD_ERROR_HANDLE);
    if (mode == L"--mock-logs") {
        std::vector<BYTE> logs(256 * 1024, 'L'); DWORD n;
        if (!WriteFile(err, logs.data(), static_cast<DWORD>(logs.size()), &n, nullptr)) return 8;
    }
    std::vector<BYTE> data;
    BYTE buffer[8192]; DWORD n = 0;
    while (ReadFile(in, buffer, sizeof(buffer), &n, nullptr) && n) data.insert(data.end(), buffer, buffer + n);
    // Emit only after EOF to prove StopSave drains encoder-delayed output.
    if (mode == L"--mock-short") data.push_back(0);
    for (size_t pos = 0; pos < data.size();) {
        DWORD count = static_cast<DWORD>(std::min<size_t>(7777, data.size() - pos)), written;
        if (!WriteFile(out, data.data() + pos, count, &written, nullptr) || !written) return 9;
        pos += written;
    }
    return 0;
}
int wmain(int argc, wchar_t** argv) {
    if (argc > 2 && std::wstring(argv[1]) == L"-i") return child(argc, argv);
    if (argc == 7 && std::wstring(argv[1]) == L"--real") {
        try {
            auto dll = fs::absolute(argv[2]); auto ini = dll; ini.replace_extension(L".ini");
            setting(ini, L"TsreplacePath", fs::absolute(argv[3]).native());
            setting(ini, L"EncoderPath", fs::absolute(argv[4]).native());
            setting(ini, L"EncoderOptions", L"-y -f mpegts -i - -copyts -start_at_zero -map 0:v:0 -an -c:v libx264 -preset veryfast -crf 28 -g 30 -f mpegts -");
            setting(ini, L"TsreplaceOptions", L"--service 101");
            setting(ini, L"QueueMiB", L"64");
            setting(ini, L"StopTimeoutSec", L"30");
            Api api(dll); DWORD id = 0; check(api.create(&id), "create real pipeline");
            auto bytes = load(argv[5]); check(!bytes.empty(), "real input exists");
            check(api.start(id, fs::absolute(argv[6]).c_str(), FALSE, bytes.size()), "real start");
            auto tick = GetTickCount64();
            for (size_t pos = 0; pos < bytes.size();) {
                auto size = static_cast<DWORD>(std::min<size_t>(188 * 256, bytes.size() - pos));
                DWORD consumed = 0;
                check(api.add(id, bytes.data() + pos, size, &consumed) && consumed == size, "real input enqueue");
                pos += size;
                // The generated fixture is eight seconds long; emulate live arrivals.
                auto due = tick + 8000ULL * pos / bytes.size();
                auto now = GetTickCount64(); if (due > now) Sleep(static_cast<DWORD>(due - now));
            }
            bool stopped = api.stop(id) != FALSE;
            api.remove(id);
            check(stopped, "real stop/drain (see output .tsreplace.log)");
            std::cout << "PASS: real pipeline, elapsed_ms=" << GetTickCount64() - tick << "\n";
            return 0;
        } catch (const std::exception& e) { std::cerr << "FAIL: " << e.what() << "\n"; return 1; }
    }
    if (argc != 2) return 2;
    fs::path root;
    try {
        wchar_t temp[MAX_PATH]; GetTempPathW(MAX_PATH, temp);
        root = fs::path(temp) / (L"Write_TSReplac_tests_" + std::to_wstring(GetCurrentProcessId()));
        fs::create_directories(root / L"空白 日本語");
        const fs::path dll = root / L"空白 日本語" / L"Write_TSReplac.dll";
        const fs::path mock = dll.parent_path() / L"模擬 process.exe";
        fs::copy_file(fs::absolute(argv[1]), dll);
        fs::copy_file(fs::absolute(argv[0]), mock);
        auto ini = dll; ini.replace_extension(L".ini");
        { std::ofstream unicodeIni(ini, std::ios::binary); unicodeIni.write("\xff\xfe", 2); }
        setting(ini, L"TsreplacePath", mock.filename().native());
        setting(ini, L"EncoderPath", mock.filename().native());
        setting(ini, L"EncoderOptions", L"unused");
        setting(ini, L"QueueMiB", L"1");
        setting(ini, L"StopTimeoutSec", L"2");
        {
            Api api(dll);
            DWORD nameSize = 0;
            check(api.name(nullptr, &nameSize) && nameSize > 1, "name query");
            wchar_t small[1]; DWORD smallSize = 1;
            check(!api.name(small, &smallSize) && smallSize == nameSize, "small name buffer");
            DWORD consumed = 99;
            check(!api.add(9999, nullptr, 5, &consumed) && consumed == 0, "invalid control");
            check(!api.create(nullptr), "null id");
            std::vector<BYTE> ts(188 * 3000);
            for (size_t i = 0; i < ts.size(); ++i) ts[i] = static_cast<BYTE>(i * 37);
            for (size_t i = 0; i < ts.size(); i += 188) ts[i] = 0x47;
            DWORD id = 0, id2 = 0; check(api.create(&id) && api.create(&id2), "create controls");
            const auto output = root / L"空白 日本語" / L"録画.ts";
            setting(ini, L"TsreplaceOptions", L"--mock-logs");
            check(api.start(id, output.c_str(), FALSE, 999999999), "start");
            check(api.start(id2, output.c_str(), FALSE, 0), "parallel duplicate start");
            const auto duplicate = api.saved(id2);
            check(duplicate != output.native(), "duplicate filename");
            check(!api.add(id, ts.data(), 1, nullptr), "null writeSize");
            for (DWORD pos = 0; pos < ts.size();) {
                DWORD count = std::min<DWORD>(12345, static_cast<DWORD>(ts.size()) - pos);
                check(api.add(id, ts.data() + pos, count, &consumed) && consumed == count, "input accounting");
                check(api.add(id2, ts.data() + pos, count, &consumed) && consumed == count, "parallel input");
                pos += count;
            }
            check(api.stop(id) && api.stop(id2), "drain delayed output");
            check(load(output) == ts && load(duplicate) == ts, "byte exact EOF drain");
            check(load(output.native() + L".tsreplace.log").size() > 256 * 1024, "stderr drain");
            check(fs::file_size(output) == ts.size(), "ignore uncompressed preallocation");
            check(api.stop(id), "repeat stop");
            setting(ini, L"TsreplaceOptions", L"");
            check(api.start(id, output.c_str(), TRUE, 0), "restart overwrite");
            check(api.add(id, ts.data(), 188, &consumed) && consumed == 188, "restart input");
            check(api.stop(id) && fs::file_size(output) == 188, "overwrite truncated");
            setting(ini, L"TsreplaceOptions", L"--mock-short");
            check(api.start(id, output.c_str(), TRUE, 0), "short output start");
            check(api.add(id, ts.data(), 188, &consumed), "short output input");
            check(!api.stop(id), "invalid output size rejected");
            check(fs::exists(output.native() + L".failed.txt"), "failure marker");
            setting(ini, L"TsreplaceOptions", L"--mock-stall");
            check(api.start(id, output.c_str(), TRUE, 0), "stall start");
            std::vector<BYTE> tooBig(1024 * 1024 + 1);
            consumed = 77;
            check(!api.add(id, tooBig.data(), static_cast<DWORD>(tooBig.size()), &consumed) && consumed == 0, "queue limit");
            auto tick = GetTickCount64();
            check(!api.stop(id) && GetTickCount64() - tick < 5000, "failed process termination");
            check(api.start(id, output.c_str(), TRUE, 0), "timeout start");
            check(api.add(id, ts.data(), static_cast<DWORD>(ts.size()), &consumed), "timeout enqueue");
            tick = GetTickCount64();
            check(!api.stop(id) && GetTickCount64() - tick < 5000, "blocked pipe timeout");
            setting(ini, L"TsreplaceOptions", L"--mock-exit");
            check(api.start(id, output.c_str(), TRUE, 0), "exit start");
            Sleep(200);
            check(!api.add(id, ts.data(), 188, &consumed) && !api.stop(id), "early exit detection");
            setting(ini, L"TsreplaceOptions", L"--output dangerous.ts");
            check(!api.start(id, output.c_str(), FALSE, 0), "reserved endpoint options");
            setting(ini, L"TsreplaceOptions", L"");
            setting(ini, L"TsreplacePath", L"missing.exe");
            check(!api.start(id, output.c_str(), FALSE, 0), "missing executable");
            setting(ini, L"TsreplacePath", mock.filename().native());
            DWORD handlesBefore = 0, handlesAfter = 0;
            check(GetProcessHandleCount(GetCurrentProcess(), &handlesBefore), "handle count baseline");
            for (int i = 0; i < 12; ++i) {
                check(api.start(id, output.c_str(), TRUE, 0), "lifetime start");
                check(api.add(id, ts.data(), 188, &consumed), "lifetime input");
                check(api.stop(id), "lifetime stop");
            }
            check(GetProcessHandleCount(GetCurrentProcess(), &handlesAfter) && handlesAfter <= handlesBefore + 2, "handle lifetime leak");
            check(!fs::exists(output.native() + L".failed.txt"), "successful overwrite clears failure marker");
            check(api.start(id2, output.c_str(), TRUE, 0), "delete active start");
            check(api.add(id2, ts.data(), 188, &consumed), "delete active input");
            api.remove(id); check(api.remove(id2), "delete");
            check(fs::file_size(output) == 188, "DeleteCtrl drains active writer");
            check(!api.remove(id2), "repeat delete");
        }
        fs::remove_all(root);
        std::cout << "PASS: ABI, parallel controls, filenames, UTF-16 paths, input accounting, EOF drain, stderr, restart, overflow, timeout, exit, output validation, config failures\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << " (artifacts: " << root.string() << ")\n";
        return 1;
    }
}
