#include "snappin/scroll_api.h"

#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "snappin/common.h"

namespace snappin {

namespace {

constexpr wchar_t kScrollBorderClass[] = L"SnapPinScrollBorderWnd";
constexpr wchar_t kScrollHudClass[] = L"SnapPinScrollHudWnd";

constexpr int32_t kBorderThickness = 2;
constexpr int kHudWidth = 224;
constexpr int kHudHeight = 360;
constexpr UINT_PTR kCaptureTimerId = 2001;
constexpr UINT_PTR kAutoScrollTimerId = 2002;

inline int ScalePx(int v, float s) noexcept {
    return static_cast<int>(v * s + 0.5f);
}

enum class HudHit {
    None = 0,
    AutoToggle,
    Finish,
    Cancel,
    Drag
};

struct HudButton {
    RECT rc{};
    HudHit id = HudHit::None;
};

std::atomic<uint64_t> g_last_wheel_tick_ms{0};
HHOOK g_wheel_hook = nullptr;
std::atomic<int32_t> g_hook_refcount{0};

LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && wp == WM_MOUSEWHEEL) {
        g_last_wheel_tick_ms.store(GetTickCount64(), std::memory_order_release);
    }
    return CallNextHookEx(g_wheel_hook, nCode, wp, lp);
}

void AcquireWheelHook() {
    if (g_hook_refcount.fetch_add(1) == 0) {
        g_wheel_hook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, GetModuleHandleW(nullptr), 0);
    }
}

void ReleaseWheelHook() {
    if (g_hook_refcount.fetch_sub(1) == 1 && g_wheel_hook) {
        UnhookWindowsHookEx(g_wheel_hook);
        g_wheel_hook = nullptr;
    }
}

void ApplyRoundedWindow(HWND hwnd) {
    const DWORD pref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &pref, sizeof(pref));
}

void DrawRoundRect(HDC hdc, const RECT& r, int radius, COLORREF fill, COLORREF border = CLR_INVALID) {
    BrushGuard br(CreateSolidBrush(fill));
    PenGuard pen(border == CLR_INVALID ? CreatePen(PS_NULL, 0, 0) : CreatePen(PS_SOLID, 1, border));
    HGDIOBJ ob = SelectObject(hdc, br.get());
    HGDIOBJ op = SelectObject(hdc, pen.get());
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
}

