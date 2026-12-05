#include "SettingsDialog.h"
#include "SettingsStore.h"
#include "SettingsTheme.h"
#include <commdlg.h>
#include <system_error>

namespace tsr {
namespace {
std::wstring text(HWND dialog, int control) {
    HWND edit = GetDlgItem(dialog, control);
    const int size = GetWindowTextLengthW(edit);
    std::vector<wchar_t> buffer(static_cast<size_t>(size) + 1);
    GetWindowTextW(edit, buffer.data(), static_cast<int>(buffer.size()));
    return buffer.data();
}
std::wstring trim(std::wstring value) {
    const auto begin = value.find_first_not_of(L" \t\r\n");
    if (begin == std::wstring::npos) return {};
    return value.substr(begin, value.find_last_not_of(L" \t\r\n") - begin + 1);
}
std::wstring arguments(std::wstring value) {
    for (auto& c : value) if (c == L'\r' || c == L'\n') c = L' ';
    return trim(std::move(value));
}
void modeChanged(HWND dialog) {
    const bool builtin = IsDlgButtonChecked(dialog, IDC_BUILTIN) == BST_CHECKED;
    for (int id : {IDC_BACKEND, IDC_BITRATE, IDC_GOP, IDC_THREADS}) EnableWindow(GetDlgItem(dialog, id), builtin);
    for (int id : {IDC_ENCODER_PATH, IDC_ENCODER_BROWSE, IDC_ENCODER_OPTIONS}) EnableWindow(GetDlgItem(dialog, id), !builtin);
}
// Entries of IDC_BACKEND, in the order of backendNames.
const wchar_t* backendLabel(BuiltinBackend backend) {
    switch (backend) {
    case BuiltinBackend::Nvenc: return L"NVIDIA NVENC";
    case BuiltinBackend::Amf: return L"AMD AMF";
    case BuiltinBackend::Qsv: return L"Intel QSV";
    case BuiltinBackend::Cpu: return L"CPU（OpenH264）";
    default: return L"自動（GPU優先）";
    }
}
WPARAM backendIndex(BuiltinBackend backend) {
    for (size_t i = 0; i < std::size(backendNames); ++i)
        if (backendNames[i].backend == backend) return i;
    return 0;
}
SettingsTheme* theme(HWND dialog) { return reinterpret_cast<SettingsTheme*>(GetWindowLongPtrW(dialog, DWLP_USER)); }
int selectedTheme(HWND dialog) {
    const auto selection = SendDlgItemMessageW(dialog, IDC_THEME, CB_GETCURSEL, 0, 0);
    return selection == 1 ? 0 : selection == 2 ? 1 : 2;
}
void fill(HWND dialog, const SettingsValues& values) {
    SendDlgItemMessageW(dialog, IDC_THEME, CB_SETCURSEL, values.darkMode == 0 ? 1 : values.darkMode == 1 ? 2 : 0, 0);
    if (theme(dialog)) theme(dialog)->setMode(values.darkMode);
    CheckRadioButton(dialog, IDC_BUILTIN, IDC_EXTERNAL, values.builtin ? IDC_BUILTIN : IDC_EXTERNAL);
    SendDlgItemMessageW(dialog, IDC_BACKEND, CB_SETCURSEL, backendIndex(values.backend), 0);
    for (const auto& entry : std::vector<std::pair<int, std::wstring>>{
        {IDC_HOST_PATH, values.host}, {IDC_ENCODER_PATH, values.encoder}, {IDC_ENCODER_OPTIONS, values.encoderOptions},
        {IDC_TS_OPTIONS, values.tsOptions}, {IDC_BITRATE, values.bitrate}, {IDC_GOP, values.gop},
        {IDC_THREADS, values.threads}, {IDC_QUEUE, values.queue}, {IDC_TIMEOUT, values.timeout}})
        SetDlgItemTextW(dialog, entry.first, entry.second.c_str());
    CheckDlgButton(dialog, IDC_STATE_FILE, values.stateFile ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_PASSTHROUGH, values.passthrough ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, IDC_DATA_BROADCAST, values.dataBroadcast ? BST_CHECKED : BST_UNCHECKED);
    modeChanged(dialog);
}
SettingsValues collect(HWND dialog) {
    SettingsValues values;
    values.darkMode = selectedTheme(dialog);
    values.builtin = IsDlgButtonChecked(dialog, IDC_BUILTIN) == BST_CHECKED;
    const auto backend = SendDlgItemMessageW(dialog, IDC_BACKEND, CB_GETCURSEL, 0, 0);
    if (backend >= 0 && static_cast<size_t>(backend) < std::size(backendNames)) values.backend = backendNames[backend].backend;
    values.stateFile = IsDlgButtonChecked(dialog, IDC_STATE_FILE) == BST_CHECKED;
    values.passthrough = IsDlgButtonChecked(dialog, IDC_PASSTHROUGH) == BST_CHECKED;
    values.dataBroadcast = IsDlgButtonChecked(dialog, IDC_DATA_BROADCAST) == BST_CHECKED;
    values.host = trim(text(dialog, IDC_HOST_PATH));
    values.encoder = trim(text(dialog, IDC_ENCODER_PATH));
    values.encoderOptions = arguments(text(dialog, IDC_ENCODER_OPTIONS));
    values.tsOptions = arguments(text(dialog, IDC_TS_OPTIONS));
    values.bitrate = trim(text(dialog, IDC_BITRATE));
    values.gop = trim(text(dialog, IDC_GOP));
    values.threads = trim(text(dialog, IDC_THREADS));
    values.queue = trim(text(dialog, IDC_QUEUE));
    values.timeout = trim(text(dialog, IDC_TIMEOUT));
    return values;
}
void browse(HWND dialog, int control) {
    std::vector<wchar_t> buffer(32768);
    const auto current = text(dialog, control);
    if (!current.empty()) {
        auto path = resolve(current).native();
        std::copy_n(path.c_str(), std::min(path.size(), buffer.size() - 1), buffer.data());
    }
    const auto directory = iniPath().parent_path().native();
    OPENFILENAMEW info{sizeof(info)};
    info.hwndOwner = dialog;
    info.lpstrFilter = L"実行ファイル (*.exe)\0*.exe\0すべてのファイル (*.*)\0*.*\0\0";
    info.lpstrFile = buffer.data();
    info.nMaxFile = static_cast<DWORD>(buffer.size());
    info.lpstrInitialDir = directory.c_str();
    info.lpstrTitle = control == IDC_HOST_PATH ? L"TSReplacHost.exe を選択" : L"外部エンコーダを選択";
    info.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
    if (GetOpenFileNameW(&info)) {
        fs::path path(buffer.data());
        if (_wcsicmp(path.parent_path().c_str(), directory.c_str()) == 0) path = path.filename();
        SetDlgItemTextW(dialog, control, path.c_str());
    }
}
std::wstring saveError(DWORD code = 0) {
    wchar_t buffer[1024]{};
    if (code) FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, buffer, 1024, nullptr);
    return L"設定を保存できませんでした。\n" + iniPath().native() + L"\n\n" + buffer;
}
INT_PTR CALLBACK procedure(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) noexcept {
    try {
        switch (message) {
        case WM_INITDIALOG:
            SetWindowLongPtrW(dialog, DWLP_USER, lParam);
            theme(dialog)->attach(dialog);
            for (const auto* name : {L"Windowsに合わせる", L"ライト", L"ダーク"})
                SendDlgItemMessageW(dialog, IDC_THEME, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name));
            for (const auto& entry : backendNames)
                SendDlgItemMessageW(dialog, IDC_BACKEND, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(backendLabel(entry.backend)));
            for (int id : {IDC_HOST_PATH, IDC_ENCODER_PATH, IDC_ENCODER_OPTIONS, IDC_TS_OPTIONS})
                SendDlgItemMessageW(dialog, id, EM_SETLIMITTEXT, 32766, 0);
            for (int id : {IDC_BITRATE, IDC_GOP, IDC_THREADS, IDC_QUEUE, IDC_TIMEOUT})
                SendDlgItemMessageW(dialog, id, EM_SETLIMITTEXT, 10, 0);
            SetDlgItemTextW(dialog, IDC_INI_PATH, (L"設定ファイル: " + iniPath().native()).c_str());
            fill(dialog, SettingsValues::load());
            return TRUE;
        case WM_SETTINGCHANGE: case WM_SYSCOLORCHANGE: case WM_THEMECHANGED:
            if (theme(dialog)) theme(dialog)->refresh();
            return FALSE;
        case WM_CLOSE:
            EndDialog(dialog, IDCANCEL);
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
            case IDC_THEME:
                if (HIWORD(wParam) == CBN_SELCHANGE && theme(dialog)) theme(dialog)->setMode(selectedTheme(dialog));
                return TRUE;
            case IDC_BUILTIN: case IDC_EXTERNAL:
                modeChanged(dialog);
                return TRUE;
            case IDC_ENCODER_BROWSE: browse(dialog, IDC_ENCODER_PATH); return TRUE;
            case IDC_HOST_BROWSE: browse(dialog, IDC_HOST_PATH); return TRUE;
            case IDC_DEFAULTS:
                fill(dialog, SettingsValues{});
                return TRUE;
            case IDOK:
                try {
                    collect(dialog).save();
                    EndDialog(dialog, IDOK);
                } catch (const InvalidSetting& invalid) {
                    MessageBoxW(dialog, invalid.message.c_str(), L"入力内容を確認してください", MB_OK | MB_ICONWARNING);
                    SetFocus(GetDlgItem(dialog, invalid.control));
                    SendDlgItemMessageW(dialog, invalid.control, EM_SETSEL, 0, -1);
                } catch (const std::system_error& error) {
                    MessageBoxW(dialog, saveError(static_cast<DWORD>(error.code().value())).c_str(), L"Write_TSReplac", MB_OK | MB_ICONERROR);
                } catch (...) {
                    MessageBoxW(dialog, saveError().c_str(), L"Write_TSReplac", MB_OK | MB_ICONERROR);
                }
                return TRUE;
            case IDCANCEL:
                EndDialog(dialog, IDCANCEL);
                return TRUE;
            }
        }
    } catch (...) {
        MessageBoxW(dialog, L"設定を読み込めませんでした。INIファイルの内容とアクセス権を確認してください。", L"Write_TSReplac", MB_OK | MB_ICONERROR);
        if (message == WM_INITDIALOG) EndDialog(dialog, IDCANCEL);
    }
    return FALSE;
}
}
void showSettingsDialog(HWND parent) {
    SettingsTheme appearance(moduleHandle);
    if (!appearance.available()) {
        MessageBoxW(parent, L"設定画面は既に開かれています。", L"Write_TSReplac", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (DialogBoxParamW(moduleHandle, MAKEINTRESOURCEW(IDD_SETTINGS), parent, procedure, reinterpret_cast<LPARAM>(&appearance)) == -1)
        MessageBoxW(parent, L"設定画面を作成できませんでした。", L"Write_TSReplac", MB_OK | MB_ICONERROR);
}
}
