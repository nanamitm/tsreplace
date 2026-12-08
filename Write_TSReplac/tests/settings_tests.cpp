#include "SettingsStore.h"
#include <fstream>
#include <iostream>
#include <iterator>

using namespace tsr;
namespace {
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
std::string bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
template<class F> void invalid(F action, int control) {
    bool rejected = false;
    try { action(); }
    catch (const InvalidSetting& error) { rejected = error.control == control; }
    check(rejected, "invalid setting was not rejected at the right control");
}
}
int wmain() {
    try {
        moduleHandle = GetModuleHandleW(nullptr);
        wchar_t temporary[32768]; GetTempPathW(32768, temporary);
        const auto directory = fs::path(temporary) / (L"TSReplac_settings_" + std::to_wstring(GetCurrentProcessId())) / L"空白 日本語";
        fs::create_directories(directory);
        configOverride = directory / L"Write_TSReplac.ini";
        // Dummy executables are sufficient for path validation; never executed.
        { std::ofstream file(directory / L"TSReplacHost.exe"); file << "test"; }
        { std::ofstream file(directory / L"外部 encoder.exe"); file << "test"; }
        auto values = SettingsValues::load();
        check(values.builtin && values.backend == BuiltinBackend::Auto && !values.stateFile && values.passthrough && values.dataBroadcast && values.bitrate == L"4000" && values.darkMode == 2, "missing INI defaults");
        check(!fs::exists(iniPath()), "opening settings must not create the INI");
        values.save();
        auto saved = bytes(iniPath());
        check(saved.size() >= 2 && static_cast<unsigned char>(saved[0]) == 0xff && static_cast<unsigned char>(saved[1]) == 0xfe, "new INI must be UTF-16LE");
        Config backend;
        check(backend.useBuiltin && backend.builtin.backend == BuiltinBackend::Auto && backend.builtin.bitrateKbps == 4000 && !backend.writeStateFile && backend.passthrough && backend.dataBroadcast, "GUI defaults match backend");

        // Preserve user comments, keys and sections while migrating a UTF-8 INI to UTF-16.
        { std::ofstream file(iniPath(), std::ios::binary | std::ios::trunc); file << "; 設定メモ\r\n[SET]\r\nUnknownKey=keep\r\n[OTHER]\r\n日本語=保持\r\n"; }
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, iniPath().c_str());
        values.darkMode = 1;
        values.builtin = false;
        values.encoder = L"外部 encoder.exe";
        values.encoderOptions = L"-i - -o -";
        values.stateFile = true;
        values.passthrough = false;
        values.dataBroadcast = false;
        values.bitrate = L"1200";
        values.gop = L"90";
        values.threads = L"2";
        values.queue = L"128";
        values.timeout = L"90";
        values.tsOptions = L"--service 101";
        values.save();
        auto roundTrip = SettingsValues::load();
        check(!roundTrip.builtin && roundTrip.encoder == values.encoder && roundTrip.stateFile && !roundTrip.passthrough && !Config().passthrough && !roundTrip.dataBroadcast && !Config().dataBroadcast && roundTrip.darkMode == 1, "external encoder and Unicode path round trip");
        check(roundTrip.bitrate == L"1200" && roundTrip.gop == L"90" && roundTrip.threads == L"2" && roundTrip.queue == L"128" && roundTrip.timeout == L"90", "all numeric settings round trip");
        check(readSetting(L"UnknownKey", L"") == L"keep", "unknown SET key preserved");
        wchar_t extra[80]{};
        GetPrivateProfileStringW(L"OTHER", L"日本語", L"", extra, 80, iniPath().c_str());
        check(std::wstring(extra) == L"保持", "unknown Unicode section preserved");
        saved = bytes(iniPath());
        const auto text = std::wstring(reinterpret_cast<const wchar_t*>(saved.data() + 2), (saved.size() - 2) / 2);
        check(text.find(L"; 設定メモ") != std::wstring::npos, "comments preserved");
        Config external;
        check(!external.useBuiltin && external.encoder == directory / values.encoder && external.writeStateFile, "saved settings usable by Host");

        // Options written by hand before the check box existed move into it when the dialog loads them.
        struct { const wchar_t* before; const wchar_t* after; bool key, data; } moved[] = {
            {L"--remove-typed", L"", true, false}, {L"--service 101 --remove-typed", L"--service 101", true, false},
            {L"--remove-typed  --service 101", L"--service 101", true, false}, {L"-s 1 --no-remove-typed --preroll 5", L"-s 1 --preroll 5", false, true},
            {L"--remove-typed --no-remove-typed", L"", true, true}, {L"--service 101", L"--service 101", false, false},
            {L"--cut-list \"a --remove-typed b\"  -s 1", L"--cut-list \"a --remove-typed b\"  -s 1", true, true}};
        for (const auto& item : moved) {
            WritePrivateProfileStringW(L"SET", L"TsreplaceOptions", item.before, iniPath().c_str());
            WritePrivateProfileStringW(L"SET", L"SaveDataBroadcast", item.key ? L"1" : L"0", iniPath().c_str());
            const auto loaded = SettingsValues::load();
            check(loaded.tsOptions == item.after && loaded.dataBroadcast == item.data, "data broadcasting options move into the check box");
        }
        values.save();

        // The profile API strips a surrounding pair of quotes when reading.
        for (const auto* options : {L"\"C:\\my dir\\enc.py\" -o \"C:\\x y\"", L"\"quoted\"", L"'a' 'b'", L"-i - -o \"x y\""}) {
            auto quoted = values; quoted.encoderOptions = options; quoted.save();
            check(SettingsValues::load().encoderOptions == options && Config().encoderOptions == options, "quoted arguments round trip");
            SettingsValues::load().save();
            check(SettingsValues::load().encoderOptions == options, "repeated save keeps quotes");
        }
        // An empty key, as in the sample INI, means the default; an unusably small queue is raised.
        WritePrivateProfileStringW(L"SET", L"EncoderOptions", L"", iniPath().c_str());
        WritePrivateProfileStringW(L"SET", L"QueueMiB", L"1", iniPath().c_str());
        check(Config().encoderOptions == defaultEncoderOptions && Config().capacity == 16u * 1024 * 1024, "backend defaults for empty options and small queue");
        values.save();

        // Failed saves leave the entire original INI intact.
        auto original = bytes(iniPath());
        auto bad = values; bad.darkMode = 3; invalid([&] { bad.save(); }, IDC_THEME);
        bad = values; bad.queue = L"15";
        invalid([&] { bad.save(); }, IDC_QUEUE);
        check(bytes(iniPath()) == original, "invalid save must not change INI");
        bad = values; bad.timeout = L"601"; invalid([&] { bad.save(); }, IDC_TIMEOUT);
        bad = values; bad.encoder.clear(); invalid([&] { bad.save(); }, IDC_ENCODER_PATH);
        bad = values; bad.encoderOptions.clear(); invalid([&] { bad.save(); }, IDC_ENCODER_OPTIONS);
        bad = values; bad.tsOptions = L"-o forbidden.ts"; invalid([&] { bad.save(); }, IDC_TS_OPTIONS);
        bad = values; bad.builtin = true; bad.bitrate = L"999999999999999999"; invalid([&] { bad.save(); }, IDC_BITRATE);
        bad = values; bad.builtin = true; bad.threads = L"17"; invalid([&] { bad.save(); }, IDC_THREADS);
        bad = values; bad.builtin = true; bad.gop = L"0"; invalid([&] { bad.save(); }, IDC_GOP);
        bad = values; bad.builtin = true; bad.tsOptions = L"--cut-list cuts.txt"; invalid([&] { bad.save(); }, IDC_TS_OPTIONS);
        bad = values; bad.tsOptions = L"options\n[SET]"; invalid([&] { bad.save(); }, IDC_TS_OPTIONS);
        bad = values; bad.encoderOptions = L"options\n[SET]"; invalid([&] { bad.save(); }, IDC_ENCODER_OPTIONS);
        check(bytes(iniPath()) == original, "all validation failures preserve INI");

        // A sharing violation during replacement must also preserve the original.
        {
            Handle locked(CreateFileW(iniPath().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
            check(static_cast<bool>(locked), "lock INI");
            bool failed = false;
            try { values.save(); } catch (const std::exception&) { failed = true; }
            check(failed && bytes(iniPath()) == original, "failed atomic replacement preserves original");
        }
        for (const auto& entry : fs::directory_iterator(directory))
            check(entry.path().filename().native().find(L".tmp.") == std::wstring::npos, "temporary file cleaned up");
        for (int mode : {0, 2, 1}) {
            values.darkMode = mode; values.save();
            check(SettingsValues::load().darkMode == mode, "theme mode round trip");
        }
        for (auto backendMode : {BuiltinBackend::Auto, BuiltinBackend::Cpu, BuiltinBackend::Amf, BuiltinBackend::Qsv, BuiltinBackend::Nvenc}) {
            values.backend = backendMode; values.save();
            check(SettingsValues::load().backend == backendMode && Config().builtin.backend == backendMode, "built-in encoder round trip");
        }
        WritePrivateProfileStringW(L"SET", L"BuiltinEncoder", L"NVENC", iniPath().c_str());
        check(readBackend() == BuiltinBackend::Nvenc, "built-in encoder is case insensitive");
        WritePrivateProfileStringW(L"SET", L"BuiltinEncoder", L"qsv", iniPath().c_str());
        check(readBackend() == BuiltinBackend::Qsv, "built-in encoder qsv");
        WritePrivateProfileStringW(L"SET", L"BuiltinEncoder", L"vaapi", iniPath().c_str());
        check(readBackend() == BuiltinBackend::Auto, "vaapi is Linux only and means auto on Windows");
        WritePrivateProfileStringW(L"SET", L"BuiltinEncoder", L"unknown", iniPath().c_str());
        check(readBackend() == BuiltinBackend::Auto, "unknown built-in encoder means auto");
        WritePrivateProfileStringW(L"SET", L"DarkMode", L"999", iniPath().c_str());
        check(SettingsValues::load().darkMode == 2, "unknown theme mode falls back to Windows");
        values.builtin = true; values.stateFile = false; values.save();
        Config internal;
        check(internal.useBuiltin && !internal.writeStateFile && internal.builtin.bitrateKbps == 1200, "switch back to built-in");
        std::cout << "PASS: defaults, Unicode, atomic save, preserved comments/unknown keys, backend compatibility, validation and write failure\n";
        return 0;
    } catch (const std::exception& e) { std::cerr << "FAIL: " << e.what() << "\n"; return 1; }
    catch (...) { std::cerr << "FAIL: unexpected settings validation\n"; return 1; }
}
