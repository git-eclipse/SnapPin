#include "app_state.h"

#include <windows.h>
#include <commctrl.h>

#include "snappin/common.h"

namespace snappin {

namespace {

constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"SnapPin";

std::wstring GetExePathQuoted() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0) return {};
    std::wstring path(buf, len);
    return L"\"" + path + L"\"";
}

} // namespace

bool IsAutostartEnabled() {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    const LSTATUS st = RegQueryValueExW(hkey, kRunValueName, nullptr, &type, nullptr, &bytes);
    RegCloseKey(hkey);
    return st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && bytes > sizeof(wchar_t);
}

bool SetAutostartEnabled(bool enabled) {
    HKEY hkey = nullptr;
    const LSTATUS open_st = RegCreateKeyExW(
        HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hkey, nullptr);
    if (open_st != ERROR_SUCCESS) {
        return false;
    }
    LSTATUS st = ERROR_SUCCESS;
    if (enabled) {
        const std::wstring val = GetExePathQuoted();
        if (val.empty()) {
            RegCloseKey(hkey);
            return false;
        }
        st = RegSetValueExW(
            hkey,
            kRunValueName,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(val.c_str()),
            static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
    } else {
        st = RegDeleteValueW(hkey, kRunValueName);
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }
    RegCloseKey(hkey);
    return st == ERROR_SUCCESS;
}

HFONT CreateUiFont(int pixel_height, bool bold) {
    return CreateFontW(
        -pixel_height,
        0,
        0,
        0,
        bold ? FW_SEMIBOLD : FW_NORMAL,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS,
        L"Microsoft YaHei UI");
}

} // namespace snappin

int WINAPI wWinMain(HINSTANCE hinstance, HINSTANCE, PWSTR cmd_line, int) {
    snappin::ComInitGuard com(COINIT_APARTMENTTHREADED);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_HOTKEY_CLASS | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    const std::wstring args = cmd_line ? cmd_line : L"";
    const bool is_self_test = (args.find(L"--self-test") != std::wstring::npos);
    const bool is_quit = (args.find(L"--quit") != std::wstring::npos);
    const bool is_capture = (args.find(L"--capture") != std::wstring::npos);

    if (is_self_test) {
        return snappin::RunSelfTest(hinstance);
    }

    if (is_quit) {
        HWND existing = FindWindowW(snappin::kTrayHostClassName, nullptr);
        if (existing) {
            PostMessageW(existing, snappin::WM_SNAPPIN_QUIT, 0, 0);
            // Wait up to 3 seconds for graceful shutdown.
            for (int i = 0; i < 60; ++i) {
                Sleep(50);
                if (!FindWindowW(snappin::kTrayHostClassName, nullptr)) {
                    break;
                }
            }
        }
        return 0;
    }

    // Single-instance guard.
    snappin::HandleGuard mutex_guard(CreateMutexW(nullptr, TRUE, snappin::kSingleInstanceMutexName));
    if (mutex_guard && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(snappin::kTrayHostClassName, nullptr);
        if (existing) {
            PostMessageW(
                existing,
                is_capture ? snappin::WM_SNAPPIN_TRIGGER_CAPTURE : snappin::WM_SNAPPIN_SHOW_SETTINGS,
                0,
                0);
        }
        return 0;
    }

    snappin::Logger::Info("SnapPin starting.");
    snappin::TrayApp app(hinstance);
    if (!app.Initialize(is_capture)) {
        snappin::Logger::Error("TrayApp initialization failed.");
        return 1;
    }
    const int rc = app.RunMessageLoop();
    app.Shutdown();
    snappin::Logger::Info("SnapPin exited cleanly.");
    return rc;
}
