#pragma once
#include <windows.h>
#include <mutex>

namespace tsr {
// darkmodelib has shared color state. Only one settings session may use it at a time.
class SettingsTheme {
public:
    explicit SettingsTheme(HINSTANCE module);
    ~SettingsTheme();
    bool available() const { return lock.owns_lock(); }
    void attach(HWND dialog);
    void setMode(int value);
    void refresh();
private:
    std::unique_lock<std::mutex> lock;
    HWND root = nullptr;
    HHOOK hook = nullptr;
    HANDLE activation = INVALID_HANDLE_VALUE;
    ULONG_PTR activationCookie = 0;
    int mode = 2;
    bool applying = false;
    bool owns(HWND window) const;
    void apply(HWND window);
    static LRESULT CALLBACK hookProc(int code, WPARAM wParam, LPARAM lParam) noexcept;
};
}
