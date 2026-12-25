#include "app_state.h"

#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "snappin/capture_api.h"
#include "snappin/common.h"
#include "snappin/ocr_api.h"
#include "snappin/pin_api.h"
#include "snappin/recorder_api.h"
#include "snappin/scroll_api.h"

using Microsoft::WRL::ComPtr;

namespace snappin {

namespace {

enum TrayMenuId {
    IDM_CAPTURE = 1001,
    IDM_CAPTURE_DELAY_3,
    IDM_CAPTURE_DELAY_5,
    IDM_PIN_CLIPBOARD,
    IDM_SCROLL_CAPTURE,
    IDM_RECORD_REGION,
    IDM_PIN_RESTORE_LAST,
    IDM_PIN_SHOW_ALL,
    IDM_PIN_CLOSE_ALL,
    IDM_PIN_DISABLE_CT,
    IDM_SETTINGS,
    IDM_AUTOSTART,
    IDM_OPEN_DIR,
    IDM_EXIT
};

enum HotKeyId {
    HK_CAPTURE = 1,
    HK_CAPTURE_BACKUP,
    HK_PIN_CLIPBOARD,
    HK_PIN_BACKUP,
    HK_OCR,
    HK_SCROLL,
    HK_RECORD,
    HK_TOGGLE_PINS,
    HK_QUICK_SAVE
};

constexpr UINT kTrayIconUid = 1;

struct FallbackHotKeyEntry {
    int id = 0;
    uint32_t modifiers = 0;
    uint32_t vk = 0;
    bool triggered = false;
};

struct AsyncOcrPayload {
    std::wstring ocr_text;
    std::wstring language_tag;
    std::wstring qr_text;
    std::wstring error;
    bool copy_to_clipboard = true;
};

// Lightweight global state for WH_KEYBOARD_LL fallback (installed ONLY when RegisterHotKey fails).
HHOOK g_kb_hook = nullptr;
HWND g_kb_hook_target_hwnd = nullptr;
std::vector<FallbackHotKeyEntry> g_fallback_hotkeys;

uint32_t CurrentKeyboardModifiers() {
    uint32_t mods = 0;
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) mods |= MOD_ALT;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) mods |= MOD_CONTROL;
    if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) mods |= MOD_SHIFT;
    if (((GetAsyncKeyState(VK_LWIN) & 0x8000) != 0) || ((GetAsyncKeyState(VK_RWIN) & 0x8000) != 0)) {
        mods |= MOD_WIN;
    }
    return mods;
}

LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && g_kb_hook_target_hwnd && IsWindow(g_kb_hook_target_hwnd)) {
        const auto* kbd = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if (kbd && (kbd->flags & LLKHF_INJECTED) == 0) {
            const bool is_down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            const bool is_up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
            if (is_down) {
                const uint32_t mods = CurrentKeyboardModifiers();
                for (auto& entry : g_fallback_hotkeys) {
                    if (entry.vk == kbd->vkCode && entry.modifiers == mods) {
                        if (!entry.triggered) {
                            entry.triggered = true;
                            PostMessageW(g_kb_hook_target_hwnd, WM_HOTKEY, static_cast<WPARAM>(entry.id), 0);
                        }
                        return 1; // Swallow key to prevent conflicting app popup.
                    }
                }
            } else if (is_up) {
                for (auto& entry : g_fallback_hotkeys) {
                    if (entry.vk == kbd->vkCode) {
                        entry.triggered = false;
                    }
                }
            }
        }
    }
    return CallNextHookEx(g_kb_hook, nCode, wp, lp);
}

void UninstallFallbackHook() {
    if (g_kb_hook) {
        UnhookWindowsHookEx(g_kb_hook);
        g_kb_hook = nullptr;
    }
    g_kb_hook_target_hwnd = nullptr;
    g_fallback_hotkeys.clear();
}

bool EnsureFallbackHookInstalled(HWND hwnd) {
    if (g_kb_hook) {
        g_kb_hook_target_hwnd = hwnd;
        return true;
    }
    g_kb_hook_target_hwnd = hwnd;
    g_kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandleW(nullptr), 0);
    if (!g_kb_hook) {
        Logger::Warn("WH_KEYBOARD_LL fallback hook installation failed, err=" + std::to_string(GetLastError()));
        g_kb_hook_target_hwnd = nullptr;
        return false;
    }
    return true;
}

