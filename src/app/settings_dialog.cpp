#include "app_state.h"

#include <windows.h>
#include <commctrl.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <filesystem>
#include <string>

#include "snappin/common.h"

using Microsoft::WRL::ComPtr;

namespace snappin {

namespace {

constexpr wchar_t kSettingsWindowClass[] = L"SnapPin_SettingsWindow";

enum ControlId {
    IDC_HK_CAPTURE = 3001,
    IDC_HK_PIN,
    IDC_HK_SCROLL,
    IDC_HK_RECORD,
    IDC_SAVE_DIR,
    IDC_BROWSE_DIR,
    IDC_IMG_FORMAT,
    IDC_AUTO_COPY,
    IDC_CORNER_RADIUS,
    IDC_PADDING,
    IDC_SHADOW_ENABLED,
    IDC_TRANSPARENT_BG,
    IDC_REC_FPS,
    IDC_REC_FORMAT,
    IDC_REC_CURSOR,
    IDC_REC_CLICKS,
    IDC_AUTOSTART,
    IDC_BTN_SAVE,
    IDC_BTN_CANCEL
};

int ScalePx(int v, int dpi) {
    return MulDiv(v, dpi, 96);
}

WORD ModifiersToHotkeyFlags(uint32_t mods) {
    WORD f = 0;
    if (mods & MOD_ALT) f |= HOTKEYF_ALT;
    if (mods & MOD_CONTROL) f |= HOTKEYF_CONTROL;
    if (mods & MOD_SHIFT) f |= HOTKEYF_SHIFT;
    return f;
}

uint32_t HotkeyFlagsToModifiers(WORD f) {
    uint32_t mods = 0;
    if (f & HOTKEYF_ALT) mods |= MOD_ALT;
    if (f & HOTKEYF_CONTROL) mods |= MOD_CONTROL;
    if (f & HOTKEYF_SHIFT) mods |= MOD_SHIFT;
    return mods;
}

void SetHotKeyControl(HWND ctl, const HotKeyConfig& hk) {
    if (!ctl) return;
    if (hk.enabled && hk.vk != 0) {
        SendMessageW(ctl, HKM_SETHOTKEY, MAKEWPARAM(MAKEWORD(hk.vk, ModifiersToHotkeyFlags(hk.modifiers)), 0), 0);
    } else {
        SendMessageW(ctl, HKM_SETHOTKEY, 0, 0);
    }
}

HotKeyConfig GetHotKeyControl(HWND ctl, const HotKeyConfig& fallback) {
    if (!ctl) return fallback;
    const LRESULT v = SendMessageW(ctl, HKM_GETHOTKEY, 0, 0);
    const uint32_t vk = LOBYTE(LOWORD(v));
    const uint32_t mods = HotkeyFlagsToModifiers(HIBYTE(LOWORD(v)));
    HotKeyConfig out = fallback;
    if (vk == 0) {
        out.enabled = false;
        out.vk = 0;
        out.modifiers = 0;
    } else {
        out.enabled = true;
        out.vk = vk;
        out.modifiers = mods;
    }
    return out;
}

std::wstring GetControlText(HWND ctl) {
    if (!ctl) return {};
    const int len = GetWindowTextLengthW(ctl);
    if (len <= 0) return {};
    std::wstring s(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(ctl, s.data(), len + 1);
    s.resize(copied > 0 ? static_cast<size_t>(copied) : 0);
    return s;
}

std::wstring BrowseForFolder(HWND owner, const std::wstring& initial) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        return {};
    }
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dlg->SetTitle(L"选择默认快速保存目录（例如 Obsidian 附件目录）");

    if (!initial.empty()) {
        ComPtr<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dlg->SetFolder(folder.Get());
        }
    }

    if (FAILED(dlg->Show(owner))) {
        return {};
    }
    ComPtr<IShellItem> result;
    if (FAILED(dlg->GetResult(&result)) || !result) {
        return {};
    }
    PWSTR path = nullptr;
    if (FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) {
        return {};
    }
    std::wstring out = path;
    CoTaskMemFree(path);
    return out;
}

struct SettingsWindowData {
    AppConfig config;
    HotKeyStatusSnapshot hk_status;
    std::function<void(const AppConfig&)> on_saved;
    FontGuard font_ui;
    FontGuard font_bold;
    int dpi = 96;
    int content_height = 0;
    int scroll_y = 0;

