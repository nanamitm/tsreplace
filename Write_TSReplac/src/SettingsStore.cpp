#include "SettingsStore.h"
#include <fstream>
#include <iterator>
#include <system_error>

namespace tsr {
namespace {
void checkedNumber(const std::wstring& value, unsigned minimum, unsigned maximum, int control, const wchar_t* name) {
    unsigned number = 0;
    bool valid = !value.empty();
    for (wchar_t c : value) {
        if (c < L'0' || c > L'9' || number > maximum / 10) { valid = false; break; }
        number = number * 10 + (c - L'0');
        if (number > maximum) { valid = false; break; }
    }
    if (!valid || number < minimum)
        throw InvalidSetting{control, std::wstring(name) + L"は " + std::to_wstring(minimum) + L"〜" + std::to_wstring(maximum) + L" の整数で指定してください。"};
}
[[noreturn]] void ioError(const char* operation) {
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
}
std::wstring decodeIni(const std::vector<BYTE>& bytes) {
    if (bytes.size() >= 2 && bytes[0] == 0xff && bytes[1] == 0xfe) {
        if (bytes.size() % sizeof(wchar_t)) throw std::runtime_error("Invalid UTF-16 INI");
        return std::wstring(reinterpret_cast<const wchar_t*>(bytes.data() + 2), (bytes.size() - 2) / sizeof(wchar_t));
    }
    if (bytes.empty()) return {};
    size_t offset = bytes.size() >= 3 && bytes[0] == 0xef && bytes[1] == 0xbb && bytes[2] == 0xbf ? 3 : 0;
    const auto input = reinterpret_cast<const char*>(bytes.data() + offset);
    const int length = static_cast<int>(bytes.size() - offset);
    if (!length) return {};
    UINT encoding = CP_UTF8;
    int count = MultiByteToWideChar(encoding, MB_ERR_INVALID_CHARS, input, length, nullptr, 0);
    if (!count) { encoding = CP_ACP; count = MultiByteToWideChar(encoding, 0, input, length, nullptr, 0); }
    if (!count) ioError("decode INI");
    std::wstring text(count, L'\0');
    if (!MultiByteToWideChar(encoding, 0, input, length, text.data(), count)) ioError("decode INI");
    return text;
}
// Reading an INI value strips one pair of surrounding quotes. Add a sacrificial pair when needed.
std::wstring protectQuotes(const std::wstring& value) {
    const bool quoted = value.size() >= 2 && value.front() == value.back() && (value.front() == L'"' || value.front() == L'\'');
    return quoted ? L"\"" + value + L"\"" : value;
}
void writeSettings(const std::vector<std::pair<const wchar_t*, std::wstring>>& values) {
    const auto target = iniPath();
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, target.c_str());
    std::vector<BYTE> existing;
    {
        Handle file(CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        if (file) {
            LARGE_INTEGER size{};
            if (!GetFileSizeEx(file.value, &size)) ioError("read INI size");
            if (size.QuadPart > 1024 * 1024) throw std::runtime_error("INI is too large");
            existing.resize(static_cast<size_t>(size.QuadPart));
            DWORD bytes = 0;
            if (!existing.empty() && (!ReadFile(file.value, existing.data(), static_cast<DWORD>(existing.size()), &bytes, nullptr) || bytes != existing.size())) ioError("read INI");
        } else if (GetLastError() != ERROR_FILE_NOT_FOUND) ioError("open INI");
    }
    const auto text = L"\xFEFF" + decodeIni(existing);
    static std::atomic<unsigned long> serial{0};
    const auto temporary = fs::path(target.native() + L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++serial));
    struct Cleanup {
        fs::path path;
        ~Cleanup() { if (!path.empty()) DeleteFileW(path.c_str()); }
    } cleanup{};
    {
        Handle file(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file) ioError("create temporary INI");
        cleanup.path = temporary;
        if (!writeAll(file.value, reinterpret_cast<const BYTE*>(text.data()), text.size() * sizeof(wchar_t))) ioError("write temporary INI");
    }
    for (const auto& entry : values)
        if (!WritePrivateProfileStringW(L"SET", entry.first, protectQuotes(entry.second).c_str(), temporary.c_str())) ioError("write setting");
    // The profile API returns zero when flushing its cache, including on success.
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, temporary.c_str());
    {
        Handle file(CreateFileW(temporary.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!file || !FlushFileBuffers(file.value)) ioError("flush temporary INI");
    }
    if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) ioError("replace INI");
    cleanup.path.clear();
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, target.c_str());
}
}