std::wstring ShowSaveFileDialog(HWND owner, const std::wstring& default_dir, const std::wstring& default_fmt) {
    ComPtr<IFileSaveDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        return {};
    }

    const COMDLG_FILTERSPEC filters[] = {
        {L"PNG 图片 (*.png)", L"*.png"},
        {L"JPEG 图片 (*.jpg)", L"*.jpg"},
        {L"BMP 位图 (*.bmp)", L"*.bmp"}
    };
    dlg->SetFileTypes(static_cast<UINT>(std::size(filters)), filters);

    UINT type_idx = 1;
    std::wstring ext = L"png";
    if (default_fmt == L"jpg" || default_fmt == L"jpeg") {
        type_idx = 2;
        ext = L"jpg";
    } else if (default_fmt == L"bmp") {
        type_idx = 3;
        ext = L"bmp";
    }
    dlg->SetFileTypeIndex(type_idx);
    dlg->SetDefaultExtension(ext.c_str());

    const std::wstring name = PathUtil::GenerateTimestampFileName(L"SnapPin", ext);
    dlg->SetFileName(name.c_str());

    if (!default_dir.empty()) {
        PathUtil::EnsureDirectoryExists(default_dir);
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(default_dir.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dlg->SetFolder(folder.Get());
        }
    }

    if (FAILED(dlg->Show(owner))) {
        return {};
    }
    ComPtr<IShellItem> item;
    if (FAILED(dlg->GetResult(&item)) || !item) {
        return {};
    }
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) {
        return {};
    }
    std::wstring out = path;
    CoTaskMemFree(path);
    return out;
}

} // namespace

std::wstring FormatHotKey(const HotKeyConfig& hk) {
    if (!hk.enabled || hk.vk == 0) {
        return L"未设置";
    }
    std::wstring out;
    auto append = [&](const wchar_t* part) {
        if (!out.empty()) out += L"+";
        out += part;
    };
    if (hk.modifiers & MOD_CONTROL) append(L"Ctrl");
    if (hk.modifiers & MOD_ALT) append(L"Alt");
    if (hk.modifiers & MOD_SHIFT) append(L"Shift");
    if (hk.modifiers & MOD_WIN) append(L"Win");

    wchar_t key_name[64]{};
    if ((hk.vk >= 'A' && hk.vk <= 'Z') || (hk.vk >= '0' && hk.vk <= '9')) {
        key_name[0] = static_cast<wchar_t>(hk.vk);
        key_name[1] = L'\0';
    } else if (hk.vk >= VK_F1 && hk.vk <= VK_F24) {
        swprintf_s(key_name, L"F%u", hk.vk - VK_F1 + 1);
    } else {
        const UINT sc = MapVirtualKeyW(hk.vk, MAPVK_VK_TO_VSC);
        if (sc == 0 || GetKeyNameTextW(static_cast<LONG>(sc << 16), key_name, static_cast<int>(std::size(key_name))) <= 0) {
            swprintf_s(key_name, L"0x%02X", hk.vk);
        }
    }
    append(key_name);
    return out;
}

const wchar_t* HotKeyRegStateLabel(HotKeyRegState state) {
    switch (state) {
    case HotKeyRegState::NativeOk:     return L"正常";
    case HotKeyRegState::HookFallback: return L"兼容接管";
    case HotKeyRegState::Failed:       return L"被占用";
    case HotKeyRegState::Disabled:
    default:                           return L"未启用";
    }
}

struct TrayApp::Impl {
    HINSTANCE hinstance = nullptr;
    HWND hwnd = nullptr;
    UINT taskbar_created_msg = 0;
    bool tray_added = false;
    bool shutdown_done = false;

    AppConfig config;
    HotKeyStatusSnapshot hk_status;
    CaptureOverlayController capture_ctrl;
    PinWindowManager pin_mgr;
    RecorderOverlayController recorder_ctrl;
    ScrollCaptureController scroll_ctrl;
    OfflineOcrEngine ocr_engine;

