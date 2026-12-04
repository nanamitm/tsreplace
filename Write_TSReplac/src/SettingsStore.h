#pragma once
#include "Common.h"
#include "SettingsResource.h"

namespace tsr {
struct InvalidSetting {
    int control;
    std::wstring message;
};
struct SettingsValues {
    bool builtin = true, stateFile = false, passthrough = true, dataBroadcast = true;
    BuiltinBackend backend = BuiltinBackend::Auto;
    int darkMode = 2; // WWWC values: 0 light, 1 dark, 2 follow Windows.
    std::wstring host = L"TSReplacHost.exe", encoder, encoderOptions = defaultEncoderOptions, tsOptions;
    std::wstring bitrate = L"4000", gop = L"60", threads = L"0", queue = L"64", timeout = L"60";
    static SettingsValues load();
    void validate() const;
    void save() const;
};
}
