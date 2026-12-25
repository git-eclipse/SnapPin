#include "snappin/recorder_api.h"

#include <windows.h>
#include <commdlg.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "snappin/common.h"

namespace snappin {

namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kBorderClassName[] = L"SnapPinRecorderBorderWnd";
constexpr wchar_t kPillClassName[] = L"SnapPinRecorderPillWnd";
constexpr wchar_t kSelectClassName[] = L"SnapPinRecorderSelectWnd";
constexpr wchar_t kExportClassName[] = L"SnapPinRecorderExportWnd";
constexpr wchar_t kCountdownClassName[] = L"SnapPinRecorderCountdownWnd";

constexpr int32_t kBorderThickness = 2;
constexpr UINT_PTR kTimerId = 1001;
constexpr UINT_PTR kCountdownTimerId = 1002;
constexpr int kCountdownSeconds = 3;

constexpr int kPillWidth = 384;
constexpr int kPillHeight = 40;
constexpr int kExportWidth = 388;
constexpr int kExportHeight = 62;

inline int ScalePx(int v, float s) noexcept {
    return static_cast<int>(v * s + 0.5f);
}

enum class PillHit {
    None = 0,
    PauseResume,
    Stop,
    Cancel,
    Fps,
    Format,
    Cursor,
    Drag
};

enum class ExportHit {
    None = 0,
    SaveAs,
    CopyFile,
    Pin,
    Dismiss,
    Drag
};

struct HitBtn {
    RECT rc{};
    int id = 0;
};

void ApplyRoundedWindow(HWND hwnd) {
    // Windows 11 rounded corners when supported (harmless NOOP on Win10).
    const DWORD pref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &pref, sizeof(pref));
}

void DrawRoundRectFill(HDC hdc, const RECT& r, int radius, COLORREF fill, COLORREF border = CLR_INVALID) {
    BrushGuard brush(CreateSolidBrush(fill));
    PenGuard pen(border == CLR_INVALID ? CreatePen(PS_NULL, 0, 0) : CreatePen(PS_SOLID, 1, border));
    HGDIOBJ old_b = SelectObject(hdc, brush.get());
    HGDIOBJ old_p = SelectObject(hdc, pen.get());
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(hdc, old_b);
    SelectObject(hdc, old_p);
}

int NextFps(int fps) noexcept {
    if (fps < 12) return 15;
    if (fps < 20) return 24;
    return 10;
}

std::wstring FormatElapsed(uint32_t ms) {
    const uint32_t total_sec = ms / 1000u;
    const uint32_t m = total_sec / 60u;
    const uint32_t s = total_sec % 60u;
    wchar_t buf[32]{};
    swprintf_s(buf, L"%02u:%02u", m, s);
    return buf;
}

std::wstring FormatFileSize(const std::wstring& path) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec) return L"";
    wchar_t buf[64]{};
    if (sz >= 1024ull * 1024ull) {
        swprintf_s(buf, L"%.1f MB", static_cast<double>(sz) / (1024.0 * 1024.0));
    } else {
        swprintf_s(buf, L"%.0f KB", std::max(1.0, static_cast<double>(sz) / 1024.0));
    }
    return buf;
}

bool EnsureClassRegistered(const wchar_t* name, WNDPROC proc, HBRUSH bg, HCURSOR cursor) {
    WNDCLASSEXW existing{};
    if (GetClassInfoExW(GetModuleHandleW(nullptr), name, &existing)) {
        return true;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = name;
    wc.hbrBackground = bg;
    wc.hCursor = cursor;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    return RegisterClassExW(&wc) != 0;
}

} // namespace

struct RecorderOverlayController::Impl {
    RecordFinishedCallback callback;
    HWND owner_hwnd = nullptr;
    RecordOptions options;
    RegionRecorder recorder;

    // 4 separate 2px border windows placed OUTSIDE the recording rectangle.
    std::array<HWND, 4> border_hwnds{};
    COLORREF border_color = RGB(239, 68, 68);

    HWND pill_hwnd = nullptr;
    HWND select_hwnd = nullptr;
    HWND export_hwnd = nullptr;
    HWND countdown_hwnd = nullptr;

    std::wstring last_output_path;
    RecordFormat last_format = RecordFormat::Gif;
    std::wstring export_status_msg;

    bool active = false;
    bool counting_down = false;
    int countdown_remaining = 0;
    bool selecting = false;
    bool dragging_sel = false;
    POINT sel_start{};
    POINT sel_current{};
    RectI virtual_bounds{};

    PillHit pill_hover = PillHit::None;
    ExportHit export_hover = ExportHit::None;
    std::vector<HitBtn> pill_buttons;
    std::vector<HitBtn> export_buttons;

    FontGuard ui_font;
    FontGuard mono_font;
    float ui_scale = 1.0f;
    float font_scale = -1.0f;