bool EnsureScrollClass(const wchar_t* name, WNDPROC proc) {
    WNDCLASSEXW existing{};
    if (GetClassInfoExW(GetModuleHandleW(nullptr), name, &existing)) {
        return true;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = name;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    return RegisterClassExW(&wc) != 0;
}

bool CaptureRegionGdi(const RectI& region, BgraImage& out_img) {
    const int32_t w = region.width();
    const int32_t h = region.height();
    if (w <= 0 || h <= 0) return false;

    WindowDcGuard screen_dc(nullptr, GetDC(nullptr));
    DcGuard mem_dc(CreateCompatibleDC(screen_dc.get()));
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    BitmapGuard dib(CreateDIBSection(screen_dc.get(), &bmi, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (!screen_dc || !mem_dc || !dib || !bits) return false;

    HGDIOBJ old_obj = SelectObject(mem_dc.get(), dib.get());
    BitBlt(mem_dc.get(), 0, 0, w, h, screen_dc.get(), region.left, region.top, SRCCOPY | CAPTUREBLT);
    SelectObject(mem_dc.get(), old_obj);

    out_img.Allocate(w, h);
    const size_t bytes = static_cast<size_t>(w) * 4 * static_cast<size_t>(h);
    std::memcpy(out_img.pixels.data(), bits, bytes);
    for (int32_t y = 0; y < h; ++y) {
        uint8_t* row = out_img.RowPtr(y);
        for (int32_t x = 0; x < w; ++x) {
            row[x * 4 + 3] = 255;
        }
    }
    return true;
}

void SendGentleWheelDown(const RectI& region) {
    POINT orig{};
    GetCursorPos(&orig);
    const int32_t cx = region.left + region.width() / 2;
    const int32_t cy = region.top + region.height() / 2;

    if (!region.contains(orig.x, orig.y)) {
        SetCursorPos(cx, cy);
    }

    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = MOUSEEVENTF_WHEEL;
    input.mi.mouseData = static_cast<DWORD>(-WHEEL_DELTA * 2);
    SendInput(1, &input, sizeof(input));
}

} // namespace

struct ScrollCaptureController::Impl {
    ScrollCompleteCallback callback;
    HWND owner_hwnd = nullptr;
    RectI region{};
    ScrollStitchOptions options{};
    ScrollStitcher stitcher;

    std::array<HWND, 4> border_hwnds{};
    HWND hud_hwnd = nullptr;

    BgraImage preview_thumb;
    std::vector<HudButton> buttons;
    HudHit hover = HudHit::None;

    bool active = false;
    bool auto_scroll = false;
    int32_t stagnant_ticks = 0;
    uint64_t last_seen_wheel_ms = 0;
    bool hook_held = false;

    FontGuard ui_font;
    FontGuard small_font;
    float ui_scale = 1.0f;
    float font_scale = -1.0f;

    void EnsureFonts() {
        if (ui_font && small_font && std::abs(font_scale - ui_scale) < 0.01f) return;
        font_scale = ui_scale;
        ui_font.reset(CreateFontW(
            -ScalePx(13, ui_scale), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI"));
        small_font.reset(CreateFontW(
            -ScalePx(12, ui_scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI"));
    }

    static Impl* FromHwnd(HWND hwnd) noexcept {
        return reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    static LRESULT CALLBACK BorderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            BrushGuard br(CreateSolidBrush(RGB(14, 165, 233)));
            FillRect(hdc, &rc, br.get());
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static LRESULT CALLBACK HudProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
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
            if (wp == kCaptureTimerId) {
                self->CaptureTick();
            } else if (wp == kAutoScrollTimerId && self->auto_scroll) {
                SendGentleWheelDown(self->region);
            }
            return 0;
        case WM_MOUSEMOVE: {
            const POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            const HudHit hit = self->HitTest(pt);
            if (hit != self->hover) {
                self->hover = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (self->hover != HudHit::None) {
                self->hover = HudHit::None;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            const POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            const HudHit hit = self->HitTest(pt);
            if (hit == HudHit::Drag) {
                ReleaseCapture();
                SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                return 0;
            }
            self->HandleClick(hit);
            return 0;
        }
        case WM_PAINT:
            self->PaintHud(hwnd);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void CreateBorders() {
        DestroyBorders();
        EnsureScrollClass(kScrollBorderClass, BorderProc);
        const int32_t t = kBorderThickness;
        const std::array<RECT, 4> edges{{
            {region.left - t, region.top - t, region.right + t, region.top},
            {region.left - t, region.bottom, region.right + t, region.bottom + t},
            {region.left - t, region.top, region.left, region.bottom},
            {region.right, region.top, region.right + t, region.bottom}
        }};
        const DWORD ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT;
        for (size_t i = 0; i < 4; ++i) {
            const RECT& e = edges[i];
            HWND h = CreateWindowExW(
                ex_style, kScrollBorderClass, L"", WS_POPUP,
                e.left, e.top, e.right - e.left, e.bottom - e.top,
                owner_hwnd, nullptr, GetModuleHandleW(nullptr), this);
            if (h) {
                SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
                ShowWindow(h, SW_SHOWNOACTIVATE);
            }
            border_hwnds[i] = h;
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

    void LayoutButtons() {
        buttons.clear();
        const float s = ui_scale;
        const int hw = ScalePx(kHudWidth, s);
        const int hh = ScalePx(kHudHeight, s);
        const int m = ScalePx(12, s);
        buttons.push_back(HudButton{{m, hh - ScalePx(82, s), hw - m, hh - ScalePx(50, s)}, HudHit::AutoToggle});
        buttons.push_back(HudButton{{m, hh - ScalePx(42, s), hw / 2 - ScalePx(4, s), hh - m}, HudHit::Finish});
        buttons.push_back(HudButton{{hw / 2 + ScalePx(4, s), hh - ScalePx(42, s), hw - m, hh - m}, HudHit::Cancel});
    }

    HudHit HitTest(POINT pt) const {
        for (const auto& b : buttons) {
            if (PtInRect(&b.rc, pt)) return b.id;
        }
        return HudHit::Drag;
    }

    void CaptureTick() {
        const uint64_t wheel_ts = g_last_wheel_tick_ms.load(std::memory_order_acquire);
        const bool wheel_recent = (wheel_ts != last_seen_wheel_ms);
        last_seen_wheel_ms = wheel_ts;

        BgraImage frame;
        if (!CaptureRegionGdi(region, frame)) return;

        const ScrollFrameResult res = stitcher.AddFrame(frame);
        if (res.accepted) {
            stagnant_ticks = 0;
            stitcher.GetPreviewThumbnail(ScalePx(kHudWidth - 24, ui_scale), ScalePx(210, ui_scale), preview_thumb);
            if (hud_hwnd) InvalidateRect(hud_hwnd, nullptr, FALSE);
        } else if (auto_scroll && !wheel_recent) {
            ++stagnant_ticks;
            if (stagnant_ticks >= 12) {
                // Reached end of scrollable container; pause auto-scroll cleanly.
                auto_scroll = false;
                if (hud_hwnd) {
                    KillTimer(hud_hwnd, kAutoScrollTimerId);
                    InvalidateRect(hud_hwnd, nullptr, FALSE);
                }
            }
        }
    }

    void HandleClick(HudHit hit) {
        switch (hit) {
        case HudHit::AutoToggle:
            auto_scroll = !auto_scroll;
            stagnant_ticks = 0;
            if (hud_hwnd) {
                if (auto_scroll) {
                    SetTimer(hud_hwnd, kAutoScrollTimerId, 280, nullptr);
                } else {
                    KillTimer(hud_hwnd, kAutoScrollTimerId);
                }
                InvalidateRect(hud_hwnd, nullptr, FALSE);
            }
            break;
        case HudHit::Finish:
            FinishInternal(false);
            break;
        case HudHit::Cancel:
            FinishInternal(true);
            break;
        default:
            break;
        }
    }

    void PaintHud(HWND hwnd) {
        EnsureFonts();
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        DcGuard mem_dc(CreateCompatibleDC(hdc));
        BitmapGuard bmp(CreateCompatibleBitmap(hdc, rc.right, rc.bottom));
        HGDIOBJ old_bmp = SelectObject(mem_dc.get(), bmp.get());

        const float s = ui_scale;
        DrawRoundRect(mem_dc.get(), rc, ScalePx(12, s), RGB(24, 24, 27), RGB(63, 63, 70));

        SetBkMode(mem_dc.get(), TRANSPARENT);
        HGDIOBJ of = SelectObject(mem_dc.get(), ui_font.get());
        SetTextColor(mem_dc.get(), RGB(244, 244, 245));
        RECT title_rc{ScalePx(12, s), ScalePx(8, s), rc.right - ScalePx(12, s), ScalePx(28, s)};
        DrawTextW(mem_dc.get(), L"滚动长截图", -1, &title_rc, DT_SINGLELINE | DT_VCENTER | DT_LEFT);

        SelectObject(mem_dc.get(), small_font.get());
        SetTextColor(mem_dc.get(), RGB(161, 161, 170));
        wchar_t stats[96]{};
        swprintf_s(
            stats,
            L"%d × %d 像素  (%zu 帧)",
            stitcher.TotalWidth(),
            stitcher.TotalHeight(),
            stitcher.FrameCount());
        RECT stats_rc{ScalePx(12, s), ScalePx(28, s), rc.right - ScalePx(12, s), ScalePx(46, s)};
        DrawTextW(mem_dc.get(), stats, -1, &stats_rc, DT_SINGLELINE | DT_VCENTER | DT_LEFT);

        // Live preview thumbnail viewport.
        RECT pv_rc{ScalePx(12, s), ScalePx(52, s), rc.right - ScalePx(12, s), ScalePx(266, s)};
        DrawRoundRect(mem_dc.get(), pv_rc, ScalePx(6, s), RGB(15, 23, 42), RGB(51, 65, 85));
        if (!preview_thumb.empty()) {
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = preview_thumb.width;
            bmi.bmiHeader.biHeight = -preview_thumb.height;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            const int px = pv_rc.left + ((pv_rc.right - pv_rc.left) - preview_thumb.width) / 2;
            const int py = pv_rc.top + ((pv_rc.bottom - pv_rc.top) - preview_thumb.height) / 2;
            SetStretchBltMode(mem_dc.get(), HALFTONE);
            StretchDIBits(
                mem_dc.get(),
                px, py, preview_thumb.width, preview_thumb.height,
                0, 0, preview_thumb.width, preview_thumb.height,
                preview_thumb.pixels.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
        }

        SelectObject(mem_dc.get(), ui_font.get());
        for (const auto& b : buttons) {
            const bool hovered = (b.id == hover);
            COLORREF fill = hovered ? RGB(63, 63, 70) : RGB(39, 39, 42);
            COLORREF txt = RGB(244, 244, 245);
            std::wstring label;

            switch (b.id) {
            case HudHit::AutoToggle:
                label = auto_scroll ? L"停止自动滚动" : L"自动滚动";
                if (auto_scroll) fill = hovered ? RGB(2, 132, 199) : RGB(14, 165, 233);
                break;
            case HudHit::Finish:
                label = L"完成";
                fill = hovered ? RGB(22, 163, 74) : RGB(21, 128, 61);
                break;
            case HudHit::Cancel:
                label = L"取消";
                break;
            default:
                break;
            }
            DrawRoundRect(mem_dc.get(), b.rc, ScalePx(7, s), fill);
            SetTextColor(mem_dc.get(), txt);
            RECT tr = b.rc;
            DrawTextW(mem_dc.get(), label.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        }

        SelectObject(mem_dc.get(), of);
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, mem_dc.get(), 0, 0, SRCCOPY);
        SelectObject(mem_dc.get(), old_bmp);
        EndPaint(hwnd, &ps);
    }

    void TearDownWindows() {
        auto_scroll = false;
        if (hud_hwnd) {
            KillTimer(hud_hwnd, kCaptureTimerId);
            KillTimer(hud_hwnd, kAutoScrollTimerId);
            DestroyWindow(hud_hwnd);
            hud_hwnd = nullptr;
        }
        DestroyBorders();
        if (hook_held) {
            ReleaseWheelHook();
            hook_held = false;
        }
    }

    void FinishInternal(bool cancelled) {
        if (!active) return;
        TearDownWindows();
        active = false;

        BgraImage final_img;
        if (!cancelled) {
            stitcher.GetStitchedImage(final_img);
        }
        if (callback) {
            callback(final_img, cancelled);
        }
    }
};

ScrollCaptureController::ScrollCaptureController() : impl_(std::make_unique<Impl>()) {}

ScrollCaptureController::~ScrollCaptureController() {
    if (impl_ && impl_->active) {
        impl_->TearDownWindows();
        impl_->active = false;
    }
}

void ScrollCaptureController::SetCallback(ScrollCompleteCallback cb) {
    impl_->callback = std::move(cb);
}

bool ScrollCaptureController::Start(HWND owner_hwnd, const RectI& region, const ScrollStitchOptions& options) {
    if (impl_->active) {
        Cancel();
    }

    const RectI r = region.normalized();
    if (r.width() < 32 || r.height() < 64) {
        return false;
    }

    impl_->owner_hwnd = owner_hwnd;
    impl_->region = r;
    impl_->options = options;
    impl_->stitcher.Reset(options);
    impl_->preview_thumb.ClearAll();
    impl_->stagnant_ticks = 0;
    impl_->auto_scroll = false;
    impl_->last_seen_wheel_ms = g_last_wheel_tick_ms.load(std::memory_order_acquire);

    const MonitorInfo mon = MonitorManager::MonitorFromRect(r);
    impl_->ui_scale = std::clamp(mon.scale(), 1.0f, 3.0f);
    const int hw = ScalePx(kHudWidth, impl_->ui_scale);
    const int hh = ScalePx(kHudHeight, impl_->ui_scale);

    // Grab initial baseline frame before showing overlay.
    BgraImage initial;
    if (CaptureRegionGdi(r, initial)) {
        impl_->stitcher.AddFrame(initial);
        impl_->stitcher.GetPreviewThumbnail(hw - ScalePx(24, impl_->ui_scale), ScalePx(210, impl_->ui_scale), impl_->preview_thumb);
    }

    AcquireWheelHook();
    impl_->hook_held = true;
    impl_->CreateBorders();

    EnsureScrollClass(kScrollHudClass, Impl::HudProc);
    impl_->LayoutButtons();

    int hx = r.right + ScalePx(12, impl_->ui_scale);
    if (hx + hw > mon.work_area.right) {
        hx = r.left - hw - ScalePx(12, impl_->ui_scale);
    }
    hx = std::clamp<int>(hx, mon.work_area.left + 8, mon.work_area.right - hw - 8);
    int hy = std::clamp<int>(r.top, mon.work_area.top + 8, mon.work_area.bottom - hh - 8);

    impl_->hud_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kScrollHudClass, L"", WS_POPUP,
        hx, hy, hw, hh,
        owner_hwnd, nullptr, GetModuleHandleW(nullptr), impl_.get());
    if (!impl_->hud_hwnd) {
        impl_->TearDownWindows();
        return false;
    }

    ApplyRoundedWindow(impl_->hud_hwnd);
    ShowWindow(impl_->hud_hwnd, SW_SHOWNOACTIVATE);
    SetTimer(impl_->hud_hwnd, kCaptureTimerId, 120, nullptr);
    impl_->active = true;
    return true;
}

void ScrollCaptureController::StopAndFinish() {
    impl_->FinishInternal(false);
}

void ScrollCaptureController::Cancel() {
    if (!impl_->active) {
        impl_->TearDownWindows();
        return;
    }
    impl_->FinishInternal(true);
}

bool ScrollCaptureController::IsActive() const {
    return impl_->active;
}

} // namespace snappin
