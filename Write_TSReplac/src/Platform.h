#pragma once
// Everything that differs between Windows and Linux. The recording logic itself is shared.
// Paths and settings use the native string type: UTF-16 on Windows, UTF-8 on Linux.
#ifdef _WIN32
#include "PlatformWindows.h"
#else
#include "PlatformLinux.h"
#endif