// The check box replaces --(no-)remove-typed: take them out of the options so that both cannot disagree.
static void takeDataBroadcastOptions(std::wstring& options, bool& dataBroadcast) {
    for (size_t begin = 0; (begin = options.find_first_not_of(L" \t", begin)) != std::wstring::npos;) {
        size_t end = begin;
        for (bool quoted = false; end < options.size() && (quoted || (options[end] != L' ' && options[end] != L'\t')); ++end)
            if (options[end] == L'"') quoted = !quoted;
        const auto option = options.substr(begin, end - begin);
        if (option != L"--remove-typed" && option != L"--no-remove-typed") { begin = end; continue; }
        dataBroadcast = option == L"--no-remove-typed";
        const auto next = options.find_first_not_of(L" \t", end);
        options.erase(begin, next == std::wstring::npos ? next : next - begin);
        if (next == std::wstring::npos) {
            const auto last = options.find_last_not_of(L" \t");
            options.erase(last == std::wstring::npos ? 0 : last + 1);
        }
    }
}
SettingsValues SettingsValues::load() {
    SettingsValues v;
    const auto mode = GetPrivateProfileIntW(L"SET", L"DarkMode", 2, iniPath().c_str());
    v.darkMode = mode <= 2 ? static_cast<int>(mode) : 2;
    v.host = readSetting(L"HostPath", v.host.c_str());
    v.encoder = readSetting(L"EncoderPath", L"");
    v.builtin = v.encoder.empty();
    v.backend = readBackend();
    v.encoderOptions = readEncoderOptions();
    v.tsOptions = readSetting(L"TsreplaceOptions", L"");
    v.bitrate = readSetting(L"BuiltinBitrateKbps", v.bitrate.c_str());
    v.gop = readSetting(L"BuiltinGop", v.gop.c_str());
    v.threads = readSetting(L"BuiltinThreads", v.threads.c_str());
    v.queue = readSetting(L"QueueMiB", v.queue.c_str());
    v.timeout = readSetting(L"StopTimeoutSec", v.timeout.c_str());
    v.stateFile = stateFilesEnabled();
    v.passthrough = passthroughEnabled();
    v.dataBroadcast = dataBroadcastEnabled();
    takeDataBroadcastOptions(v.tsOptions, v.dataBroadcast);
    return v;
}
void SettingsValues::validate() const {
    if (darkMode < 0 || darkMode > 2) throw InvalidSetting{IDC_THEME, L"表示モードを選択してください。"};
    auto executable = [](const std::wstring& value, int control, const wchar_t* name) {
        if (value.empty() || value.find_first_of(L"\"\r\n") != std::wstring::npos)
            throw InvalidSetting{control, std::wstring(name) + L"のパスを、引用符で囲まずに指定してください。"};
        std::error_code error;
        if (!fs::is_regular_file(resolve(value), error))
            throw InvalidSetting{control, std::wstring(name) + L"が見つかりません。パスを確認してください。"};
    };
    executable(host, IDC_HOST_PATH, L"ホストEXE");
    if (!builtin) {
        executable(encoder, IDC_ENCODER_PATH, L"外部エンコーダEXE");
        if (encoderOptions.empty()) throw InvalidSetting{IDC_ENCODER_OPTIONS, L"外部エンコーダの引数を指定してください。"};
    }
    if (builtin) {
        checkedNumber(bitrate, 100, 50000, IDC_BITRATE, L"映像ビットレート");
        checkedNumber(gop, 1, 600, IDC_GOP, L"GOP長");
        checkedNumber(threads, 0, 16, IDC_THREADS, L"スレッド数");
    }
    checkedNumber(queue, minQueueMiB, maxQueueMiB, IDC_QUEUE, L"入力キュー容量");
    checkedNumber(timeout, 1, 600, IDC_TIMEOUT, L"終了待ち時間");
    if (tsOptions.find_first_of(L"\r\n") != std::wstring::npos)
        throw InvalidSetting{IDC_TS_OPTIONS, L"引数に改行を含めることはできません。"};
    if (encoderOptions.find_first_of(L"\r\n") != std::wstring::npos)
        throw InvalidSetting{IDC_ENCODER_OPTIONS, L"引数に改行を含めることはできません。"};
    BuiltinEncoderSettings settings;
    try { parseTsOptions(tsOptions, builtin, settings); }
    catch (const std::runtime_error&) {
        throw InvalidSetting{IDC_TS_OPTIONS, L"TS処理の引数に -i / -o / -r / -e は指定できません。内蔵エンコーダではカットや置換遅延の指定も使用できません。"};
    }
}
void SettingsValues::save() const {
    validate();
    writeSettings({{L"DarkMode", std::to_wstring(darkMode)}, {L"HostPath", host}, {L"EncoderPath", builtin ? L"" : encoder},
        {L"EncoderOptions", encoderOptions}, {L"TsreplaceOptions", tsOptions},
        {L"BuiltinEncoder", backendName(backend)}, {L"BuiltinBitrateKbps", bitrate}, {L"BuiltinGop", gop}, {L"BuiltinThreads", threads},
        {L"QueueMiB", queue}, {L"StopTimeoutSec", timeout}, {L"WriteStateFile", stateFile ? L"1" : L"0"},
        {L"PassthroughNonMpeg2", passthrough ? L"1" : L"0"}, {L"SaveDataBroadcast", dataBroadcast ? L"1" : L"0"}});
}
}