    void EnsureFonts() {
        if (ui_font && mono_font && std::abs(font_scale - ui_scale) < 0.01f) return;
        font_scale = ui_scale;
        ui_font.reset(CreateFontW(
            -ScalePx(13, ui_scale), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI"));
        mono_font.reset(CreateFontW(
            -ScalePx(13, ui_scale), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas"));
    }

    static Impl* FromHwnd(HWND hwnd) noexcept {
        return reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    static LRESULT CALLBACK BorderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        Impl* self = FromHwnd(hwnd);
        if (msg == WM_ERASEBKGND) {
            return 1;
        }
        if (msg == WM_PAINT && self) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            BrushGuard br(CreateSolidBrush(self->border_color));
            FillRect(hdc, &rc, br.get());
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static LRESULT CALLBACK SelectProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        Impl* self = FromHwnd(hwnd);
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                self->DestroySelect();
                self->active = false;
                return 0;
            }
            break;
        case WM_RBUTTONDOWN:
            self->DestroySelect();
            self->active = false;
            return 0;
        case WM_LBUTTONDOWN:
            self->dragging_sel = true;
            GetCursorPos(&self->sel_start);
            self->sel_current = self->sel_start;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEMOVE:
            if (self->dragging_sel) {
                GetCursorPos(&self->sel_current);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (self->dragging_sel) {
                self->dragging_sel = false;
                ReleaseCapture();
                GetCursorPos(&self->sel_current);
                const RectI chosen = RectI{
                    self->sel_start.x, self->sel_start.y,
                    self->sel_current.x, self->sel_current.y
                }.normalized();
                self->DestroySelect();
                if (chosen.width() >= 16 && chosen.height() >= 16) {
                    RecordOptions opts = self->options;
                    opts.region = chosen;
                    self->BeginRegionInternal(opts);
                } else {
                    self->active = false;
                }
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            BrushGuard bg(CreateSolidBrush(RGB(15, 23, 42)));
            FillRect(hdc, &rc, bg.get());

            if (self->dragging_sel) {
                const RectI sel = RectI{
                    self->sel_start.x, self->sel_start.y,
                    self->sel_current.x, self->sel_current.y
                }.normalized();
                RECT local{
                    sel.left - self->virtual_bounds.left,
                    sel.top - self->virtual_bounds.top,
                    sel.right - self->virtual_bounds.left,
                    sel.bottom - self->virtual_bounds.top
                };
                BrushGuard hole(CreateSolidBrush(RGB(255, 255, 255)));
                PenGuard border(CreatePen(PS_SOLID, 2, RGB(239, 68, 68)));
                HGDIOBJ ob = SelectObject(hdc, hole.get());
                HGDIOBJ op = SelectObject(hdc, border.get());
                Rectangle(hdc, local.left, local.top, local.right, local.bottom);
                SelectObject(hdc, ob);
                SelectObject(hdc, op);

                self->EnsureFonts();
                wchar_t label[64]{};
                swprintf_s(label, L"%d × %d", sel.width(), sel.height());
                SetBkMode(hdc, OPAQUE);
                SetBkColor(hdc, RGB(24, 24, 27));
                SetTextColor(hdc, RGB(250, 250, 250));
                HGDIOBJ of = SelectObject(hdc, self->ui_font.get());
                TextOutW(hdc, local.left, std::max(0L, local.top - 22L), label, static_cast<int>(wcslen(label)));
                SelectObject(hdc, of);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static LRESULT CALLBACK PillProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        Impl* self = FromHwnd(hwnd);
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            if (wp == kCountdownTimerId) {
                if (!self->counting_down) {
                    KillTimer(hwnd, kCountdownTimerId);
                    return 0;
                }
                --self->countdown_remaining;
                if (self->countdown_remaining > 0) {
                    self->ShowOrUpdateCountdown();
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    KillTimer(hwnd, kCountdownTimerId);
                    self->StartActualRecording();
                }
                return 0;
            }
            if (wp == kTimerId) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEMOVE: {
            const POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            PillHit hit = self->HitTestPill(pt);
            if (hit != self->pill_hover) {
                self->pill_hover = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (self->pill_hover != PillHit::None) {
                self->pill_hover = PillHit::None;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            const POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            const PillHit hit = self->HitTestPill(pt);
            if (hit == PillHit::Drag) {
                ReleaseCapture();
                SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                return 0;
            }
            self->HandlePillClick(hit);
            return 0;
        }
        case WM_PAINT:
            self->PaintPill(hwnd);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static LRESULT CALLBACK ExportProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        Impl* self = FromHwnd(hwnd);
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEMOVE: {
            const POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            ExportHit hit = self->HitTestExport(pt);
            if (hit != self->export_hover) {
                self->export_hover = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (self->export_hover != ExportHit::None) {
                self->export_hover = ExportHit::None;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            const POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            const ExportHit hit = self->HitTestExport(pt);
            if (hit == ExportHit::Drag) {
                ReleaseCapture();
                SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                return 0;
            }
            self->HandleExportClick(hit);
            return 0;
        }
        case WM_PAINT:
            self->PaintExport(hwnd);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void CreateBorders(const RectI& r) {
        DestroyBorders();
        EnsureClassRegistered(kBorderClassName, BorderProc, nullptr, LoadCursorW(nullptr, IDC_ARROW));
        const int32_t t = kBorderThickness;
        // Strictly 2px OUTSIDE the recording rect so interior is click-through & unpolluted.
        const std::array<RECT, 4> edges{{
            {r.left - t, r.top - t, r.right + t, r.top},        // Top
            {r.left - t, r.bottom, r.right + t, r.bottom + t},  // Bottom
            {r.left - t, r.top, r.left, r.bottom},              // Left
            {r.right, r.top, r.right + t, r.bottom}             // Right
        }};
        const DWORD ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT;
        for (size_t i = 0; i < 4; ++i) {
            const RECT& e = edges[i];
            HWND h = CreateWindowExW(
                ex_style, kBorderClassName, L"", WS_POPUP,
                e.left, e.top, e.right - e.left, e.bottom - e.top,
                owner_hwnd, nullptr, GetModuleHandleW(nullptr), this);
            if (h) {
                SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
                ShowWindow(h, SW_SHOWNOACTIVATE);
            }
            border_hwnds[i] = h;
        }
    }

    void SetBorderColor(COLORREF c) {
        border_color = c;
        for (HWND h : border_hwnds) {
            if (h) InvalidateRect(h, nullptr, FALSE);
        }
    }

    void DestroyBorders() {
        for (HWND& h : border_hwnds) {
            if (h) {
                DestroyWindow(h);
                h = nullptr;
            }
        }
    }

    void DestroySelect() {
        if (select_hwnd) {
            DestroyWindow(select_hwnd);
            select_hwnd = nullptr;
        }
        selecting = false;
        dragging_sel = false;
    }

    void DestroyPill() {
        if (pill_hwnd) {
            KillTimer(pill_hwnd, kCountdownTimerId);
            KillTimer(pill_hwnd, kTimerId);
            DestroyWindow(pill_hwnd);
            pill_hwnd = nullptr;
        }
    }

    void DestroyCountdown() {
        if (countdown_hwnd) {
            DestroyWindow(countdown_hwnd);
            countdown_hwnd = nullptr;
        }
    }

    static LRESULT CALLBACK CountdownProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_ERASEBKGND) return 1;
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void ShowOrUpdateCountdown() {
        if (!counting_down || countdown_remaining <= 0) {
            DestroyCountdown();
            return;
        }

        EnsureClassRegistered(kCountdownClassName, CountdownProc, nullptr, LoadCursorW(nullptr, IDC_ARROW));

        const int min_dim = std::min(options.region.width(), options.region.height());
        const int min_badge = ScalePx(44, ui_scale);
        const int max_badge = std::max(min_badge, min_dim - ScalePx(12, ui_scale));
        const int badge_sz = std::clamp(ScalePx(96, ui_scale), min_badge, max_badge);
        const int x = options.region.left + (options.region.width() - badge_sz) / 2;
        const int y = options.region.top + (options.region.height() - badge_sz) / 2;

        if (!countdown_hwnd) {
            const DWORD ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT;
            countdown_hwnd = CreateWindowExW(
                ex_style, kCountdownClassName, L"", WS_POPUP,
                x, y, badge_sz, badge_sz,
                owner_hwnd, nullptr, GetModuleHandleW(nullptr), this);
            if (!countdown_hwnd) return;
        }

        const std::wstring text = std::to_wstring(countdown_remaining);
        std::vector<uint8_t> pixels(static_cast<size_t>(badge_sz) * static_cast<size_t>(badge_sz) * 4u, 0);
        bool d2d_ok = false;

        ComPtr<ID2D1Factory> d2d_factory;
        ComPtr<IDWriteFactory> dwrite_factory;
        ComPtr<IWICImagingFactory> wic_factory;
        ComPtr<IWICBitmap> wic_bmp;
        if (SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory.GetAddressOf())) &&
            SUCCEEDED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwrite_factory.GetAddressOf()))) &&
            SUCCEEDED(CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(wic_factory.GetAddressOf()))) &&
            SUCCEEDED(wic_factory->CreateBitmap(
                static_cast<UINT>(badge_sz), static_cast<UINT>(badge_sz),
                GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad,
                wic_bmp.GetAddressOf()))) {
            const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            ComPtr<ID2D1RenderTarget> rt;
            if (SUCCEEDED(d2d_factory->CreateWicBitmapRenderTarget(wic_bmp.Get(), props, rt.GetAddressOf()))) {
                rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                rt->BeginDraw();
                rt->Clear(D2D1::ColorF(0, 0, 0, 0));

                const float fsz = static_cast<float>(badge_sz);
                const float c = fsz * 0.5f;
                const float ring_w = std::max(2.5f, fsz * 0.055f);
                const float r = c - ring_w * 0.5f - 1.5f;

                ComPtr<ID2D1SolidColorBrush> bg_br;
                ComPtr<ID2D1SolidColorBrush> ring_br;
                ComPtr<ID2D1SolidColorBrush> txt_br;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.78f), bg_br.GetAddressOf())) &&
                    SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.62f, 0.04f, 0.96f), ring_br.GetAddressOf())) &&
                    SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), txt_br.GetAddressOf()))) {
                    const D2D1_ELLIPSE ell = D2D1::Ellipse(D2D1::Point2F(c, c), r, r);
                    rt->FillEllipse(ell, bg_br.Get());
                    rt->DrawEllipse(ell, ring_br.Get(), ring_w);

                    ComPtr<IDWriteTextFormat> fmt;
                    if (SUCCEEDED(dwrite_factory->CreateTextFormat(
                            L"Microsoft YaHei UI", nullptr,
                            DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                            fsz * 0.52f, L"zh-CN", fmt.GetAddressOf()))) {
                        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        rt->DrawTextW(
                            text.c_str(), static_cast<UINT32>(text.size()),
                            fmt.Get(), D2D1::RectF(0.0f, 0.0f, fsz, fsz), txt_br.Get());
                    }
                }

                if (SUCCEEDED(rt->EndDraw())) {
                    WICRect wr{0, 0, badge_sz, badge_sz};
                    d2d_ok = SUCCEEDED(wic_bmp->CopyPixels(
                        &wr, static_cast<UINT>(badge_sz * 4),
                        static_cast<UINT>(pixels.size()), pixels.data()));
                }
            }
        }

        WindowDcGuard screen_dc(nullptr, GetDC(nullptr));
        DcGuard mem_dc(CreateCompatibleDC(screen_dc.get()));
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = badge_sz;
        bmi.bmiHeader.biHeight = -badge_sz;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        BitmapGuard dib(CreateDIBSection(screen_dc.get(), &bmi, DIB_RGB_COLORS, &bits, nullptr, 0));
        if (!screen_dc || !mem_dc || !dib || !bits) return;

        if (d2d_ok) {
            std::memcpy(bits, pixels.data(), pixels.size());
        } else {
            // Simple GDI fallback so countdown number is always visible even without WIC/D2D.
            HGDIOBJ obmp = SelectObject(mem_dc.get(), dib.get());
            BrushGuard bg(CreateSolidBrush(RGB(24, 24, 27)));
            PenGuard pen(CreatePen(PS_SOLID, std::max(2, badge_sz / 18), RGB(245, 158, 11)));
            HGDIOBJ obr = SelectObject(mem_dc.get(), bg.get());
            HGDIOBJ op = SelectObject(mem_dc.get(), pen.get());
            Ellipse(mem_dc.get(), 2, 2, badge_sz - 2, badge_sz - 2);
            SelectObject(mem_dc.get(), obr);
            SelectObject(mem_dc.get(), op);
            FontGuard font(CreateFontW(
                -badge_sz / 2, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI"));
            HGDIOBJ of = SelectObject(mem_dc.get(), font.get());
            SetBkMode(mem_dc.get(), TRANSPARENT);
            SetTextColor(mem_dc.get(), RGB(255, 255, 255));
            RECT tr{0, 0, badge_sz, badge_sz};
            DrawTextW(mem_dc.get(), text.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
            SelectObject(mem_dc.get(), of);
            SelectObject(mem_dc.get(), obmp);
            // Force opaque alpha on non-zero fallback pixels.
            auto* px = static_cast<uint8_t*>(bits);
            const size_t total = static_cast<size_t>(badge_sz) * static_cast<size_t>(badge_sz);
            for (size_t i = 0; i < total; ++i) {
                if (px[i * 4 + 0] || px[i * 4 + 1] || px[i * 4 + 2]) {
                    px[i * 4 + 3] = 225;
                }
            }
        }

        HGDIOBJ old_obj = SelectObject(mem_dc.get(), dib.get());
        POINT pt_dst{x, y};
        SIZE sz{badge_sz, badge_sz};
        POINT pt_src{0, 0};
        BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(countdown_hwnd, screen_dc.get(), &pt_dst, &sz, mem_dc.get(), &pt_src, 0, &bf, ULW_ALPHA);
        SelectObject(mem_dc.get(), old_obj);
        ShowWindow(countdown_hwnd, SW_SHOWNOACTIVATE);
    }

    void CancelCountdown() {
        counting_down = false;
        countdown_remaining = 0;
        DestroyCountdown();
        DestroyPill();
        DestroyBorders();
        active = false;
    }

    void DestroyExport() {
        if (export_hwnd) {
            DestroyWindow(export_hwnd);
            export_hwnd = nullptr;
        }
    }

    void LayoutPillButtons() {
        pill_buttons.clear();
        const float s = ui_scale;
        int x = ScalePx(76, s);
        const int h = ScalePx(kPillHeight, s);
        const int pad_y = ScalePx(6, s);
        auto add = [&](int w, PillHit id) {
            const int sw = ScalePx(w, s);
            pill_buttons.push_back(HitBtn{{x, pad_y, x + sw, h - pad_y}, static_cast<int>(id)});
            x += sw + ScalePx(6, s);
        };
        add(34, PillHit::PauseResume);
        add(34, PillHit::Stop);
        add(30, PillHit::Cancel);
        add(46, PillHit::Fps);
        add(44, PillHit::Format);
        add(56, PillHit::Cursor);
    }

    PillHit HitTestPill(POINT pt) const {
        for (const auto& b : pill_buttons) {
            if (PtInRect(&b.rc, pt)) {
                return static_cast<PillHit>(b.id);
            }
        }
        return PillHit::Drag;
    }

    void PaintPill(HWND hwnd) {
        EnsureFonts();
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        DcGuard mem_dc(CreateCompatibleDC(hdc));
        BitmapGuard bmp(CreateCompatibleBitmap(hdc, rc.right, rc.bottom));
        HGDIOBJ old_bmp = SelectObject(mem_dc.get(), bmp.get());

        // Dark sleek surface.
        const float s = ui_scale;
        DrawRoundRectFill(mem_dc.get(), rc, ScalePx(12, s), RGB(24, 24, 27), RGB(63, 63, 70));

        const RecorderState st = recorder.State();
        const bool paused = (st == RecorderState::Paused);

        // Recording dot indicator.
        const COLORREF dot_col = (counting_down || paused) ? RGB(245, 158, 11) : RGB(239, 68, 68);
        BrushGuard dot_br(CreateSolidBrush(dot_col));
        PenGuard null_pen(CreatePen(PS_NULL, 0, 0));
        HGDIOBJ ob = SelectObject(mem_dc.get(), dot_br.get());
        HGDIOBJ op = SelectObject(mem_dc.get(), null_pen.get());
        Ellipse(mem_dc.get(), ScalePx(12, s), ScalePx(15, s), ScalePx(22, s), ScalePx(25, s));
        SelectObject(mem_dc.get(), ob);
        SelectObject(mem_dc.get(), op);

        // Timer readout.
        const std::wstring timer_str = counting_down
            ? (std::to_wstring(std::max(1, countdown_remaining)) + L"秒")
            : FormatElapsed(recorder.ElapsedMs());
        SetBkMode(mem_dc.get(), TRANSPARENT);
        SetTextColor(mem_dc.get(), RGB(244, 244, 245));
        HGDIOBJ of = SelectObject(mem_dc.get(), mono_font.get());
        RECT timer_rc{ScalePx(26, s), 0, ScalePx(74, s), rc.bottom};
        DrawTextW(mem_dc.get(), timer_str.c_str(), -1, &timer_rc, DT_SINGLELINE | DT_VCENTER | DT_LEFT);

        SelectObject(mem_dc.get(), ui_font.get());
        for (const auto& b : pill_buttons) {
            const auto id = static_cast<PillHit>(b.id);
            const bool hovered = (id == pill_hover);
            COLORREF fill = hovered ? RGB(63, 63, 70) : RGB(39, 39, 42);
            COLORREF txt = RGB(228, 228, 231);
            std::wstring label;

            switch (id) {
            case PillHit::PauseResume:
                label = paused ? L">" : L"||";
                if (paused) fill = hovered ? RGB(217, 119, 6) : RGB(180, 83, 9);
                break;
            case PillHit::Stop:
                label = L"\x25A0";
                fill = hovered ? RGB(220, 38, 38) : RGB(185, 28, 28);
                txt = RGB(255, 255, 255);
                break;
            case PillHit::Cancel:
                label = L"\x00D7";
                break;
            case PillHit::Fps:
                label = std::to_wstring(options.fps) + L"帧";
                break;
            case PillHit::Format:
                label = (options.format == RecordFormat::Mp4) ? L"MP4" : L"GIF";
                break;
            case PillHit::Cursor:
                label = options.capture_cursor ? L"光标开" : L"光标关";
                if (options.capture_cursor) txt = RGB(129, 140, 248);
                break;
            default:
                break;
            }

            DrawRoundRectFill(mem_dc.get(), b.rc, ScalePx(7, s), fill);
            SetTextColor(mem_dc.get(), txt);
            RECT tr = b.rc;
            DrawTextW(mem_dc.get(), label.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        }

        SelectObject(mem_dc.get(), of);
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem_dc.get(), 0, 0, SRCCOPY);
        SelectObject(mem_dc.get(), old_bmp);
        EndPaint(hwnd, &ps);
    }

    void HandlePillClick(PillHit hit) {
        if (counting_down) {
            switch (hit) {
            case PillHit::Stop:
            case PillHit::Cancel:
                CancelCountdown();
                break;
            case PillHit::Fps:
                options.fps = NextFps(options.fps);
                if (pill_hwnd) InvalidateRect(pill_hwnd, nullptr, FALSE);
                break;
            case PillHit::Format:
                options.format = (options.format == RecordFormat::Gif) ? RecordFormat::Mp4 : RecordFormat::Gif;
                if (pill_hwnd) InvalidateRect(pill_hwnd, nullptr, FALSE);
                break;
            case PillHit::Cursor:
                options.capture_cursor = !options.capture_cursor;
                if (pill_hwnd) InvalidateRect(pill_hwnd, nullptr, FALSE);
                break;
            default:
                break;
            }
            return;
        }

        switch (hit) {
        case PillHit::PauseResume:
            if (recorder.State() == RecorderState::Paused) {
                recorder.Resume();
                SetBorderColor(RGB(239, 68, 68));
            } else {
                recorder.Pause();
                SetBorderColor(RGB(245, 158, 11));
            }
            if (pill_hwnd) InvalidateRect(pill_hwnd, nullptr, FALSE);
            break;
        case PillHit::Stop:
            FinishRecording(false);
            break;
        case PillHit::Cancel:
            FinishRecording(true);
            break;
        case PillHit::Fps:
            options.fps = NextFps(options.fps);
            if (pill_hwnd) InvalidateRect(pill_hwnd, nullptr, FALSE);
            break;
        case PillHit::Format:
            options.format = (options.format == RecordFormat::Gif) ? RecordFormat::Mp4 : RecordFormat::Gif;
            if (pill_hwnd) InvalidateRect(pill_hwnd, nullptr, FALSE);
            break;
        case PillHit::Cursor:
            options.capture_cursor = !options.capture_cursor;
            if (pill_hwnd) InvalidateRect(pill_hwnd, nullptr, FALSE);
            break;
        default:
            break;
        }
    }

    void LayoutExportButtons() {
        export_buttons.clear();
        const float s = ui_scale;
        int x = ScalePx(10, s);
        const int top = ScalePx(28, s);
        const int bottom = ScalePx(kExportHeight - 8, s);
        auto add = [&](int w, ExportHit id) {
            const int sw = ScalePx(w, s);
            export_buttons.push_back(HitBtn{{x, top, x + sw, bottom}, static_cast<int>(id)});
            x += sw + ScalePx(8, s);
        };
        add(86, ExportHit::SaveAs);
        add(108, ExportHit::CopyFile);
        add(76, ExportHit::Pin);
        add(72, ExportHit::Dismiss);
    }

    ExportHit HitTestExport(POINT pt) const {
        for (const auto& b : export_buttons) {
            if (PtInRect(&b.rc, pt)) {
                return static_cast<ExportHit>(b.id);
            }
        }
        return ExportHit::Drag;
    }

    void PaintExport(HWND hwnd) {
        EnsureFonts();
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        DcGuard mem_dc(CreateCompatibleDC(hdc));
        BitmapGuard bmp(CreateCompatibleBitmap(hdc, rc.right, rc.bottom));
        HGDIOBJ old_bmp = SelectObject(mem_dc.get(), bmp.get());

        const float s = ui_scale;
        DrawRoundRectFill(mem_dc.get(), rc, ScalePx(12, s), RGB(24, 24, 27), RGB(63, 63, 70));

        SetBkMode(mem_dc.get(), TRANSPARENT);
        HGDIOBJ of = SelectObject(mem_dc.get(), ui_font.get());
        SetTextColor(mem_dc.get(), RGB(228, 228, 231));
        const std::wstring header = export_status_msg.empty()
            ? ((last_format == RecordFormat::Mp4 ? L"MP4" : L"GIF") + std::wstring(L" 已录制  ") + FormatFileSize(last_output_path))
            : export_status_msg;
        RECT hdr_rc{ScalePx(12, s), ScalePx(5, s), rc.right - ScalePx(12, s), ScalePx(24, s)};
        DrawTextW(mem_dc.get(), header.c_str(), -1, &hdr_rc, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);

        for (const auto& b : export_buttons) {
            const auto id = static_cast<ExportHit>(b.id);
            const bool hovered = (id == export_hover);
            COLORREF fill = hovered ? RGB(63, 63, 70) : RGB(39, 39, 42);
            COLORREF txt = RGB(244, 244, 245);
            std::wstring label;

            switch (id) {
            case ExportHit::SaveAs:
                label = L"另存为";
                break;
            case ExportHit::CopyFile:
                label = L"复制文件";
                fill = hovered ? RGB(79, 70, 229) : RGB(67, 56, 202);
                break;
            case ExportHit::Pin:
                label = L"贴图";
                break;
            case ExportHit::Dismiss:
                label = L"关闭";
                txt = RGB(161, 161, 170);
                break;
            default:
                break;
            }
            DrawRoundRectFill(mem_dc.get(), b.rc, ScalePx(7, s), fill);
            SetTextColor(mem_dc.get(), txt);
            RECT tr = b.rc;
            DrawTextW(mem_dc.get(), label.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        }

        SelectObject(mem_dc.get(), of);
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem_dc.get(), 0, 0, SRCCOPY);
        SelectObject(mem_dc.get(), old_bmp);
        EndPaint(hwnd, &ps);
    }

    void HandleExportClick(ExportHit hit) {
        switch (hit) {
        case ExportHit::SaveAs: {
            wchar_t file_buf[MAX_PATH]{};
            const std::filesystem::path src(last_output_path);
            wcscpy_s(file_buf, src.filename().c_str());

            OPENFILENAMEW ofn{};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = export_hwnd;
            ofn.lpstrFilter = (last_format == RecordFormat::Mp4)
                ? L"MP4 视频 (*.mp4)\0*.mp4\0所有文件 (*.*)\0*.*\0"
                : L"GIF 动图 (*.gif)\0*.gif\0所有文件 (*.*)\0*.*\0";
            ofn.lpstrFile = file_buf;
            ofn.nMaxFile = MAX_PATH;
            ofn.lpstrDefExt = (last_format == RecordFormat::Mp4) ? L"mp4" : L"gif";
            ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
            if (GetSaveFileNameW(&ofn)) {
                std::error_code ec;
                std::filesystem::copy_file(last_output_path, file_buf, std::filesystem::copy_options::overwrite_existing, ec);
                if (!ec) {
                    last_output_path = file_buf;
                    export_status_msg = L"已另存为副本";
                } else {
                    export_status_msg = L"保存失败";
                }
                if (export_hwnd) InvalidateRect(export_hwnd, nullptr, FALSE);
            }
            break;
        }
        case ExportHit::CopyFile:
            // CF_HDROP clipboard copy for instant paste into Obsidian / WeChat.
            if (Clipboard::WriteFiles(export_hwnd, {last_output_path})) {
                export_status_msg = L"已复制文件，可直接粘贴";
            } else {
                export_status_msg = L"复制失败";
            }
            if (export_hwnd) InvalidateRect(export_hwnd, nullptr, FALSE);
            break;
        case ExportHit::Pin:
            if (callback && !last_output_path.empty()) {
                callback(last_output_path, last_format);
            }
            DestroyExport();
            active = false;
            break;
        case ExportHit::Dismiss:
            DestroyExport();
            active = false;
            break;
        default:
            break;
        }
    }

    void ShowExportBar(const RectI& region) {
        DestroyExport();
        EnsureClassRegistered(kExportClassName, ExportProc, nullptr, LoadCursorW(nullptr, IDC_ARROW));
        const MonitorInfo mon = MonitorManager::MonitorFromRect(region);
        ui_scale = std::clamp(mon.scale(), 1.0f, 3.0f);
        LayoutExportButtons();
        export_status_msg.clear();

        const int ew = ScalePx(kExportWidth, ui_scale);
        const int eh = ScalePx(kExportHeight, ui_scale);
        int x = region.left + (region.width() - ew) / 2;
        int y = region.bottom + ScalePx(12, ui_scale);
        if (y + eh > mon.work_area.bottom) {
            y = region.top - eh - ScalePx(12, ui_scale);
        }
        x = std::clamp<int>(x, mon.work_area.left + 8, mon.work_area.right - ew - 8);
        y = std::clamp<int>(y, mon.work_area.top + 8, mon.work_area.bottom - eh - 8);

        export_hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kExportClassName, L"", WS_POPUP,
            x, y, ew, eh,
            owner_hwnd, nullptr, GetModuleHandleW(nullptr), this);
        if (export_hwnd) {
            ApplyRoundedWindow(export_hwnd);
            ShowWindow(export_hwnd, SW_SHOW);
        }
    }

    void StartActualRecording() {
        counting_down = false;
        countdown_remaining = 0;
        DestroyCountdown();

        // Ensure DWM removes the countdown badge completely before grabbing frame 0.
        DwmFlush();
        Sleep(30);

        std::wstring err;
        if (!recorder.Start(options, &err)) {
            Logger::Error("RegionRecorder failed to start: " + PathUtil::WideToUtf8(err));
            DestroyPill();
            DestroyBorders();
            active = false;
            return;
        }

        SetBorderColor(RGB(239, 68, 68));
        if (pill_hwnd) {
            SetTimer(pill_hwnd, kTimerId, 100, nullptr);
            InvalidateRect(pill_hwnd, nullptr, FALSE);
        }
        active = true;
    }

    bool BeginRegionInternal(const RecordOptions& opts) {
        options = opts;
        options.region = opts.region.normalized();
        if (options.region.width() < 16 || options.region.height() < 16) {
            active = false;
            return false;
        }

        const MonitorInfo mon = MonitorManager::MonitorFromRect(options.region);
        ui_scale = std::clamp(mon.scale(), 1.0f, 3.0f);

        counting_down = true;
        countdown_remaining = kCountdownSeconds;
        border_color = RGB(245, 158, 11); // Amber prepare border during countdown.
        CreateBorders(options.region);

        EnsureClassRegistered(kPillClassName, PillProc, nullptr, LoadCursorW(nullptr, IDC_ARROW));
        LayoutPillButtons();
        const int pw = ScalePx(kPillWidth, ui_scale);
        const int ph = ScalePx(kPillHeight, ui_scale);
        int px = options.region.left + (options.region.width() - pw) / 2;
        int py = options.region.bottom + ScalePx(10, ui_scale);
        if (py + ph > mon.work_area.bottom) {
            py = options.region.top - ph - ScalePx(10, ui_scale);
        }
        px = std::clamp<int>(px, mon.work_area.left + 8, mon.work_area.right - pw - 8);
        py = std::clamp<int>(py, mon.work_area.top + 8, mon.work_area.bottom - ph - 8);

        pill_hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kPillClassName, L"", WS_POPUP,
            px, py, pw, ph,
            owner_hwnd, nullptr, GetModuleHandleW(nullptr), this);
        if (pill_hwnd) {
            ApplyRoundedWindow(pill_hwnd);
            ShowWindow(pill_hwnd, SW_SHOWNOACTIVATE);
            SetTimer(pill_hwnd, kCountdownTimerId, 1000, nullptr);
        } else {
            DestroyBorders();
            counting_down = false;
            active = false;
            return false;
        }

        ShowOrUpdateCountdown();
        active = true;
        return true;
    }

    void FinishRecording(bool cancelled) {
        DestroyPill();
        DestroyBorders();

        std::wstring saved_path;
        std::wstring err;
        const bool ok = recorder.Stop(saved_path, &err);

        if (cancelled) {
            if (ok && !saved_path.empty()) {
                std::error_code ec;
                std::filesystem::remove(saved_path, ec);
            }
            active = false;
            return;
        }

        if (ok && !saved_path.empty()) {
            last_output_path = saved_path;
            last_format = options.format;
            ShowExportBar(options.region);
            active = (export_hwnd != nullptr);
        } else {
            Logger::Error("RegionRecorder failed to stop: " + PathUtil::WideToUtf8(err));
            active = false;
        }
    }
};