    RectI pending_scroll_region;
    RecordOptions pending_record_opts;
    bool has_pending_record_region = false;

    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_CREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<Impl*>(cs->lpCreateParams);
            self->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return 0;
        }
        if (self) {
            return self->HandleMessage(hwnd, msg, wp, lp);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void AddOrUpdateTrayIcon() {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconUid;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_SNAPPIN_TRAY_ICON;
        nid.hIcon = static_cast<HICON>(LoadImageW(
            hinstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
            LR_DEFAULTCOLOR | LR_SHARED));
        if (!nid.hIcon) {
            nid.hIcon = LoadIconW(hinstance, MAKEINTRESOURCEW(IDI_APP_ICON));
        }
        wcscpy_s(nid.szTip, L"SnapPin - 截图 / 贴图 / 录屏 / OCR");
        const DWORD op = tray_added ? NIM_MODIFY : NIM_ADD;
        if (Shell_NotifyIconW(op, &nid)) {
            tray_added = true;
        }
    }

    void RemoveTrayIcon() {
        if (!tray_added || !hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconUid;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        tray_added = false;
    }

    void ShowToast(const std::wstring& title, const std::wstring& msg) {
        if (!config.show_notifications || !tray_added || !hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconUid;
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = NIIF_INFO;
        wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
        wcsncpy_s(nid.szInfo, msg.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void UnregisterAllHotKeys() {
        const int ids[] = {
            HK_CAPTURE, HK_CAPTURE_BACKUP, HK_PIN_CLIPBOARD, HK_PIN_BACKUP,
            HK_OCR, HK_SCROLL, HK_RECORD, HK_TOGGLE_PINS, HK_QUICK_SAVE
        };
        for (int id : ids) {
            UnregisterHotKey(hwnd, id);
        }
        UninstallFallbackHook();
        hk_status = HotKeyStatusSnapshot{};
    }

    HotKeyRegState RegisterOneHotKey(int id, uint32_t mods, uint32_t vk, const char* label) {
        if (vk == 0) return HotKeyRegState::Disabled;
        if (RegisterHotKey(hwnd, id, mods | MOD_NOREPEAT, vk)) {
            Logger::Info(std::string("Hotkey registered natively: ") + label);
            return HotKeyRegState::NativeOk;
        }
        const DWORD err = GetLastError();
        Logger::Warn(std::string("Hotkey conflict (RegisterHotKey failed, err=") + std::to_string(err) +
                     "): " + label + " mods=" + std::to_string(mods) + " vk=" + std::to_string(vk) +
                     ", attempting WH_KEYBOARD_LL fallback.");
        g_fallback_hotkeys.push_back(FallbackHotKeyEntry{id, mods, vk, false});
        if (EnsureFallbackHookInstalled(hwnd)) {
            return HotKeyRegState::HookFallback;
        }
        return HotKeyRegState::Failed;
    }

    void RegisterAllHotKeys() {
        UnregisterAllHotKeys();

        if (config.hk_capture.enabled) {
            hk_status.capture = RegisterOneHotKey(HK_CAPTURE, config.hk_capture.modifiers, config.hk_capture.vk, "capture");
        }
        // Optional Ctrl+1 backup for capture if distinct from primary.
        if (!(config.hk_capture.modifiers == MOD_CONTROL && config.hk_capture.vk == '1')) {
            hk_status.capture_backup = RegisterOneHotKey(HK_CAPTURE_BACKUP, MOD_CONTROL, '1', "capture_backup(Ctrl+1)");
        }

        if (config.hk_pin_clipboard.enabled) {
            hk_status.pin_clipboard = RegisterOneHotKey(HK_PIN_CLIPBOARD, config.hk_pin_clipboard.modifiers, config.hk_pin_clipboard.vk, "pin_clipboard");
        }
        if (!(config.hk_pin_clipboard.modifiers == MOD_CONTROL && config.hk_pin_clipboard.vk == '2')) {
            RegisterOneHotKey(HK_PIN_BACKUP, MOD_CONTROL, '2', "pin_backup(Ctrl+2)");
        }

        if (config.hk_ocr.enabled) {
            hk_status.ocr = RegisterOneHotKey(HK_OCR, config.hk_ocr.modifiers, config.hk_ocr.vk, "ocr");
        }
        if (config.hk_scroll.enabled) {
            hk_status.scroll = RegisterOneHotKey(HK_SCROLL, config.hk_scroll.modifiers, config.hk_scroll.vk, "scroll");
        }
        if (config.hk_record.enabled) {
            hk_status.record = RegisterOneHotKey(HK_RECORD, config.hk_record.modifiers, config.hk_record.vk, "record");
        }
        if (config.hk_toggle_pins.enabled) {
            hk_status.toggle_pins = RegisterOneHotKey(HK_TOGGLE_PINS, config.hk_toggle_pins.modifiers, config.hk_toggle_pins.vk, "toggle_pins");
        }
        if (config.hk_quick_save.enabled) {
            hk_status.quick_save = RegisterOneHotKey(HK_QUICK_SAVE, config.hk_quick_save.modifiers, config.hk_quick_save.vk, "quick_save");
        }
    }

    void OpenSettings() {
        ShowSettingsDialog(hwnd, config, hk_status, [this](const AppConfig& updated) {
            config = updated;
            RegisterAllHotKeys();
            std::wstring msg = L"设置已保存，截图快捷键: " + FormatHotKey(config.hk_capture);
            if (hk_status.capture == HotKeyRegState::HookFallback) {
                msg += L"（兼容接管）";
            } else if (hk_status.capture == HotKeyRegState::Failed) {
                msg += L"（注册失败，请换一个快捷键）";
            }
            ShowToast(L"SnapPin", msg);
        });
    }

    void StartCapture(int delay_seconds = 0) {
        if (capture_ctrl.IsActive()) {
            capture_ctrl.Cancel();
            return;
        }
        CaptureOverlayOptions opts;
        opts.include_cursor = config.capture_cursor;
        opts.enable_ui_elements = config.capture_window_elements;
        opts.rounded_corner_mode = config.beautify.rounded_corners;
        opts.corner_radius = config.default_corner_radius;
        opts.delay_seconds = delay_seconds > 0 ? delay_seconds : config.default_delay_sec;
        opts.default_save_dir = config.save_dir;
        opts.default_format = config.image_format;
        opts.jpg_quality = config.jpg_quality;
        opts.beautify_defaults = config.beautify;
        capture_ctrl.Start(hwnd, opts);
    }

    void RunOcrAndQr(const BgraImage& img) {
        if (img.empty()) return;
        const QrResult qr = QrDecoder::Decode(img);
        const std::wstring qr_text = qr.found ? qr.text : L"";
        HWND target_hwnd = hwnd;

        ocr_engine.RecognizeAsync(img, [target_hwnd, qr_text](OcrResult res) {
            auto* payload = new AsyncOcrPayload();
            payload->ocr_text = std::move(res.full_text);
            payload->language_tag = std::move(res.language_tag);
            payload->qr_text = qr_text;
            payload->error = std::move(res.error);
            if (!PostMessageW(target_hwnd, WM_SNAPPIN_OCR_DONE, 0, reinterpret_cast<LPARAM>(payload))) {
                delete payload;
            }
        });
    }

    void HandleCaptureResult(const CaptureResult& res) {
        switch (res.action) {
        case CaptureAction::Cancel:
            break;
        case CaptureAction::Copy:
            if (!res.image.empty()) {
                if (Clipboard::WriteImage(hwnd, res.image, config.copy_transparent_png_format)) {
                    ShowToast(L"SnapPin", L"已复制到剪贴板");
                }
            }
            break;
        case CaptureAction::Save:
            if (!res.saved_path.empty()) {
                // CaptureOverlay already saved the file; avoid prompting a second Save dialog.
                if (config.auto_copy_on_save && !res.image.empty()) {
                    Clipboard::WriteImage(hwnd, res.image, config.copy_transparent_png_format);
                }
                ShowToast(L"SnapPin 已保存", res.saved_path);
            } else if (!res.image.empty()) {
                const std::wstring path = ShowSaveFileDialog(hwnd, config.save_dir, config.image_format);
                if (!path.empty()) {
                    std::wstring err;
                    if (WicIo::SaveImage(res.image, path, WicIo::ImageFormat::Auto, config.jpg_quality, &err)) {
                        if (config.auto_copy_on_save) {
                            Clipboard::WriteImage(hwnd, res.image, config.copy_transparent_png_format);
                        }
                        ShowToast(L"SnapPin 已保存", path);
                    } else {
                        ShowToast(L"SnapPin 保存失败", err);
                    }
                }
            }
            break;
        case CaptureAction::QuickSave:
            if (!res.saved_path.empty()) {
                // CaptureOverlay already quick-saved the file; avoid writing a duplicate file.
                if (config.auto_copy_on_save && !res.image.empty()) {
                    Clipboard::WriteImage(hwnd, res.image, config.copy_transparent_png_format);
                }
                ShowToast(L"SnapPin 快速保存", res.saved_path);
            } else if (!res.image.empty()) {
                const std::wstring dir = config.save_dir.empty() ? ConfigStore::GetDefaultSaveDir() : config.save_dir;
                PathUtil::EnsureDirectoryExists(dir);
                const std::wstring ext = config.image_format.empty() ? L"png" : config.image_format;
                const std::wstring path = (std::filesystem::path(dir) / PathUtil::GenerateTimestampFileName(L"SnapPin", ext)).wstring();
                std::wstring err;
                if (WicIo::SaveImage(res.image, path, WicIo::ImageFormat::Auto, config.jpg_quality, &err)) {
                    if (config.auto_copy_on_save) {
                        Clipboard::WriteImage(hwnd, res.image, config.copy_transparent_png_format);
                    }
                    ShowToast(L"SnapPin 快速保存", path);
                } else {
                    ShowToast(L"SnapPin 快速保存失败", err);
                }
            }
            break;
        case CaptureAction::Pin:
            if (!res.image.empty()) {
                PinPayload pp;
                pp.kind = PinKind::Image;
                pp.image = res.image;
                pp.initial_screen_rect = res.region;
                pin_mgr.CreatePin(pp);
            }
            break;
        case CaptureAction::Ocr:
            if (!res.image.empty()) {
                RunOcrAndQr(res.image);
            }
            break;
        case CaptureAction::ScrollCapture:
            pending_scroll_region = res.region;
            PostMessageW(hwnd, WM_SNAPPIN_RUN_SCROLL, 0, 0);
            break;
        case CaptureAction::Record: {
            pending_record_opts = MakeDefaultRecordOptions();
            if (!res.region.empty()) {
                pending_record_opts.region = res.region;
                has_pending_record_region = true;
            } else {
                has_pending_record_region = false;
            }
            PostMessageW(hwnd, WM_SNAPPIN_RUN_RECORD, 0, 0);
            break;
        }
        }
    }

    RecordOptions MakeDefaultRecordOptions() const {
        RecordOptions opts;
        opts.fps = config.record_fps;
        opts.format = (config.record_format == L"mp4") ? RecordFormat::Mp4 : RecordFormat::Gif;
        opts.capture_cursor = config.record_cursor;
        opts.show_key_click_indicator = config.record_show_clicks;
        return opts;
    }

    void StartScrollCapture(const RectI& region) {
        if (scroll_ctrl.IsActive()) {
            scroll_ctrl.Cancel();
            return;
        }
        RectI target = region;
        if (target.empty()) {
            POINT pt{};
            GetCursorPos(&pt);
            target = MonitorManager::MonitorFromPoint(pt.x, pt.y).work_area;
        }
        ScrollStitchOptions opts;
        scroll_ctrl.Start(hwnd, target, opts);
    }

    void StartRecordInteractive() {
        if (recorder_ctrl.IsActive()) {
            recorder_ctrl.Stop();
            return;
        }
        recorder_ctrl.StartInteractive(hwnd, MakeDefaultRecordOptions());
    }

    void PinFromClipboard() {
        if (Clipboard::HasImage()) {
            BgraImage img;
            if (Clipboard::ReadImage(hwnd, img) && !img.empty()) {
                PinPayload pp;
                pp.kind = PinKind::Image;
                pp.image = std::move(img);
                pin_mgr.CreatePin(pp);
                return;
            }
        }
        if (Clipboard::HasFiles()) {
            std::vector<std::wstring> files;
            if (Clipboard::ReadFiles(hwnd, files) && !files.empty()) {
                PinPayload pp;
                pp.kind = PinKind::File;
                pp.files = std::move(files);
                pin_mgr.CreatePin(pp);
                return;
            }
        }
        if (Clipboard::HasText()) {
            std::wstring text;
            if (Clipboard::ReadText(hwnd, text) && !text.empty()) {
                PinPayload pp;
                pp.kind = PinKind::Text;
                pp.text = std::move(text);
                pin_mgr.CreatePin(pp);
                return;
            }
        }
        ShowToast(L"SnapPin", L"剪贴板中没有可贴图的内容");
    }

    void ShowContextMenu() {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;

        const std::wstring cap_label = L"截图 (" + FormatHotKey(config.hk_capture) +
            ((!(config.hk_capture.modifiers == MOD_CONTROL && config.hk_capture.vk == '1')) ? L" / Ctrl+1)" : L")");
        const std::wstring pin_label = L"贴图（从剪贴板）(" + FormatHotKey(config.hk_pin_clipboard) + L")";
        const std::wstring scroll_label = L"滚动长截图 (" + FormatHotKey(config.hk_scroll) + L")";
        const std::wstring rec_label = L"区域录屏 (GIF/MP4) (" + FormatHotKey(config.hk_record) + L")";

        AppendMenuW(menu, MF_STRING, IDM_CAPTURE, cap_label.c_str());
        SetMenuDefaultItem(menu, IDM_CAPTURE, FALSE);

        HMENU delay_menu = CreatePopupMenu();
        AppendMenuW(delay_menu, MF_STRING, IDM_CAPTURE_DELAY_3, L"延时 3 秒截图");
        AppendMenuW(delay_menu, MF_STRING, IDM_CAPTURE_DELAY_5, L"延时 5 秒截图");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(delay_menu), L"延时截图");

        AppendMenuW(menu, MF_STRING, IDM_PIN_CLIPBOARD, pin_label.c_str());
        AppendMenuW(menu, MF_STRING, IDM_SCROLL_CAPTURE, scroll_label.c_str());
        AppendMenuW(menu, MF_STRING, IDM_RECORD_REGION, rec_label.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        HMENU pin_menu = CreatePopupMenu();
        AppendMenuW(pin_menu, MF_STRING | (pin_mgr.HistoryCount() == 0 ? MF_GRAYED : 0),
                    IDM_PIN_RESTORE_LAST, L"恢复上一个关闭的贴图");
        AppendMenuW(pin_menu, MF_STRING, IDM_PIN_SHOW_ALL, L"显示全部贴图");
        AppendMenuW(pin_menu, MF_STRING | (pin_mgr.ActiveCount() == 0 ? MF_GRAYED : 0),
                    IDM_PIN_CLOSE_ALL, L"关闭全部贴图");
        AppendMenuW(pin_menu, MF_STRING, IDM_PIN_DISABLE_CT, L"取消所有贴图鼠标穿透");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(pin_menu), L"贴图管理");

        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"设置...");
        AppendMenuW(menu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : MF_UNCHECKED),
                    IDM_AUTOSTART, L"开机自启");
        AppendMenuW(menu, MF_STRING, IDM_OPEN_DIR, L"打开保存/配置目录");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_EXIT, L"退出 SnapPin");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }

    void OpenConfigOrSaveDir() {
        const std::wstring dir = !config.save_dir.empty() ? config.save_dir : ConfigStore::GetDefaultSaveDir();
        PathUtil::EnsureDirectoryExists(dir);
        ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    LRESULT HandleMessage(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        if (taskbar_created_msg != 0 && msg == taskbar_created_msg) {
            tray_added = false;
            AddOrUpdateTrayIcon();
            return 0;
        }

        switch (msg) {
        case WM_SNAPPIN_TRAY_ICON:
            if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                ShowContextMenu();
            } else if (lp == WM_LBUTTONDBLCLK) {
                OpenSettings();
            }
            return 0;

        case WM_SNAPPIN_TRIGGER_CAPTURE:
            StartCapture(0);
            return 0;

        case WM_SNAPPIN_SHOW_SETTINGS:
            OpenSettings();
            ShowToast(L"SnapPin 已在后台运行", L"按 " + FormatHotKey(config.hk_capture) + L" 或 Ctrl+1 开始截图");
            return 0;

        case WM_SNAPPIN_QUIT:
            DestroyWindow(h);
            return 0;

        case WM_SNAPPIN_RUN_SCROLL:
            StartScrollCapture(pending_scroll_region);
            return 0;

        case WM_SNAPPIN_RUN_RECORD:
            if (has_pending_record_region) {
                recorder_ctrl.StartRegion(h, pending_record_opts);
            } else {
                recorder_ctrl.StartInteractive(h, pending_record_opts);
            }
            return 0;

        case WM_SNAPPIN_OCR_DONE: {
            std::unique_ptr<AsyncOcrPayload> payload(reinterpret_cast<AsyncOcrPayload*>(lp));
            if (payload) {
                const std::wstring copy_text = !payload->ocr_text.empty() ? payload->ocr_text : payload->qr_text;
                if (!copy_text.empty()) {
                    Clipboard::WriteText(h, copy_text);
                }
                ShowOcrResultWindow(
                    h,
                    payload->ocr_text,
                    payload->language_tag,
                    payload->qr_text,
                    payload->error,
                    [this](const std::wstring& txt) {
                        PinPayload pp;
                        pp.kind = PinKind::Text;
                        pp.text = txt;
                        pin_mgr.CreatePin(pp);
                    });
            }
            return 0;
        }

        case WM_HOTKEY:
            switch (static_cast<int>(wp)) {
            case HK_CAPTURE:
            case HK_CAPTURE_BACKUP:
                StartCapture(0);
                break;
            case HK_PIN_CLIPBOARD:
            case HK_PIN_BACKUP:
                PinFromClipboard();
                break;
            case HK_OCR:
                StartCapture(0);
                break;
            case HK_SCROLL:
                StartScrollCapture(RectI{});
                break;
            case HK_RECORD:
                StartRecordInteractive();
                break;
            case HK_TOGGLE_PINS:
                pin_mgr.ToggleAllVisible();
                break;
            case HK_QUICK_SAVE: {
                BgraImage img;
                RectI bounds;
                if (ScreenCapture::CaptureVirtualScreen(img, bounds, config.capture_cursor)) {
                    CaptureResult r;
                    r.action = CaptureAction::QuickSave;
                    r.region = bounds;
                    r.image = std::move(img);
                    HandleCaptureResult(r);
                }
                break;
            }
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
            case IDM_CAPTURE:          StartCapture(0); break;
            case IDM_CAPTURE_DELAY_3:  StartCapture(3); break;
            case IDM_CAPTURE_DELAY_5:  StartCapture(5); break;
            case IDM_PIN_CLIPBOARD:    PinFromClipboard(); break;
            case IDM_SCROLL_CAPTURE:   StartScrollCapture(RectI{}); break;
            case IDM_RECORD_REGION:    StartRecordInteractive(); break;
            case IDM_PIN_RESTORE_LAST: pin_mgr.RestoreLastClosed(); break;
            case IDM_PIN_SHOW_ALL:     pin_mgr.ShowAll(); break;
            case IDM_PIN_CLOSE_ALL:    pin_mgr.CloseAll(); break;
            case IDM_PIN_DISABLE_CT:
                pin_mgr.DisableClickThroughAll();
                ShowToast(L"SnapPin", L"已取消所有贴图鼠标穿透");
                break;
            case IDM_SETTINGS:
                OpenSettings();
                break;
            case IDM_AUTOSTART: {
                const bool next = !IsAutostartEnabled();
                if (SetAutostartEnabled(next)) {
                    config.autostart = next;
                    ConfigStore::Save(config);
                    ShowToast(L"SnapPin", next ? L"已开启开机自启" : L"已关闭开机自启");
                }
                break;
            }
            case IDM_OPEN_DIR:
                OpenConfigOrSaveDir();
                break;
            case IDM_EXIT:
                DestroyWindow(h);
                break;
            }
            return 0;

        case WM_DESTROY:
            UnregisterAllHotKeys();
            RemoveTrayIcon();
            capture_ctrl.Cancel();
            scroll_ctrl.Cancel();
            recorder_ctrl.Cancel();
            pin_mgr.CloseAll();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

TrayApp::TrayApp(HINSTANCE hinstance) : impl_(new Impl()) {
    impl_->hinstance = hinstance;
}

TrayApp::~TrayApp() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool TrayApp::Initialize(bool launch_capture_immediately) {
    ConfigStore::Load(impl_->config);
    impl_->taskbar_created_msg = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = Impl::HostWndProc;
    wc.hInstance = impl_->hinstance;
    wc.hIcon = LoadIconW(impl_->hinstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        impl_->hinstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    wc.lpszClassName = kTrayHostClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    HWND hwnd = CreateWindowExW(
        0,
        kTrayHostClassName,
        L"SnapPin",
        WS_OVERLAPPEDWINDOW,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        impl_->hinstance,
        impl_);
    if (!hwnd) {
        return false;
    }
    impl_->hwnd = hwnd;

    // Wire cross-module callbacks.
    impl_->capture_ctrl.SetCallback([this](const CaptureResult& res) {
        impl_->HandleCaptureResult(res);
    });
    impl_->pin_mgr.SetOcrCallback([this](uint64_t, const BgraImage& img) {
        impl_->RunOcrAndQr(img);
    });
    // Leave pin annotate_cb unset so PinWindowManager uses its built-in in-place annotation editor.
    impl_->scroll_ctrl.SetCallback([this](const BgraImage& stitched, bool cancelled) {
        if (!cancelled && !stitched.empty()) {
            Clipboard::WriteImage(impl_->hwnd, stitched, impl_->config.copy_transparent_png_format);
            PinPayload pp;
            pp.kind = PinKind::Image;
            pp.image = stitched;
            impl_->pin_mgr.CreatePin(pp);
            impl_->ShowToast(L"SnapPin 滚动长截图", L"已复制到剪贴板并贴图预览");
        }
    });
    impl_->recorder_ctrl.SetFinishedCallback([this](const std::wstring& path, RecordFormat) {
        if (!path.empty()) {
            Logger::Info("Recording finished: " + PathUtil::WideToUtf8(path));
            impl_->ShowToast(L"SnapPin 录屏完成", path);
        }
    });

    impl_->AddOrUpdateTrayIcon();
    impl_->RegisterAllHotKeys();

    if (launch_capture_immediately) {
        PostMessageW(hwnd, WM_SNAPPIN_TRIGGER_CAPTURE, 0, 0);
    } else {
        std::wstring tip = L"按 " + FormatHotKey(impl_->config.hk_capture);
        if (!(impl_->config.hk_capture.modifiers == MOD_CONTROL && impl_->config.hk_capture.vk == '1')) {
            tip += L" 或 Ctrl+1";
        }
        tip += L" 开始截图，右键托盘图标打开设置";
        if (impl_->hk_status.capture == HotKeyRegState::HookFallback) {
            tip += L"（热键兼容接管中）";
        } else if (impl_->hk_status.capture == HotKeyRegState::Failed) {
            tip += L"（注意：截图热键被占用，请在设置中更换）";
        }
        impl_->ShowToast(L"SnapPin 已在后台运行", tip);
    }
    return true;
}

int TrayApp::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void TrayApp::Shutdown() {
    if (!impl_ || impl_->shutdown_done) return;
    impl_->shutdown_done = true;
    if (impl_->hwnd && IsWindow(impl_->hwnd)) {
        DestroyWindow(impl_->hwnd);
    }
    impl_->hwnd = nullptr;
}

} // namespace snappin