    HWND hk_capture = nullptr;
    HWND hk_pin = nullptr;
    HWND hk_scroll = nullptr;
    HWND hk_record = nullptr;
    HWND edit_save_dir = nullptr;
    HWND cmb_img_fmt = nullptr;
    HWND chk_auto_copy = nullptr;
    HWND edit_radius = nullptr;
    HWND edit_padding = nullptr;
    HWND chk_shadow = nullptr;
    HWND chk_trans_bg = nullptr;
    HWND cmb_fps = nullptr;
    HWND cmb_rec_fmt = nullptr;
    HWND chk_rec_cursor = nullptr;
    HWND chk_rec_clicks = nullptr;
    HWND chk_autostart = nullptr;
};

HWND MakeLabel(HWND parent, HINSTANCE hinst, HFONT font, const wchar_t* text, int x, int y, int w, int h) {
    HWND ctl = CreateWindowExW(
        0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE,
        x, y, w, h, parent, nullptr, hinst, nullptr);
    SendMessageW(ctl, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    return ctl;
}

HWND MakeCheck(HWND parent, HINSTANCE hinst, HFONT font, int id, const wchar_t* text, int x, int y, int w, int h, bool checked) {
    HWND ctl = CreateWindowExW(
        0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
        x, y, w, h, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst, nullptr);
    SendMessageW(ctl, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    SendMessageW(ctl, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
    return ctl;
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* data = reinterpret_cast<SettingsWindowData*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        data = static_cast<SettingsWindowData*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(data));
        HINSTANCE hi = cs->hInstance;
        data->dpi = static_cast<int>(MonitorManager::GetDpiForWindow(hwnd));
        const int d = data->dpi;
        data->font_ui.reset(CreateUiFont(ScalePx(13, d)));
        data->font_bold.reset(CreateUiFont(ScalePx(13, d), true));
        HFONT fui = data->font_ui.get();
        HFONT fbold = data->font_bold.get();

        const int pad = ScalePx(18, d);
        const int label_w = ScalePx(118, d);
        const int row_h = ScalePx(26, d);
        const int gap_y = ScalePx(8, d);
        const int content_w = ScalePx(484, d);
        int y = pad;

        auto section = [&](const wchar_t* title) {
            MakeLabel(hwnd, hi, fbold, title, pad, y, content_w, ScalePx(22, d));
            y += ScalePx(24, d);
        };

        auto make_hk_row = [&](const wchar_t* lbl, int id, const HotKeyConfig& hk, HotKeyRegState st, HWND& out_ctl) {
            MakeLabel(hwnd, hi, fui, lbl, pad + ScalePx(8, d), y, label_w, row_h);
            out_ctl = CreateWindowExW(
                0, HOTKEY_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP,
                pad + label_w + ScalePx(12, d), y, ScalePx(220, d), row_h,
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
            SendMessageW(out_ctl, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);
            SetHotKeyControl(out_ctl, hk);
            std::wstring status_txt = L"[" + std::wstring(HotKeyRegStateLabel(st)) + L"]";
            MakeLabel(hwnd, hi, fui, status_txt.c_str(), pad + label_w + ScalePx(240, d), y, ScalePx(100, d), row_h);
            y += row_h + gap_y;
        };

        section(L"全局快捷键");
        make_hk_row(L"截图:", IDC_HK_CAPTURE, data->config.hk_capture, data->hk_status.capture, data->hk_capture);
        make_hk_row(L"贴图剪贴板:", IDC_HK_PIN, data->config.hk_pin_clipboard, data->hk_status.pin_clipboard, data->hk_pin);
        make_hk_row(L"滚动长截图:", IDC_HK_SCROLL, data->config.hk_scroll, data->hk_status.scroll, data->hk_scroll);
        make_hk_row(L"区域录屏:", IDC_HK_RECORD, data->config.hk_record, data->hk_status.record, data->hk_record);
        y += ScalePx(6, d);

        section(L"保存与剪贴板");
        MakeLabel(hwnd, hi, fui, L"快速保存目录:", pad + ScalePx(8, d), y, label_w, row_h);
        const int browse_w = ScalePx(72, d);
        const int edit_w = content_w - label_w - browse_w - ScalePx(28, d);
        data->edit_save_dir = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", data->config.save_dir.c_str(),
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_TABSTOP,
            pad + label_w + ScalePx(12, d), y, edit_w, row_h,
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_SAVE_DIR)), hi, nullptr);
        SendMessageW(data->edit_save_dir, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);
        HWND btn_browse = CreateWindowExW(
            0, L"BUTTON", L"浏览...", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            pad + label_w + ScalePx(18, d) + edit_w, y, browse_w, row_h,
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BROWSE_DIR)), hi, nullptr);
        SendMessageW(btn_browse, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);
        y += row_h + gap_y;

        MakeLabel(hwnd, hi, fui, L"默认图片格式:", pad + ScalePx(8, d), y, label_w, row_h);
        data->cmb_img_fmt = CreateWindowExW(
            0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_TABSTOP,
            pad + label_w + ScalePx(12, d), y, ScalePx(100, d), ScalePx(120, d),
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_IMG_FORMAT)), hi, nullptr);
        SendMessageW(data->cmb_img_fmt, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);
        SendMessageW(data->cmb_img_fmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"png"));
        SendMessageW(data->cmb_img_fmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"jpg"));
        SendMessageW(data->cmb_img_fmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"bmp"));
        int fmt_idx = 0;
        if (data->config.image_format == L"jpg" || data->config.image_format == L"jpeg") fmt_idx = 1;
        else if (data->config.image_format == L"bmp") fmt_idx = 2;
        SendMessageW(data->cmb_img_fmt, CB_SETCURSEL, fmt_idx, 0);

        data->chk_auto_copy = MakeCheck(
            hwnd, hi, fui, IDC_AUTO_COPY, L"保存后自动复制到剪贴板",
            pad + label_w + ScalePx(128, d), y, ScalePx(220, d), row_h,
            data->config.auto_copy_on_save);
        y += row_h + ScalePx(14, d);

        section(L"默认美化预设");
        MakeLabel(hwnd, hi, fui, L"圆角半径 (px):", pad + ScalePx(8, d), y, label_w, row_h);
        data->edit_radius = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT",
            std::to_wstring(static_cast<int>(data->config.default_corner_radius)).c_str(),
            WS_CHILD | WS_VISIBLE | ES_NUMBER,
            pad + label_w + ScalePx(12, d), y, ScalePx(72, d), row_h,
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CORNER_RADIUS)), hi, nullptr);
        SendMessageW(data->edit_radius, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);

        MakeLabel(hwnd, hi, fui, L"外边距 (px):", pad + label_w + ScalePx(104, d), y, ScalePx(90, d), row_h);
        data->edit_padding = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT",
            std::to_wstring(data->config.beautify.padding).c_str(),
            WS_CHILD | WS_VISIBLE | ES_NUMBER,
            pad + label_w + ScalePx(198, d), y, ScalePx(72, d), row_h,
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PADDING)), hi, nullptr);
        SendMessageW(data->edit_padding, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);
        y += row_h + gap_y;

        data->chk_shadow = MakeCheck(
            hwnd, hi, fui, IDC_SHADOW_ENABLED, L"启用柔和阴影",
            pad + ScalePx(8, d), y, ScalePx(160, d), row_h,
            data->config.beautify.shadow_enabled);
        data->chk_trans_bg = MakeCheck(
            hwnd, hi, fui, IDC_TRANSPARENT_BG, L"使用透明背景（适合 Obsidian）",
            pad + ScalePx(180, d), y, ScalePx(270, d), row_h,
            data->config.beautify.transparent_background);
        y += row_h + ScalePx(14, d);

        section(L"区域录屏");
        MakeLabel(hwnd, hi, fui, L"默认帧率 (FPS):", pad + ScalePx(8, d), y, label_w, row_h);
        data->cmb_fps = CreateWindowExW(
            0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
            pad + label_w + ScalePx(12, d), y, ScalePx(90, d), ScalePx(120, d),
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_REC_FPS)), hi, nullptr);
        SendMessageW(data->cmb_fps, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);
        SendMessageW(data->cmb_fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"10"));
        SendMessageW(data->cmb_fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"15"));
        SendMessageW(data->cmb_fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"24"));
        int fps_idx = 1;
        if (data->config.record_fps <= 10) fps_idx = 0;
        else if (data->config.record_fps >= 24) fps_idx = 2;
        SendMessageW(data->cmb_fps, CB_SETCURSEL, fps_idx, 0);

        MakeLabel(hwnd, hi, fui, L"默认格式:", pad + label_w + ScalePx(120, d), y, ScalePx(70, d), row_h);
        data->cmb_rec_fmt = CreateWindowExW(
            0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
            pad + label_w + ScalePx(194, d), y, ScalePx(90, d), ScalePx(120, d),
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_REC_FORMAT)), hi, nullptr);
        SendMessageW(data->cmb_rec_fmt, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);
        SendMessageW(data->cmb_rec_fmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"gif"));
        SendMessageW(data->cmb_rec_fmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"mp4"));
        SendMessageW(data->cmb_rec_fmt, CB_SETCURSEL, data->config.record_format == L"mp4" ? 1 : 0, 0);
        y += row_h + gap_y;

        data->chk_rec_cursor = MakeCheck(
            hwnd, hi, fui, IDC_REC_CURSOR, L"录制鼠标光标",
            pad + ScalePx(8, d), y, ScalePx(150, d), row_h,
            data->config.record_cursor);
        data->chk_rec_clicks = MakeCheck(
            hwnd, hi, fui, IDC_REC_CLICKS, L"显示点击波纹提示",
            pad + ScalePx(180, d), y, ScalePx(180, d), row_h,
            data->config.record_show_clicks);
        y += row_h + ScalePx(14, d);

        section(L"系统");
        data->chk_autostart = MakeCheck(
            hwnd, hi, fui, IDC_AUTOSTART, L"开机自动启动 SnapPin",
            pad + ScalePx(8, d), y, ScalePx(220, d), row_h,
            IsAutostartEnabled());
        y += row_h + ScalePx(4, d);

        const std::wstring cfg_path = ConfigStore::ResolveConfigPath();
        const std::wstring portable_path = (std::filesystem::path(ConfigStore::GetExeDirectory()) / L"config.json").wstring();
        const bool is_portable = (_wcsicmp(cfg_path.c_str(), portable_path.c_str()) == 0);
        const std::wstring mode_text = (is_portable ? L"当前为便携模式: " : L"当前配置文件: ") + cfg_path;
        HWND lbl_cfg = MakeLabel(hwnd, hi, fui, mode_text.c_str(), pad + ScalePx(8, d), y, content_w - ScalePx(12, d), ScalePx(22, d));
        SetWindowLongPtrW(lbl_cfg, GWL_STYLE, GetWindowLongPtrW(lbl_cfg, GWL_STYLE) | SS_PATHELLIPSIS);
        y += ScalePx(34, d);

        const int btn_w = ScalePx(96, d);
        const int btn_h = ScalePx(32, d);
        HWND btn_save = CreateWindowExW(
            0, L"BUTTON", L"保存", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
            pad + content_w - btn_w * 2 - ScalePx(10, d), y, btn_w, btn_h,
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BTN_SAVE)), hi, nullptr);
        SendMessageW(btn_save, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);
        HWND btn_cancel = CreateWindowExW(
            0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            pad + content_w - btn_w, y, btn_w, btn_h,
            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BTN_CANCEL)), hi, nullptr);
        SendMessageW(btn_cancel, WM_SETFONT, reinterpret_cast<WPARAM>(fui), TRUE);

        data->content_height = y + btn_h + pad;
        data->scroll_y = 0;

        // Resize window to fit all content (clamped to current monitor work area).
        POINT cur_pt{};
        GetCursorPos(&cur_pt);
        const MonitorInfo mon = MonitorManager::MonitorFromPoint(cur_pt.x, cur_pt.y);
        const int max_client_h = std::max(ScalePx(320, d), mon.work_area.height() - ScalePx(80, d));
        const bool need_scroll = (data->content_height > max_client_h);
        const int target_client_h = need_scroll ? max_client_h : data->content_height;
        const int target_client_w = ScalePx(520, d) + (need_scroll ? GetSystemMetrics(SM_CXVSCROLL) : 0);

        DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
        if (need_scroll) {
            style |= WS_VSCROLL;
        } else {
            style &= ~WS_VSCROLL;
        }
        SetWindowLongPtrW(hwnd, GWL_STYLE, style);

        RECT adj{0, 0, target_client_w, target_client_h};
        AdjustWindowRectEx(&adj, style, FALSE, static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)));
        const int win_w = adj.right - adj.left;
        const int win_h = adj.bottom - adj.top;
        const int win_x = mon.work_area.left + (mon.work_area.width() - win_w) / 2;
        const int win_y = mon.work_area.top + (mon.work_area.height() - win_h) / 2;
        SetWindowPos(hwnd, nullptr, win_x, win_y, win_w, win_h, SWP_NOZORDER | SWP_FRAMECHANGED);

        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wp);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, GetSysColor(COLOR_WINDOWTEXT));
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_SIZE: {
        if (!data || data->content_height <= 0) break;
        const int client_h = HIWORD(lp);
        SCROLLINFO si{};
        si.cbSize = sizeof(si);
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMin = 0;
        si.nMax = std::max(0, data->content_height - 1);
        si.nPage = static_cast<UINT>(std::max(1, client_h));
        const int max_pos = std::max(0, data->content_height - client_h);
        const int new_y = std::clamp(data->scroll_y, 0, max_pos);
        if (new_y != data->scroll_y) {
            ScrollWindowEx(hwnd, 0, data->scroll_y - new_y, nullptr, nullptr, nullptr, nullptr,
                           SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
            data->scroll_y = new_y;
        }
        si.nPos = data->scroll_y;
        SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
        return 0;
    }
    case WM_VSCROLL: {
        if (!data || data->content_height <= 0) break;
        SCROLLINFO si{};
        si.cbSize = sizeof(si);
        si.fMask = SIF_ALL;
        GetScrollInfo(hwnd, SB_VERT, &si);
        int new_y = si.nPos;
        switch (LOWORD(wp)) {
        case SB_TOP:        new_y = si.nMin; break;
        case SB_BOTTOM:     new_y = si.nMax; break;
        case SB_LINEUP:     new_y -= ScalePx(28, data->dpi); break;
        case SB_LINEDOWN:   new_y += ScalePx(28, data->dpi); break;
        case SB_PAGEUP:     new_y -= static_cast<int>(si.nPage); break;
        case SB_PAGEDOWN:   new_y += static_cast<int>(si.nPage); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION:
            new_y = si.nTrackPos;
            break;
        default:
            break;
        }
        const int max_pos = std::max(0, static_cast<int>(si.nMax) - static_cast<int>(si.nPage) + 1);
        new_y = std::clamp(new_y, 0, max_pos);
        if (new_y != data->scroll_y) {
            ScrollWindowEx(hwnd, 0, data->scroll_y - new_y, nullptr, nullptr, nullptr, nullptr,
                           SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
            data->scroll_y = new_y;
            si.fMask = SIF_POS;
            si.nPos = new_y;
            SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
            UpdateWindow(hwnd);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (!data || data->content_height <= 0) break;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int max_pos = std::max<int>(0, data->content_height - static_cast<int>(rc.bottom - rc.top));
        if (max_pos <= 0) return 0;
        const short delta = GET_WHEEL_DELTA_WPARAM(wp);
        const int step = ScalePx(48, data->dpi);
        const int new_y = std::clamp(data->scroll_y - (delta / WHEEL_DELTA) * step, 0, max_pos);
        if (new_y != data->scroll_y) {
            ScrollWindowEx(hwnd, 0, data->scroll_y - new_y, nullptr, nullptr, nullptr, nullptr,
                           SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
            data->scroll_y = new_y;
            SCROLLINFO si{};
            si.cbSize = sizeof(si);
            si.fMask = SIF_POS;
            si.nPos = new_y;
            SetScrollInfo(hwnd, SB_VERT, &si, TRUE);
            UpdateWindow(hwnd);
        }
        return 0;
    }
    case WM_COMMAND: {
        if (!data) break;
        const int id = LOWORD(wp);
        if (id == IDC_BROWSE_DIR) {
            const std::wstring picked = BrowseForFolder(hwnd, GetControlText(data->edit_save_dir));
            if (!picked.empty()) {
                SetWindowTextW(data->edit_save_dir, picked.c_str());
            }
            return 0;
        }
        if (id == IDC_BTN_SAVE) {
            AppConfig cfg = data->config;
            cfg.hk_capture = GetHotKeyControl(data->hk_capture, cfg.hk_capture);
            cfg.hk_pin_clipboard = GetHotKeyControl(data->hk_pin, cfg.hk_pin_clipboard);
            cfg.hk_scroll = GetHotKeyControl(data->hk_scroll, cfg.hk_scroll);
            cfg.hk_record = GetHotKeyControl(data->hk_record, cfg.hk_record);

            std::wstring dir = GetControlText(data->edit_save_dir);
            if (!dir.empty()) {
                cfg.save_dir = dir;
            }
            const int fmt_sel = static_cast<int>(SendMessageW(data->cmb_img_fmt, CB_GETCURSEL, 0, 0));
            cfg.image_format = (fmt_sel == 1) ? L"jpg" : (fmt_sel == 2 ? L"bmp" : L"png");
            cfg.auto_copy_on_save = (SendMessageW(data->chk_auto_copy, BM_GETCHECK, 0, 0) == BST_CHECKED);

            const int radius = std::clamp(_wtoi(GetControlText(data->edit_radius).c_str()), 0, 128);
            const int padding = std::clamp(_wtoi(GetControlText(data->edit_padding).c_str()), 0, 200);
            cfg.default_corner_radius = static_cast<float>(radius);
            cfg.beautify.corner_radius = static_cast<float>(radius);
            cfg.beautify.padding = padding;
            cfg.beautify.shadow_enabled = (SendMessageW(data->chk_shadow, BM_GETCHECK, 0, 0) == BST_CHECKED);
            cfg.beautify.transparent_background = (SendMessageW(data->chk_trans_bg, BM_GETCHECK, 0, 0) == BST_CHECKED);

            const int fps_sel = static_cast<int>(SendMessageW(data->cmb_fps, CB_GETCURSEL, 0, 0));
            cfg.record_fps = (fps_sel == 0) ? 10 : (fps_sel == 2 ? 24 : 15);
            const int rec_fmt_sel = static_cast<int>(SendMessageW(data->cmb_rec_fmt, CB_GETCURSEL, 0, 0));
            cfg.record_format = (rec_fmt_sel == 1) ? L"mp4" : L"gif";
            cfg.record_cursor = (SendMessageW(data->chk_rec_cursor, BM_GETCHECK, 0, 0) == BST_CHECKED);
            cfg.record_show_clicks = (SendMessageW(data->chk_rec_clicks, BM_GETCHECK, 0, 0) == BST_CHECKED);

            const bool want_autostart = (SendMessageW(data->chk_autostart, BM_GETCHECK, 0, 0) == BST_CHECKED);
            cfg.autostart = want_autostart;
            SetAutostartEnabled(want_autostart);

            std::wstring err;
            if (!ConfigStore::Save(cfg, L"", &err)) {
                MessageBoxW(hwnd, (L"保存配置失败: " + err).c_str(), L"SnapPin", MB_ICONERROR | MB_OK);
                return 0;
            }
            if (data->on_saved) {
                data->on_saved(cfg);
            }
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDC_BTN_CANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_NCDESTROY:
        delete data;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void RegisterSettingsClass(HINSTANCE hinst) {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SettingsWndProc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    wc.lpszClassName = kSettingsWindowClass;
    RegisterClassExW(&wc);
    registered = true;
}

} // namespace

void ShowSettingsDialog(
    HWND owner,
    const AppConfig& current_config,
    const HotKeyStatusSnapshot& hk_status,
    std::function<void(const AppConfig&)> on_saved) {
    if (HWND existing = FindWindowW(kSettingsWindowClass, nullptr)) {
        ShowWindow(existing, SW_RESTORE);
        SetForegroundWindow(existing);
        return;
    }

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    RegisterSettingsClass(hinst);

    auto data = std::make_unique<SettingsWindowData>();
    data->config = current_config;
    data->hk_status = hk_status;
    data->on_saved = std::move(on_saved);

    POINT pt{};
    GetCursorPos(&pt);
    const MonitorInfo mon = MonitorManager::MonitorFromPoint(pt.x, pt.y);
    const int dpi = static_cast<int>(mon.dpi_x);
    const int init_h = std::min(ScalePx(630, dpi), std::max(ScalePx(360, dpi), mon.work_area.height() - ScalePx(80, dpi)));
    RECT desired{0, 0, ScalePx(520, dpi), init_h};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VSCROLL;
    AdjustWindowRectEx(&desired, style, FALSE, 0);
    const int w = desired.right - desired.left;
    const int h = desired.bottom - desired.top;
    const int x = mon.work_area.left + (mon.work_area.width() - w) / 2;
    const int y = mon.work_area.top + (mon.work_area.height() - h) / 2;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST,
        kSettingsWindowClass,
        L"SnapPin 设置",
        style | WS_VISIBLE,
        x, y, w, h,
        owner,
        nullptr,
        hinst,
        data.get());
    if (hwnd) {
        data.release();
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);
    }
}

} // namespace snappin
