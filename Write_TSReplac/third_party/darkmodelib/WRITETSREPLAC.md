# Vendored darkmodelib

Source: F:/VTemp/codex/wwwc/third_party/darkmodelib at WWWC commit
4334a727bb10a56bc54b0b2534c84281a218a3e3 (copied 2026-12-03).
Upstream: https://github.com/ozone10/darkmodelib
Only the library sources, public headers and license notices are included.

License: MPL-2.0 with MIT portions; see LICENSE.md, LICENSE-MIT.md, docs/ and
individual source headers. Corresponding sources are shipped with Write_TSReplac.

Local change: _DARKMODELIB_WINDOW_ONLY in src/DmlibWinApi.cpp suppresses
AllowDarkModeForApp and FlushMenuThemes so the plugin never changes TVTest/EDCB's
process-wide preferred app mode. _DARKMODELIB_USE_SCROLLBAR_FIX=0 also prevents
process-wide IAT hooks that would outlive the Write DLL. Subclasses apply only
to the settings dialog and its owned dialogs and die with those windows.

Local build change: src/StdAfx.h enables Windows 10 message declarations for
WM_DPICHANGED_AFTERPARENT while the core/plugin keep their original SDK target.
