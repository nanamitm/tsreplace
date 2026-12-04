#include "SettingsTheme.h"
#include "Darkmodelib.h"
#include <commctrl.h>

namespace tsr {
namespace {
std::mutex themeMutex;
thread_local SettingsTheme* session = nullptr;

bool messageBox(HWND window) {
    bool body = false;
    for (HWND child = GetWindow(window, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        wchar_t name[32]{};
        GetClassNameW(child, name, 32);
        if (_wcsicmp(name, L"Static") == 0) body |= GetDlgCtrlID(child) == 0xffff || GetDlgCtrlID(child) == -1;
        else if (_wcsicmp(name, L"Button") != 0) return false;
    }
    return body;
}
// Native MessageBox paints a light footer itself; paint its parent surface too.
LRESULT CALLBACK messageBackground(HWND window, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR) {
    if (message == WM_PAINT && dmlib::isEnabled()) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(window, &paint);
        RECT rect{}; GetClientRect(window, &rect);
        FillRect(dc, &rect, dmlib::getDlgBackgroundBrush());
        EndPaint(window, &paint);
        return 0;
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, messageBackground, id);
    return DefSubclassProc(window, message, wParam, lParam);
}
}
SettingsTheme::SettingsTheme(HINSTANCE module) : lock(themeMutex, std::try_to_lock) {
    if (available()) {
        // Scope v6 controls to this dialog even when the host has no v6 manifest.
        ACTCTXW context{sizeof(context)};
        context.dwFlags = ACTCTX_FLAG_HMODULE_VALID | ACTCTX_FLAG_RESOURCE_NAME_VALID;
        context.hModule = module;
        context.lpResourceName = MAKEINTRESOURCEW(200);
        activation = CreateActCtxW(&context);
        if (activation != INVALID_HANDLE_VALUE && !ActivateActCtx(activation, &activationCookie)) {
            ReleaseActCtx(activation);
            activation = INVALID_HANDLE_VALUE;
        }
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&controls);
        dmlib::initDarkMode();
        session = this;
    }
}
SettingsTheme::~SettingsTheme() {
    if (hook) UnhookWindowsHookEx(hook);
    if (session == this) session = nullptr;
    if (activationCookie) DeactivateActCtx(0, activationCookie);
    if (activation != INVALID_HANDLE_VALUE) ReleaseActCtx(activation);
}
bool SettingsTheme::owns(HWND window) const {
    if (!root || !IsWindow(root)) return false;
    if (window == root || IsChild(root, window)) return true;
    for (HWND owner = GetAncestor(window, GA_ROOT); owner; owner = GetWindow(owner, GW_OWNER))
        if (owner == root) return true;
    return false;
}
void SettingsTheme::apply(HWND window) {
    dmlib::setDarkWndNotifySafeEx(window, false, false);
    dmlib::setWindowEraseBgSubclass(window);
    if (window != root && messageBox(window)) SetWindowSubclass(window, messageBackground, 1, 0);
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
}
void SettingsTheme::attach(HWND dialog) {
    root = dialog;
    // Thread-local hook, filtered by owner: never subclass other TVTest/EDCB windows.
    hook = SetWindowsHookExW(WH_CALLWNDPROCRET, hookProc, nullptr, GetCurrentThreadId());
}
void SettingsTheme::setMode(int value) {
    mode = value;
    refresh();
}
void SettingsTheme::refresh() {
    if (applying || !root) return;
    applying = true;
    HIGHCONTRASTW contrast{sizeof(contrast)};
    const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
    if (highContrast) dmlib::setDarkModeConfigEx(static_cast<UINT>(dmlib::DarkModeType::classic));
    else if (mode == 2) dmlib::setDarkModeConfig();
    else dmlib::setDarkModeConfigEx(static_cast<UINT>(mode == 1 ? dmlib::DarkModeType::dark : dmlib::DarkModeType::light));
    dmlib::setDefaultColors(true);
    apply(root);
    applying = false;
}
LRESULT CALLBACK SettingsTheme::hookProc(int code, WPARAM wParam, LPARAM lParam) noexcept {
    if (code == HC_ACTION && session) {
        const auto& message = *reinterpret_cast<const CWPRETSTRUCT*>(lParam);
        if (message.message == WM_INITDIALOG && session->owns(message.hwnd)) {
            try { session->apply(message.hwnd); } catch (...) {}
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}
}
