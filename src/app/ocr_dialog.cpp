#include "app_state.h"

#include <windows.h>
#include <shellapi.h>

#include <memory>
#include <string>

#include "snappin/common.h"

namespace snappin {

namespace {

constexpr wchar_t kOcrWindowClass[] = L"SnapPin_OcrResultWindow";
constexpr int IDC_OCR_EDIT = 2001;
constexpr int IDC_OCR_COPY = 2002;
constexpr int IDC_OCR_PIN = 2003;
constexpr int IDC_OCR_CLOSE = 2004;
constexpr int IDC_OCR_QR_LABEL = 2005;
constexpr int IDC_OCR_QR_OPEN = 2006;

struct OcrWindowData {
    std::wstring ocr_text;
    std::wstring qr_text;
    std::wstring display_text;
    std::function<void(const std::wstring&)> on_pin_text;
    FontGuard font_ui;
    FontGuard font_bold;
    HWND edit_hwnd = nullptr;
    HWND btn_copy = nullptr;
    HWND btn_pin = nullptr;
    HWND btn_close = nullptr;
    HWND lbl_qr = nullptr;
    HWND btn_open_qr = nullptr;
    int dpi = 96;
};

int ScalePx(int v, int dpi) {
    return MulDiv(v, dpi, 96);
}

bool LooksLikeUrl(const std::wstring& s) {
    return s.rfind(L"http://", 0) == 0 || s.rfind(L"https://", 0) == 0;
}

void LayoutOcrControls(HWND hwnd, OcrWindowData* data) {
    if (!data) return;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;
    const int pad = ScalePx(12, data->dpi);
    const int btn_h = ScalePx(30, data->dpi);
    const int btn_w = ScalePx(92, data->dpi);
    const int gap = ScalePx(8, data->dpi);

    int top = pad;
    if (data->lbl_qr) {
        const int qr_h = ScalePx(26, data->dpi);
        const int open_w = data->btn_open_qr ? ScalePx(84, data->dpi) : 0;
        MoveWindow(
            data->lbl_qr,
            pad,
            top,
            cw - pad * 2 - (open_w > 0 ? open_w + gap : 0),
            qr_h,
            TRUE);
        if (data->btn_open_qr) {
            MoveWindow(data->btn_open_qr, cw - pad - open_w, top, open_w, qr_h, TRUE);
        }
        top += qr_h + gap;
    }

    const int edit_h = std::max(ScalePx(80, data->dpi), ch - top - pad * 2 - btn_h);
    if (data->edit_hwnd) {
        MoveWindow(data->edit_hwnd, pad, top, std::max(100, cw - pad * 2), edit_h, TRUE);
    }

    const int by = ch - pad - btn_h;
    int bx = cw - pad - btn_w;
    if (data->btn_close) {
        MoveWindow(data->btn_close, bx, by, btn_w, btn_h, TRUE);
        bx -= btn_w + gap;
    }
    if (data->btn_pin) {
        MoveWindow(data->btn_pin, bx, by, btn_w, btn_h, TRUE);
        bx -= btn_w + gap;
    }
    if (data->btn_copy) {
        MoveWindow(data->btn_copy, bx, by, btn_w, btn_h, TRUE);
    }
}

LRESULT CALLBACK OcrWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* data = reinterpret_cast<OcrWindowData*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        data = static_cast<OcrWindowData*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(data));
        data->dpi = static_cast<int>(MonitorManager::GetDpiForWindow(hwnd));
        data->font_ui.reset(CreateUiFont(ScalePx(14, data->dpi)));
        data->font_bold.reset(CreateUiFont(ScalePx(13, data->dpi), true));

