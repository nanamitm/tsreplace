#include "SettingsTheme.h"
#include "SettingsResource.h"
#include "Darkmodelib.h"
#include <dwmapi.h>
#include <iostream>
#include <stdexcept>

namespace {
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
INT_PTR CALLBACK procedure(HWND, UINT, WPARAM, LPARAM) { return FALSE; }
struct AppMode {
    HMODULE module = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using Function = int(WINAPI*)(int);
    Function function = nullptr;
    int previous = 0;
    AppMode() {
        using Version = void(WINAPI*)(DWORD*, DWORD*, DWORD*);
        auto version = reinterpret_cast<Version>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetNtVersionNumbers"));
        DWORD major = 0, minor = 0, build = 0;
        if (version) version(&major, &minor, &build);
        if (module && major == 10 && (build & 0xffff) >= 18362)
            function = reinterpret_cast<Function>(GetProcAddress(module, MAKEINTRESOURCEA(135)));
        if (function) previous = function(1); // AllowDark sentinel in this isolated test process only.
    }
    ~AppMode() { if (function) function(previous); if (module) FreeLibrary(module); }
    void unchanged() { if (function) check(function(1) == 1, "plugin modified process-wide preferred app mode"); }
};
}
int wmain() {
    try {
        const auto module = GetModuleHandleW(nullptr);
        AppMode app;
        HANDLE before = nullptr;
        GetCurrentActCtx(&before);
        {
            tsr::SettingsTheme theme(module);
            check(theme.available(), "theme session");
            app.unchanged();
            // Hidden dialogs exercise the actual resource and subclasses without desktop input.
            HWND parent = CreateWindowExW(0, L"STATIC", L"Untouched host", WS_OVERLAPPEDWINDOW, 0, 0, 1, 1, nullptr, nullptr, module, nullptr);
            check(parent != nullptr, "host window");
            BOOL hostDarkBefore = FALSE;
            const auto hostAttribute = DwmGetWindowAttribute(parent, 20, &hostDarkBefore, sizeof(hostDarkBefore));
            HWND dialog = CreateDialogParamW(module, MAKEINTRESOURCEW(IDD_SETTINGS), parent, procedure, 0);
            check(dialog != nullptr, "settings resource with v6 controls");
            theme.attach(dialog);
            for (int mode : {0, 1, 2, 1, 0}) {
                theme.setMode(mode);
                app.unchanged();
                HIGHCONTRASTW contrast{sizeof(contrast)};
                SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0);
                if (!(contrast.dwFlags & HCF_HIGHCONTRASTON)) {
                    const auto color = dmlib::getDlgBackgroundColor();
                    if (mode == 1) check(GetRValue(color) < 128, "dark palette");
                    if (mode == 0) check(GetRValue(color) > 128, "light palette");
                }
                BOOL hostDarkAfter = FALSE;
                if (SUCCEEDED(hostAttribute) && SUCCEEDED(DwmGetWindowAttribute(parent, 20, &hostDarkAfter, sizeof(hostDarkAfter))))
                    check(hostDarkAfter == hostDarkBefore, "parent host window was themed");
            }
            DestroyWindow(dialog);
            DestroyWindow(parent);
        }
        app.unchanged();
        HANDLE after = nullptr;
        GetCurrentActCtx(&after);
        check(before == after, "activation context not restored");
        if (before) ReleaseActCtx(before);
        if (after) ReleaseActCtx(after);
        std::cout << "PASS: dark/light/system palettes, repeated switch, unchanged process app mode, untouched parent and restored activation context\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL: " << error.what() << "\n"; return 1; }
}
