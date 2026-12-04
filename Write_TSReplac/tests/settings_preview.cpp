#include <windows.h>
#include <shellapi.h>
#include <filesystem>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Match a modern DPI-aware caller for manual/Computer Use preview.
    using SetDpi = BOOL(WINAPI*)(HANDLE);
    auto setDpi = reinterpret_cast<SetDpi>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"));
    if (setDpi) setDpi(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));
    int argc = 0;
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc > 2) { if (argv) LocalFree(argv); return 2; }
    wchar_t executable[32768]{};
    GetModuleFileNameW(nullptr, executable, 32768);
    const auto path = argc == 2 ? std::filesystem::path(argv[1]) : std::filesystem::path(executable).parent_path() / L"Write_TSReplac.dll";
    HMODULE dll = LoadLibraryW(path.c_str());
    LocalFree(argv);
    if (!dll) return 3;
    auto setting = reinterpret_cast<void(WINAPI*)(HWND)>(GetProcAddress(dll, "Setting"));
    if (!setting) { FreeLibrary(dll); return 4; }
    setting(nullptr);
    FreeLibrary(dll);
    return 0;
}