RecorderOverlayController::RecorderOverlayController() : impl_(std::make_unique<Impl>()) {}

RecorderOverlayController::~RecorderOverlayController() {
    Cancel();
}

void RecorderOverlayController::SetFinishedCallback(RecordFinishedCallback cb) {
    impl_->callback = std::move(cb);
}

bool RecorderOverlayController::StartInteractive(HWND owner_hwnd, const RecordOptions& defaults) {
    Cancel();
    impl_->owner_hwnd = owner_hwnd;
    impl_->options = defaults;
    impl_->virtual_bounds = MonitorManager::GetVirtualScreenBounds();

    EnsureClassRegistered(kSelectClassName, Impl::SelectProc, nullptr, LoadCursorW(nullptr, IDC_CROSS));
    impl_->select_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
        kSelectClassName, L"", WS_POPUP,
        impl_->virtual_bounds.left,
        impl_->virtual_bounds.top,
        impl_->virtual_bounds.width(),
        impl_->virtual_bounds.height(),
        owner_hwnd, nullptr, GetModuleHandleW(nullptr), impl_.get());
    if (!impl_->select_hwnd) {
        return false;
    }

    SetLayeredWindowAttributes(impl_->select_hwnd, RGB(255, 255, 255), 110, LWA_ALPHA | LWA_COLORKEY);
    ShowWindow(impl_->select_hwnd, SW_SHOW);
    SetForegroundWindow(impl_->select_hwnd);
    impl_->selecting = true;
    impl_->active = true;
    return true;
}

