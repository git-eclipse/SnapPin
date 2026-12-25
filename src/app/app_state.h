#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>

#include "snappin/types.h"

namespace snappin {

constexpr UINT IDI_APP_ICON = 101;
constexpr wchar_t kTrayHostClassName[] = L"SnapPin_TrayHostWindow";
constexpr wchar_t kSingleInstanceMutexName[] = L"Local\\SnapPin_SingleInstance_Mutex";

constexpr UINT WM_SNAPPIN_TRAY_ICON = WM_APP + 100;
constexpr UINT WM_SNAPPIN_TRIGGER_CAPTURE = WM_APP + 101;
constexpr UINT WM_SNAPPIN_QUIT = WM_APP + 102;
constexpr UINT WM_SNAPPIN_OCR_DONE = WM_APP + 103;
constexpr UINT WM_SNAPPIN_RUN_SCROLL = WM_APP + 104;
constexpr UINT WM_SNAPPIN_RUN_RECORD = WM_APP + 105;
constexpr UINT WM_SNAPPIN_SHOW_SETTINGS = WM_APP + 106;

enum class HotKeyRegState {
    Disabled = 0,
    NativeOk,
    HookFallback,
    Failed
};

struct HotKeyStatusSnapshot {
    HotKeyRegState capture = HotKeyRegState::Disabled;
    HotKeyRegState capture_backup = HotKeyRegState::Disabled;
    HotKeyRegState pin_clipboard = HotKeyRegState::Disabled;
    HotKeyRegState ocr = HotKeyRegState::Disabled;
    HotKeyRegState scroll = HotKeyRegState::Disabled;
    HotKeyRegState record = HotKeyRegState::Disabled;
    HotKeyRegState toggle_pins = HotKeyRegState::Disabled;
    HotKeyRegState quick_save = HotKeyRegState::Disabled;
};

// Format HotKeyConfig as readable string (e.g. "Alt+A", "Ctrl+Alt+S").
std::wstring FormatHotKey(const HotKeyConfig& hk);
const wchar_t* HotKeyRegStateLabel(HotKeyRegState state);

// Autostart registry helpers (HKCU\Software\Microsoft\Windows\CurrentVersion\Run).
bool IsAutostartEnabled();
bool SetAutostartEnabled(bool enabled);

// Shared Win32 DPI font helper (Microsoft YaHei UI).
HFONT CreateUiFont(int pixel_height, bool bold = false);

// Compact modeless OCR / QR result popup window.
void ShowOcrResultWindow(
    HWND owner,
    const std::wstring& ocr_text,
    const std::wstring& language_tag,
    const std::wstring& qr_text,
    const std::wstring& error_text,
    std::function<void(const std::wstring&)> on_pin_text);

// Modern compact Chinese Win32 Settings window.
void ShowSettingsDialog(
    HWND owner,
    const AppConfig& current_config,
    const HotKeyStatusSnapshot& hk_status,
    std::function<void(const AppConfig&)> on_saved);

// Automated self-test suite (--self-test).
int RunSelfTest(HINSTANCE hinstance);

// Main tray application host.
class TrayApp {
public:
    explicit TrayApp(HINSTANCE hinstance);
    ~TrayApp();

    TrayApp(const TrayApp&) = delete;
    TrayApp& operator=(const TrayApp&) = delete;

    bool Initialize(bool launch_capture_immediately);
    int RunMessageLoop();
    void Shutdown();

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace snappin