        if (!data->qr_text.empty()) {
            const std::wstring label = L"二维码: " + data->qr_text;
            data->lbl_qr = CreateWindowExW(
                0, L"STATIC", label.c_str(),
                WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS | SS_CENTERIMAGE,
                0, 0, 100, 24, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_QR_LABEL)),
                cs->hInstance, nullptr);
            SendMessageW(data->lbl_qr, WM_SETFONT, reinterpret_cast<WPARAM>(data->font_bold.get()), TRUE);

            if (LooksLikeUrl(data->qr_text)) {
                data->btn_open_qr = CreateWindowExW(
                    0, L"BUTTON", L"打开链接",
                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                    0, 0, 80, 24, hwnd,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_QR_OPEN)),
                    cs->hInstance, nullptr);
                SendMessageW(data->btn_open_qr, WM_SETFONT, reinterpret_cast<WPARAM>(data->font_ui.get()), TRUE);
            }
        }

        // Convert lone LF to CRLF for Win32 multiline EDIT.
        std::wstring edit_text;
        edit_text.reserve(data->display_text.size() + 16);
        for (size_t i = 0; i < data->display_text.size(); ++i) {
            const wchar_t ch = data->display_text[i];
            if (ch == L'\n' && (i == 0 || data->display_text[i - 1] != L'\r')) {
                edit_text.push_back(L'\r');
            }
            edit_text.push_back(ch);
        }

        data->edit_hwnd = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", edit_text.c_str(),
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
            0, 0, 100, 100, hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_EDIT)),
            cs->hInstance, nullptr);
        SendMessageW(data->edit_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(data->font_ui.get()), TRUE);

        data->btn_copy = CreateWindowExW(
            0, L"BUTTON", L"复制全文",
            WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
            0, 0, 90, 28, hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_COPY)),
            cs->hInstance, nullptr);
        SendMessageW(data->btn_copy, WM_SETFONT, reinterpret_cast<WPARAM>(data->font_ui.get()), TRUE);

        data->btn_pin = CreateWindowExW(
            0, L"BUTTON", L"贴图为便签",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            0, 0, 90, 28, hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_PIN)),
            cs->hInstance, nullptr);
        SendMessageW(data->btn_pin, WM_SETFONT, reinterpret_cast<WPARAM>(data->font_ui.get()), TRUE);

        data->btn_close = CreateWindowExW(
            0, L"BUTTON", L"关闭",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            0, 0, 90, 28, hwnd,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_CLOSE)),
            cs->hInstance, nullptr);
        SendMessageW(data->btn_close, WM_SETFONT, reinterpret_cast<WPARAM>(data->font_ui.get()), TRUE);

        LayoutOcrControls(hwnd, data);
        return 0;
    }
    case WM_SIZE:
        LayoutOcrControls(hwnd, data);
        return 0;
    case WM_COMMAND: {
        if (!data) break;
        const int id = LOWORD(wp);
        if (id == IDC_OCR_COPY) {
            const std::wstring to_copy = !data->ocr_text.empty() ? data->ocr_text : data->qr_text;
            Clipboard::WriteText(hwnd, to_copy);
            SetWindowTextW(data->btn_copy, L"已复制");
            return 0;
        }
        if (id == IDC_OCR_PIN) {
            const std::wstring to_pin = !data->ocr_text.empty() ? data->ocr_text : data->qr_text;
            if (!to_pin.empty() && data->on_pin_text) {
                data->on_pin_text(to_pin);
            }
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDC_OCR_QR_OPEN && LooksLikeUrl(data->qr_text)) {
            ShellExecuteW(hwnd, L"open", data->qr_text.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (id == IDC_OCR_CLOSE) {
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

void RegisterOcrWindowClass(HINSTANCE hinst) {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OcrWindowProc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(
        hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    wc.lpszClassName = kOcrWindowClass;
    RegisterClassExW(&wc);
    registered = true;
}

} // namespace

void ShowOcrResultWindow(
    HWND owner,
    const std::wstring& ocr_text,
    const std::wstring& language_tag,
    const std::wstring& qr_text,
    const std::wstring& error_text,
    std::function<void(const std::wstring&)> on_pin_text) {
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    RegisterOcrWindowClass(hinst);

    auto data = std::make_unique<OcrWindowData>();
    data->ocr_text = ocr_text;
    data->qr_text = qr_text;
    data->on_pin_text = std::move(on_pin_text);
    if (!ocr_text.empty()) {
        data->display_text = ocr_text;
    } else if (!qr_text.empty()) {
        data->display_text = qr_text;
    } else if (!error_text.empty()) {
        data->display_text = L"识别失败: " + error_text;
    } else {
        data->display_text = L"未识别到文字或二维码。";
    }

    std::wstring title = L"SnapPin 识别结果";
    if (!language_tag.empty()) {
        std::wstring lang_label = language_tag;
        if (language_tag.rfind(L"zh-Hans", 0) == 0 || language_tag == L"zh-CN") {
            lang_label = L"简体中文";
        } else if (language_tag.rfind(L"zh-Hant", 0) == 0 || language_tag == L"zh-TW" || language_tag == L"zh-HK") {
            lang_label = L"繁体中文";
        } else if (language_tag.rfind(L"en", 0) == 0) {
            lang_label = L"英文";
        }
        title += L" (" + lang_label + L")";
    }

    POINT pt{};
    GetCursorPos(&pt);
    const MonitorInfo mon = MonitorManager::MonitorFromPoint(pt.x, pt.y);
    const int dpi = static_cast<int>(mon.dpi_x);
    const int w = ScalePx(520, dpi);
    const int h = ScalePx(qr_text.empty() ? 300 : 340, dpi);
    const int x = mon.work_area.left + (mon.work_area.width() - w) / 2;
    const int y = mon.work_area.top + (mon.work_area.height() - h) / 2;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST,
        kOcrWindowClass,
        title.c_str(),
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        x, y, w, h,
        owner,
        nullptr,
        hinst,
        data.get());
    if (hwnd) {
        data.release(); // owned by WM_NCDESTROY
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);
    }
}

} // namespace snappin