bool RecorderOverlayController::StartRegion(HWND owner_hwnd, const RecordOptions& options) {
    Cancel();
    impl_->owner_hwnd = owner_hwnd;
    return impl_->BeginRegionInternal(options);
}

void RecorderOverlayController::Stop() {
    if (impl_->selecting) {
        impl_->DestroySelect();
        impl_->active = false;
        return;
    }
    if (impl_->counting_down) {
        impl_->CancelCountdown();
        return;
    }
    if (impl_->recorder.State() != RecorderState::Idle) {
        impl_->FinishRecording(false);
        return;
    }
    impl_->DestroyExport();
    impl_->active = false;
}

void RecorderOverlayController::Cancel() {
    impl_->counting_down = false;
    impl_->countdown_remaining = 0;
    impl_->DestroyCountdown();
    impl_->DestroySelect();
    impl_->DestroyPill();
    impl_->DestroyBorders();
    impl_->DestroyExport();
    if (impl_->recorder.State() != RecorderState::Idle) {
        std::wstring saved;
        if (impl_->recorder.Stop(saved, nullptr) && !saved.empty()) {
            std::error_code ec;
            std::filesystem::remove(saved, ec);
        }
    }
    impl_->active = false;
}

bool RecorderOverlayController::IsActive() const {
    return impl_->active;
}

} // namespace snappin
