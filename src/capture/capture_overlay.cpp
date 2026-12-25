#include "snappin/annotation_api.h"
#include "snappin/capture_api.h"
#include "snappin/common.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace snappin {

namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kOverlayClassName[] = L"SnapPinCaptureOverlay";
constexpr wchar_t kDelayHudClassName[] = L"SnapPinDelayHud";
constexpr UINT_PTR kTimerDelay = 101;
constexpr UINT_PTR kTimerToast = 102;
constexpr UINT_PTR kEditSubclassId = 201;

constexpr int32_t kHandleHitRadius = 7;
constexpr int32_t kMinSelectionSize = 4;

enum class Phase {
    Idle = 0,
    Delaying,
    Selecting,
    DraggingSelection,
    FreeformDrawing,
    Editing
};

enum class DragMode {
    None = 0,
    NewSelection,
    MoveSelection,
    ResizeTL,
    ResizeT,
    ResizeTR,
    ResizeR,
    ResizeBR,
    ResizeB,
    ResizeBL,
    ResizeL,
    CornerRadius,
    AnnotateDraw,
    MoveAnnotation,
    EraseAnnotation
};

enum class TbButtonId {
    Select = 0,
    Rect,
    Ellipse,
    Arrow,
    Line,
    Pen,
    Highlighter,
    Number,
    Text,
    Mosaic,
    Blur,
    Eraser,
    RoundedCorner,
    Beautify,
    Undo,
    Redo,
    Ocr,
    ScrollCapture,
    Record,
    Pin,
    Save,
    QuickSave,
    Cancel,
    Copy
};

struct TbButtonDef {
    TbButtonId id;
    const wchar_t* label;
    bool separator_before;
};

constexpr TbButtonDef kToolbarDefs[] = {
    {TbButtonId::Select,        L"选择 (V)",              false},
    {TbButtonId::Rect,          L"矩形",                  false},
    {TbButtonId::Ellipse,       L"椭圆",                  false},
    {TbButtonId::Arrow,         L"箭头",                  false},
    {TbButtonId::Line,          L"直线",                  false},
    {TbButtonId::Pen,           L"画笔",                  false},
    {TbButtonId::Highlighter,   L"荧光笔",                false},
    {TbButtonId::Number,        L"序号",                  false},
    {TbButtonId::Text,          L"文字",                  false},
    {TbButtonId::Mosaic,        L"马赛克",                  false},
    {TbButtonId::Blur,          L"模糊",                    false},
    {TbButtonId::Eraser,        L"橡皮擦",                  false},
    {TbButtonId::RoundedCorner, L"圆角 (R)",                true},
    {TbButtonId::Beautify,      L"底图美化 (Shift+Q)",      false},
    {TbButtonId::Undo,          L"撤销 (Ctrl+Z)",           false},
    {TbButtonId::Redo,          L"重做 (Ctrl+Y)",         false},
    {TbButtonId::Ocr,           L"OCR 识别 (Shift+C)",    true},
    {TbButtonId::ScrollCapture, L"长截图",                false},
    {TbButtonId::Record,        L"录屏 (GIF/MP4)",        false},
    {TbButtonId::Pin,           L"贴图 (Ctrl+T)",         false},
    {TbButtonId::Save,          L"另存为 (Ctrl+S)",       false},
    {TbButtonId::QuickSave,     L"快速保存 (Ctrl+Shift+S)", false},
    {TbButtonId::Cancel,        L"取消 (Esc)",            false},
    {TbButtonId::Copy,          L"复制并完成 (Enter)",    false},
};

struct TbButtonLayout {
    TbButtonId id = TbButtonId::Select;
    const wchar_t* label = L"";
    D2D1_RECT_F rect{};
};

constexpr ColorRgba kPaletteColors[] = {
    {239, 68, 68, 255},   // Red
    {245, 158, 11, 255},  // Amber
    {34, 197, 94, 255},   // Green
    {59, 130, 246, 255},  // Blue
    {168, 85, 247, 255},  // Purple
    {255, 255, 255, 255}, // White
    {17, 24, 39, 255},    // Charcoal
};

constexpr float kStrokeSizes[] = {2.0f, 4.0f, 7.0f};
constexpr int32_t kEffectStrengths[] = {6, 10, 16};
constexpr float kFontSizes[] = {16.0f, 22.0f, 30.0f};
constexpr float kCornerPresets[] = {8.0f, 16.0f, 24.0f, 36.0f, 48.0f};

D2D1_COLOR_F ToD2DColor(ColorRgba c, float alpha_mul = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>(c.r) / 255.0f,
        static_cast<float>(c.g) / 255.0f,
        static_cast<float>(c.b) / 255.0f,
        (static_cast<float>(c.a) / 255.0f) * alpha_mul);
}

D2D1_COLOR_F HexColor(uint32_t rgb, float a = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f,
        a);
}

bool PointInRectF(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

float Dist2(PointF a, PointF b) {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    return dx * dx + dy * dy;
}

RectI ComputePolygonBounds(const std::vector<PointF>& pts) {
    if (pts.empty()) return {};
    float min_x = pts[0].x;
    float min_y = pts[0].y;
    float max_x = pts[0].x;
    float max_y = pts[0].y;
    for (const auto& p : pts) {
        min_x = std::min(min_x, p.x);
        min_y = std::min(min_y, p.y);
        max_x = std::max(max_x, p.x);
        max_y = std::max(max_y, p.y);
    }
    return RectI{
        static_cast<int32_t>(std::floor(min_x)),
        static_cast<int32_t>(std::floor(min_y)),
        static_cast<int32_t>(std::ceil(max_x)) + 1,
        static_cast<int32_t>(std::ceil(max_y)) + 1
    };
}

RectI ClampRectToBounds(const RectI& r, const RectI& bounds) {
    RectI out = r.normalized();
    const int32_t w = std::min(out.width(), bounds.width());
    const int32_t h = std::min(out.height(), bounds.height());
    if (out.left < bounds.left) {
        out.left = bounds.left;
        out.right = out.left + w;
    }
    if (out.top < bounds.top) {
        out.top = bounds.top;
        out.bottom = out.top + h;
    }
    if (out.right > bounds.right) {
        out.right = bounds.right;
        out.left = out.right - w;
    }
    if (out.bottom > bounds.bottom) {
        out.bottom = bounds.bottom;
        out.top = out.bottom - h;
    }
    return out;
}

std::wstring FormatColorHex(ColorRgba c) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"#%02X%02X%02X", c.r, c.g, c.b);
    return buf;
}

std::wstring FormatColorRgb(ColorRgba c) {
    wchar_t buf[48]{};
    swprintf_s(buf, L"RGB(%u, %u, %u)", c.r, c.g, c.b);
    return buf;
}

bool IsToolAnnotation(TbButtonId id) {
    return static_cast<int>(id) >= static_cast<int>(TbButtonId::Select) &&
           static_cast<int>(id) <= static_cast<int>(TbButtonId::Eraser);
}

AnnotationTool ButtonToTool(TbButtonId id) {
    switch (id) {
        case TbButtonId::Select:      return AnnotationTool::Select;
        case TbButtonId::Rect:        return AnnotationTool::Rect;
        case TbButtonId::Ellipse:     return AnnotationTool::Ellipse;
        case TbButtonId::Arrow:       return AnnotationTool::Arrow;
        case TbButtonId::Line:        return AnnotationTool::Line;
        case TbButtonId::Pen:         return AnnotationTool::Pen;
        case TbButtonId::Highlighter: return AnnotationTool::Highlighter;
        case TbButtonId::Number:      return AnnotationTool::Number;
        case TbButtonId::Text:        return AnnotationTool::Text;
        case TbButtonId::Mosaic:      return AnnotationTool::Mosaic;
        case TbButtonId::Blur:        return AnnotationTool::Blur;
        case TbButtonId::Eraser:      return AnnotationTool::Eraser;
        default:                      return AnnotationTool::Select;
    }
}

bool ToolNeedsStyleBar(AnnotationTool tool) {
    return tool != AnnotationTool::Select && tool != AnnotationTool::Eraser;
}

bool ToolIsFilledCapable(AnnotationTool tool) {
    return tool == AnnotationTool::Rect || tool == AnnotationTool::Ellipse;
}

bool CanDirectSelectAnnotation(AnnotationTool tool) {
    return tool != AnnotationTool::Eraser &&
           tool != AnnotationTool::Mosaic &&
           tool != AnnotationTool::Blur;
}

std::wstring EnsureExtFromFormat(const std::wstring& fmt) {
    std::wstring lower = fmt;
    for (auto& ch : lower) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    if (lower == L"jpg" || lower == L"jpeg") return L"jpg";
    if (lower == L"bmp") return L"bmp";
    if (lower == L"webp") return L"webp";
    return L"png";
}

bool EnsureWindowClassesRegistered(WNDPROC overlay_proc, WNDPROC delay_proc) {
    static bool registered = false;
    static bool ok = false;
    if (registered) return ok;
    registered = true;

    const HINSTANCE hinst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = overlay_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    wc.lpszClassName = kOverlayClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    WNDCLASSEXW hc{};
    hc.cbSize = sizeof(hc);
    hc.style = CS_HREDRAW | CS_VREDRAW;
    hc.lpfnWndProc = delay_proc;
    hc.hInstance = hinst;
    hc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    hc.lpszClassName = kDelayHudClassName;
    if (!RegisterClassExW(&hc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    ok = true;
    return true;
}

} // namespace

struct CaptureOverlayController::Impl {
    CaptureCompleteCallback callback;
    CaptureOverlayOptions options;
    HWND owner_hwnd = nullptr;
    HWND overlay_hwnd = nullptr;
    HWND delay_hwnd = nullptr;
    HWND edit_hwnd = nullptr;

    bool active = false;
    bool in_cleanup = false;
    Phase phase = Phase::Idle;
    int32_t delay_remaining = 0;

    // Screen capture data
    RectI virtual_bounds;
    BgraImage snapshot;
    BgraImage selection_base;
    RectI selection; // Virtual screen physical coordinates
    WindowDetector detector;
    WindowCandidate hover_candidate;

    // Modes & beautify
    bool rounded_corner_mode = false;
    float corner_radius = 12.0f;
    bool freeform_mode = false;
    std::vector<PointF> freeform_points; // Virtual screen coordinates
    bool freeform_dragging = false;
    BeautifyOptions beautify;
    bool color_hex_mode = true;
    bool shift_solo_candidate = false;

    // Cursor & drag state
    PointI cursor_screen{0, 0};
    PointI drag_start_screen{0, 0};
    RectI drag_start_selection;
    DragMode drag_mode = DragMode::None;
    PointF move_annot_last_local{0.0f, 0.0f};
    uint64_t active_annot_id = 0;

    // Annotation state
    AnnotationDocument doc;
    AnnotationDocument preview_doc;
    D2DAnnotationRenderer renderer;
    AnnotationTool current_tool = AnnotationTool::Select;
    ColorRgba current_color{239, 68, 68, 255};
    size_t current_size_idx = 1; // Medium
    bool current_filled = false;
    PointF text_anchor_local{0.0f, 0.0f};
    uint64_t editing_text_id = 0; // non-zero when re-editing an existing text annotation
    BrushGuard edit_bg_brush;
    FontGuard edit_font;

    // Floating toolbar & style strip layout (overlay-client physical coords)
    D2D1_RECT_F toolbar_rect{};
    std::vector<TbButtonLayout> tb_buttons;
    int hovered_tb_idx = -1;
    D2D1_RECT_F style_bar_rect{};
    std::vector<D2D1_RECT_F> color_swatches;
    std::vector<D2D1_RECT_F> size_dots;
    D2D1_RECT_F filled_toggle_rect{};
    D2D1_RECT_F radius_bar_rect{};
    D2D1_RECT_F radius_minus_rect{};
    D2D1_RECT_F radius_plus_rect{};
    std::vector<D2D1_RECT_F> radius_preset_rects;
    bool toolbar_above = false;

    // Toast feedback
    std::wstring toast_text;
    bool toast_visible = false;

    // DPI-aware UI scale
    float ui_scale = 1.0f;
    float last_ui_scale = -1.0f;

    // Direct2D / DirectWrite resources
    ComPtr<ID2D1Factory> d2d_factory;
    ComPtr<IDWriteFactory> dwrite_factory;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1Bitmap> snapshot_bmp;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<IDWriteTextFormat> fmt_ui;
    ComPtr<IDWriteTextFormat> fmt_small;
    ComPtr<IDWriteTextFormat> fmt_mono;
    ComPtr<IDWriteTextFormat> fmt_icon_ui;
    ComPtr<IDWriteTextFormat> fmt_icon_small;

    ~Impl() {
        CleanupInternal();
    }

    void ReleaseD2DResources() {
        brush.Reset();
        snapshot_bmp.Reset();
        rt.Reset();
        fmt_ui.Reset();
        fmt_small.Reset();
        fmt_mono.Reset();
        fmt_icon_ui.Reset();
        fmt_icon_small.Reset();
        last_ui_scale = -1.0f;
        dwrite_factory.Reset();
        d2d_factory.Reset();
    }

    float ComputeUiScale() const {
        MonitorInfo mon;
        if (!selection.empty()) {
            mon = MonitorManager::MonitorFromRect(selection);
        } else {
            mon = MonitorManager::MonitorFromPoint(cursor_screen.x, cursor_screen.y);
        }
        return std::clamp(mon.scale(), 1.0f, 3.0f);
    }

    void EnsureUiTextFormats(float s) {
        if (!dwrite_factory) return;
        if (!fmt_icon_ui) {
            dwrite_factory->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                13.5f, L"zh-CN", &fmt_icon_ui);
        }
        if (!fmt_icon_small) {
            dwrite_factory->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                11.0f, L"zh-CN", &fmt_icon_small);
        }
        if (std::fabs(s - last_ui_scale) > 0.01f || !fmt_ui || !fmt_small || !fmt_mono) {
            last_ui_scale = s;
            fmt_ui.Reset();
            fmt_small.Reset();
            fmt_mono.Reset();
            dwrite_factory->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                14.0f * s, L"zh-CN", &fmt_ui);
            dwrite_factory->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.0f * s, L"zh-CN", &fmt_small);
            dwrite_factory->CreateTextFormat(
                L"Consolas", nullptr,
                DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                12.5f * s, L"en-US", &fmt_mono);
        }
    }

    float MeasureTextWidth(IDWriteTextFormat* fmt, const std::wstring& text, float max_w = 1200.0f) const {
        if (!dwrite_factory || !fmt || text.empty()) return 0.0f;
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(dwrite_factory->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), fmt, max_w, 200.0f, &layout))) {
            return static_cast<float>(text.size()) * 12.0f * ui_scale;
        }
        DWRITE_TEXT_METRICS m{};
        if (FAILED(layout->GetMetrics(&m))) {
            return static_cast<float>(text.size()) * 12.0f * ui_scale;
        }
        return m.widthIncludingTrailingWhitespace;
    }

    static void ForceForegroundWindow(HWND hwnd) {
        if (!hwnd || !IsWindow(hwnd)) return;
        HWND fg = GetForegroundWindow();
        if (fg == hwnd) return;
        const DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        const DWORD cur_tid = GetCurrentThreadId();
        bool attached = false;
        if (fg_tid != 0 && fg_tid != cur_tid) {
            attached = AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE;
        }
        BringWindowToTop(hwnd);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
        if (attached) {
            AttachThreadInput(cur_tid, fg_tid, FALSE);
        }
    }

    void DestroyTextEdit(bool commit) {
        if (!edit_hwnd) return;
        HWND h = edit_hwnd;
        const uint64_t reedit_id = editing_text_id;
        edit_hwnd = nullptr;
        editing_text_id = 0;

        if (commit && IsWindow(h)) {
            const int len = GetWindowTextLengthW(h);
            std::wstring text;
            if (len > 0) {
                text.resize(static_cast<size_t>(len) + 1, L'\0');
                const int copied = GetWindowTextW(h, text.data(), len + 1);
                text.resize(copied > 0 ? static_cast<size_t>(copied) : 0);
            }
            const size_t first = text.find_first_not_of(L" \t\r\n");
            if (reedit_id != 0) {
                if (first != std::wstring::npos) {
                    if (auto* existing = doc.FindById(reedit_id)) {
                        if (existing->text != text) {
                            AnnotationObject updated = *existing;
                            updated.text = std::move(text);
                            doc.UpdateObject(reedit_id, updated, true);
                        }
                    }
                } else {
                    doc.RemoveObject(reedit_id);
                }
            } else if (first != std::wstring::npos) {
                AnnotationObject obj;
                obj.tool = AnnotationTool::Text;
                obj.color = current_color;
                obj.font_size = kFontSizes[current_size_idx] * ComputeUiScale();
                obj.points.push_back(text_anchor_local);
                obj.text = std::move(text);
                const uint64_t new_id = doc.AddObject(std::move(obj));
                doc.Select(new_id);
            }
        }

        RemoveWindowSubclass(h, EditSubclassProc, kEditSubclassId);
        DestroyWindow(h);
        edit_font.reset();
        edit_bg_brush.reset();
        if (overlay_hwnd && IsWindow(overlay_hwnd)) {
            SetFocus(overlay_hwnd);
            InvalidateRect(overlay_hwnd, nullptr, FALSE);
        }
    }

    void CleanupInternal() {
        if (in_cleanup) return;
        in_cleanup = true;

        DestroyTextEdit(false);

        if (delay_hwnd && IsWindow(delay_hwnd)) {
            KillTimer(delay_hwnd, kTimerDelay);
            HWND h = delay_hwnd;
            delay_hwnd = nullptr;
            DestroyWindow(h);
        }
        if (overlay_hwnd && IsWindow(overlay_hwnd)) {
            KillTimer(overlay_hwnd, kTimerToast);
            ReleaseCapture();
            HWND h = overlay_hwnd;
            overlay_hwnd = nullptr;
            DestroyWindow(h);
        }

        ReleaseD2DResources();
        snapshot.ClearAll();
        selection_base.ClearAll();
        freeform_points.clear();
        doc.Clear();
        preview_doc.Clear();
        tb_buttons.clear();
        color_swatches.clear();
        size_dots.clear();
        toast_visible = false;
        toast_text.clear();
        active = false;
        phase = Phase::Idle;
        drag_mode = DragMode::None;
        in_cleanup = false;
    }

    void FinishWithResult(CaptureResult res) {
        CaptureCompleteCallback cb = callback;
        CleanupInternal();
        if (cb) {
            cb(res);
        }
    }

    void CancelOverlay() {
        if (!active && !overlay_hwnd && !delay_hwnd) return;
        CaptureResult res;
        res.action = CaptureAction::Cancel;
        FinishWithResult(std::move(res));
    }

    void ShowToast(const std::wstring& msg, UINT duration_ms = 1400) {
        toast_text = msg;
        toast_visible = true;
        if (overlay_hwnd && IsWindow(overlay_hwnd)) {
            SetTimer(overlay_hwnd, kTimerToast, duration_ms, nullptr);
            InvalidateRect(overlay_hwnd, nullptr, FALSE);
        }
    }

    void UpdateSelectionBase() {
        selection_base.ClearAll();
        if (selection.empty() || snapshot.empty()) return;
        const RectI local{
            selection.left - virtual_bounds.left,
            selection.top - virtual_bounds.top,
            selection.right - virtual_bounds.left,
            selection.bottom - virtual_bounds.top
        };
        selection_base = snapshot.Crop(local);
    }

    void ClampCornerRadius() {
        if (selection.empty()) {
            corner_radius = std::max(0.0f, corner_radius);
            return;
        }
        const float max_r = static_cast<float>(std::min(selection.width(), selection.height())) * 0.5f;
        corner_radius = std::clamp(corner_radius, 0.0f, max_r);
    }

    ColorRgba SamplePixelAtScreen(int32_t sx, int32_t sy) const {
        if (snapshot.empty()) return ColorRgba::Black();
        const int32_t lx = std::clamp(sx - virtual_bounds.left, 0, snapshot.width - 1);
        const int32_t ly = std::clamp(sy - virtual_bounds.top, 0, snapshot.height - 1);
        const uint8_t* row = snapshot.ConstRowPtr(ly);
        return ColorRgba{
            row[lx * 4 + 2],
            row[lx * 4 + 1],
            row[lx * 4 + 0],
            255
        };
    }

    D2D1_POINT_2F ScreenToClientF(int32_t sx, int32_t sy) const {
        return D2D1::Point2F(
            static_cast<float>(sx - virtual_bounds.left),
            static_cast<float>(sy - virtual_bounds.top));
    }

    D2D1_RECT_F SelectionToClientF() const {
        return D2D1::RectF(
            static_cast<float>(selection.left - virtual_bounds.left),
            static_cast<float>(selection.top - virtual_bounds.top),
            static_cast<float>(selection.right - virtual_bounds.left),
            static_cast<float>(selection.bottom - virtual_bounds.top));
    }

    PointF ScreenToSelectionLocal(int32_t sx, int32_t sy) const {
        return PointF{
            static_cast<float>(sx - selection.left),
            static_cast<float>(sy - selection.top)
        };
    }

    PointF CornerHandlePosClient() const {
        const D2D1_RECT_F r = SelectionToClientF();
        const float inset = std::clamp(std::max(14.0f, corner_radius), 14.0f, std::min(r.right - r.left, r.bottom - r.top) * 0.45f);
        return PointF{r.left + inset, r.top + 14.0f};
    }

    bool EnsureD2DResources() {
        if (!overlay_hwnd || !IsWindow(overlay_hwnd)) return false;

        if (!d2d_factory) {
            if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory.GetAddressOf()))) {
                return false;
            }
        }
        if (!dwrite_factory) {
            if (FAILED(DWriteCreateFactory(
                    DWRITE_FACTORY_TYPE_SHARED,
                    __uuidof(IDWriteFactory),
                    reinterpret_cast<IUnknown**>(dwrite_factory.GetAddressOf())))) {
                return false;
            }
        }
        ui_scale = ComputeUiScale();
        EnsureUiTextFormats(ui_scale);

        if (!rt) {
            const D2D1_SIZE_U sz = D2D1::SizeU(
                static_cast<UINT32>(std::max(1, virtual_bounds.width())),
                static_cast<UINT32>(std::max(1, virtual_bounds.height())));
            D2D1_RENDER_TARGET_PROPERTIES rt_props = D2D1::RenderTargetProperties();
            rt_props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
            rt_props.dpiX = 96.0f;
            rt_props.dpiY = 96.0f;
            const D2D1_HWND_RENDER_TARGET_PROPERTIES hwnd_props = D2D1::HwndRenderTargetProperties(overlay_hwnd, sz);
            if (FAILED(d2d_factory->CreateHwndRenderTarget(rt_props, hwnd_props, &rt))) {
                return false;
            }
            rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        }

        if (!brush) {
            rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
        }

        if (!snapshot_bmp && !snapshot.empty()) {
            const D2D1_SIZE_U sz = D2D1::SizeU(
                static_cast<UINT32>(snapshot.width),
                static_cast<UINT32>(snapshot.height));
            D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            rt->CreateBitmap(
                sz,
                snapshot.pixels.data(),
                static_cast<UINT32>(snapshot.stride),
                props,
                &snapshot_bmp);
        }

        return rt && brush && snapshot_bmp;
    }

    void ComputeToolbarLayout() {
        tb_buttons.clear();
        color_swatches.clear();
        size_dots.clear();
        radius_preset_rects.clear();
        toolbar_rect = {};
        style_bar_rect = {};
        filled_toggle_rect = {};
        radius_bar_rect = {};
        radius_minus_rect = {};
        radius_plus_rect = {};

        if (phase != Phase::Editing || selection.empty()) return;

        const float s = ComputeUiScale();
        ui_scale = s;
        EnsureUiTextFormats(s);

        const float btn_size = 36.0f * s;
        const float btn_gap = 3.0f * s;
        const float sep_w = 11.0f * s;
        const float pad_x = 8.0f * s;
        const float pad_y = 6.0f * s;
        const float row_h = btn_size + pad_y * 2.0f;
        const float gap_to_sel = 10.0f * s;

        auto measure_range = [&](size_t start, size_t end) {
            float w = pad_x * 2.0f;
            for (size_t i = start; i < end; ++i) {
                if (i > start && kToolbarDefs[i].separator_before) w += sep_w;
                w += btn_size;
                if (i + 1 < end) w += btn_gap;
            }
            return w;
        };

        const MonitorInfo mon = MonitorManager::MonitorFromRect(selection);
        const float edge = 8.0f * s;
        const float mon_left = static_cast<float>(mon.work_area.left - virtual_bounds.left) + edge;
        const float mon_top = static_cast<float>(mon.work_area.top - virtual_bounds.top) + edge;
        const float mon_right = static_cast<float>(mon.work_area.right - virtual_bounds.left) - edge;
        const float mon_bottom = static_cast<float>(mon.work_area.bottom - virtual_bounds.top) - edge;
        const float avail_w = std::max(btn_size * 4.0f, mon_right - mon_left);

        const size_t total_btns = std::size(kToolbarDefs);
        const float single_w = measure_range(0, total_btns);
        const bool two_rows = (single_w > avail_w);
        const size_t split_idx = 12; // Split before Beautify into tools row + actions row.

        const float row1_w = two_rows ? measure_range(0, split_idx) : single_w;
        const float row2_w = two_rows ? measure_range(split_idx, total_btns) : 0.0f;
        const float total_w = two_rows ? std::max(row1_w, row2_w) : single_w;
        const float row_gap = two_rows ? (4.0f * s) : 0.0f;
        const float bar_h = two_rows ? (row_h * 2.0f - pad_y + row_gap) : row_h;

        const D2D1_RECT_F sr = SelectionToClientF();
        float x = sr.right - total_w;
        x = std::clamp(x, mon_left, std::max(mon_left, mon_right - total_w));

        const bool show_style = ToolNeedsStyleBar(current_tool);
        const bool show_radius = rounded_corner_mode;
        const bool show_secondary = show_style || show_radius;
        const float style_h = 42.0f * s;
        const float style_gap = 7.0f * s;
        const float extra_h = show_secondary ? (style_h + style_gap) : 0.0f;

        float y = sr.bottom + gap_to_sel;
        toolbar_above = false;
        if (y + bar_h + extra_h > mon_bottom) {
            if (sr.top - gap_to_sel - bar_h - extra_h >= mon_top) {
                y = sr.top - gap_to_sel - bar_h;
                toolbar_above = true;
            } else {
                y = std::max(mon_top, mon_bottom - bar_h - extra_h);
            }
        }

        toolbar_rect = D2D1::RectF(x, y, x + total_w, y + bar_h);

        auto layout_row = [&](size_t start, size_t end, float row_y, float row_w) {
            float cx = x + (total_w - row_w) * 0.5f + pad_x;
            for (size_t i = start; i < end; ++i) {
                if (i > start && kToolbarDefs[i].separator_before) {
                    cx += sep_w;
                }
                TbButtonLayout bl;
                bl.id = kToolbarDefs[i].id;
                bl.label = kToolbarDefs[i].label;
                bl.rect = D2D1::RectF(cx, row_y, cx + btn_size, row_y + btn_size);
                tb_buttons.push_back(bl);
                cx += btn_size + btn_gap;
            }
        };

        if (two_rows) {
            layout_row(0, split_idx, y + pad_y, row1_w);
            layout_row(split_idx, total_btns, y + pad_y + btn_size + pad_y + row_gap, row2_w);
        } else {
            layout_row(0, total_btns, y + pad_y, single_w);
        }

        const float sb_y = std::clamp(
            toolbar_above ? (toolbar_rect.top - style_h - style_gap) : (toolbar_rect.bottom + style_gap),
            mon_top,
            std::max(mon_top, mon_bottom - style_h));
        float next_sb_x = toolbar_rect.left;

        if (show_style) {
            const bool show_fill = ToolIsFilledCapable(current_tool);
            const float swatch_d = 22.0f * s;
            const float swatch_gap = 8.0f * s;
            const float dot_w = 28.0f * s;
            const float dot_step = 30.0f * s;
            const float sw_total = static_cast<float>(std::size(kPaletteColors)) * (swatch_d + swatch_gap);
            const float sb_w = 14.0f * s + sw_total + 14.0f * s + 3.0f * dot_step + (show_fill ? 38.0f * s : 0.0f) + 8.0f * s;
            float sb_x = std::clamp(next_sb_x, mon_left, std::max(mon_left, mon_right - sb_w));
            style_bar_rect = D2D1::RectF(sb_x, sb_y, sb_x + sb_w, sb_y + style_h);

            float sx = sb_x + 12.0f * s;
            const float cy = sb_y + style_h * 0.5f;
            for (size_t i = 0; i < std::size(kPaletteColors); ++i) {
                color_swatches.push_back(D2D1::RectF(sx, cy - swatch_d * 0.5f, sx + swatch_d, cy + swatch_d * 0.5f));
                sx += swatch_d + swatch_gap;
            }
            sx += 12.0f * s;
            for (size_t i = 0; i < std::size(kStrokeSizes); ++i) {
                size_dots.push_back(D2D1::RectF(sx, cy - 14.0f * s, sx + dot_w, cy + 14.0f * s));
                sx += dot_step;
            }
            if (show_fill) {
                sx += 8.0f * s;
                filled_toggle_rect = D2D1::RectF(sx, cy - 13.0f * s, sx + 28.0f * s, cy + 13.0f * s);
            }
            next_sb_x = style_bar_rect.right + 8.0f * s;
        }

        if (show_radius) {
            const float lbl_w = 42.0f * s;
            const float pm_w = 26.0f * s;
            const float preset_w = 34.0f * s;
            const float gap = 4.0f * s;
            const float val_w = 44.0f * s;
            const float rb_w = 10.0f * s + lbl_w + gap + pm_w + gap +
                               static_cast<float>(std::size(kCornerPresets)) * (preset_w + gap) +
                               pm_w + gap + val_w + 8.0f * s;
            float rb_x = next_sb_x;
            float rb_y = sb_y;
            if (rb_x + rb_w > mon_right) {
                rb_x = std::clamp(toolbar_rect.left, mon_left, std::max(mon_left, mon_right - rb_w));
                if (show_style) {
                    rb_y = toolbar_above ? (sb_y - style_h - style_gap) : (sb_y + style_h + style_gap);
                    rb_y = std::clamp(rb_y, mon_top, std::max(mon_top, mon_bottom - style_h));
                }
            }
            radius_bar_rect = D2D1::RectF(rb_x, rb_y, rb_x + rb_w, rb_y + style_h);
            const float btn_h = 26.0f * s;
            const float by = rb_y + (style_h - btn_h) * 0.5f;
            float rx = rb_x + 10.0f * s + lbl_w + gap;
            radius_minus_rect = D2D1::RectF(rx, by, rx + pm_w, by + btn_h);
            rx += pm_w + gap;
            for (size_t i = 0; i < std::size(kCornerPresets); ++i) {
                radius_preset_rects.push_back(D2D1::RectF(rx, by, rx + preset_w, by + btn_h));
                rx += preset_w + gap;
            }
            radius_plus_rect = D2D1::RectF(rx, by, rx + pm_w, by + btn_h);
        }
    }

    int HitTestToolbar(float cx, float cy) const {
        for (size_t i = 0; i < tb_buttons.size(); ++i) {
            if (PointInRectF(tb_buttons[i].rect, cx, cy)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool HandleRadiusBarClick(float cx, float cy) {
        if (!rounded_corner_mode || !PointInRectF(radius_bar_rect, cx, cy)) {
            return false;
        }
        const float s = ui_scale > 0.5f ? ui_scale : 1.0f;
        const float step = 4.0f * s;
        if (PointInRectF(radius_minus_rect, cx, cy)) {
            corner_radius = std::max(0.0f, corner_radius - step);
            ClampCornerRadius();
            beautify.corner_radius = corner_radius;
            InvalidateRect(overlay_hwnd, nullptr, FALSE);
            return true;
        }
        if (PointInRectF(radius_plus_rect, cx, cy)) {
            corner_radius += step;
            ClampCornerRadius();
            beautify.corner_radius = corner_radius;
            InvalidateRect(overlay_hwnd, nullptr, FALSE);
            return true;
        }
        for (size_t i = 0; i < radius_preset_rects.size(); ++i) {
            if (PointInRectF(radius_preset_rects[i], cx, cy)) {
                corner_radius = kCornerPresets[i] * s;
                ClampCornerRadius();
                beautify.corner_radius = corner_radius;
                InvalidateRect(overlay_hwnd, nullptr, FALSE);
                return true;
            }
        }
        return true;
    }

    bool HandleStyleBarClick(float cx, float cy) {
        if (!ToolNeedsStyleBar(current_tool) || !PointInRectF(style_bar_rect, cx, cy)) {
            return false;
        }
        for (size_t i = 0; i < color_swatches.size(); ++i) {
            if (PointInRectF(color_swatches[i], cx, cy)) {
                current_color = kPaletteColors[i];
                if (auto* sel = doc.FindById(doc.SelectedId())) {
                    AnnotationObject updated = *sel;
                    updated.color = current_color;
                    doc.UpdateObject(updated.id, updated, true);
                }
                InvalidateRect(overlay_hwnd, nullptr, FALSE);
                return true;
            }
        }
        for (size_t i = 0; i < size_dots.size(); ++i) {
            if (PointInRectF(size_dots[i], cx, cy)) {
                current_size_idx = i;
                if (auto* sel = doc.FindById(doc.SelectedId())) {
                    AnnotationObject updated = *sel;
                    const float s = ComputeUiScale();
                    updated.stroke_width = kStrokeSizes[i] * s;
                    updated.effect_strength = kEffectStrengths[i];
                    updated.font_size = kFontSizes[i] * s;
                    doc.UpdateObject(updated.id, updated, true);
                }
                InvalidateRect(overlay_hwnd, nullptr, FALSE);
                return true;
            }
        }
        if (ToolIsFilledCapable(current_tool) && PointInRectF(filled_toggle_rect, cx, cy)) {
            current_filled = !current_filled;
            InvalidateRect(overlay_hwnd, nullptr, FALSE);
            return true;
        }
        return true;
    }

    DragMode HitTestSelectionHandle(int32_t sx, int32_t sy) const {
        if (phase != Phase::Editing || selection.empty()) return DragMode::None;

        const float s = ui_scale > 0.5f ? ui_scale : 1.0f;
        if (rounded_corner_mode) {
            const PointF ch = CornerHandlePosClient();
            const D2D1_POINT_2F cp = ScreenToClientF(sx, sy);
            if (std::hypot(cp.x - ch.x, cp.y - ch.y) <= 13.0f * s) {
                return DragMode::CornerRadius;
            }
        }

        const int32_t l = selection.left;
        const int32_t t = selection.top;
        const int32_t r = selection.right;
        const int32_t b = selection.bottom;
        const int32_t mx = (l + r) / 2;
        const int32_t my = (t + b) / 2;
        const int32_t hit_r = std::max<int32_t>(kHandleHitRadius, static_cast<int32_t>(std::lround(11.0f * s)));

        auto near_pt = [&](int32_t px, int32_t py) {
            return std::abs(sx - px) <= hit_r && std::abs(sy - py) <= hit_r;
        };

        if (near_pt(l, t)) return DragMode::ResizeTL;
        if (near_pt(r, t)) return DragMode::ResizeTR;
        if (near_pt(r, b)) return DragMode::ResizeBR;
        if (near_pt(l, b)) return DragMode::ResizeBL;
        if (near_pt(mx, t)) return DragMode::ResizeT;
        if (near_pt(mx, b)) return DragMode::ResizeB;
        if (near_pt(l, my)) return DragMode::ResizeL;
        if (near_pt(r, my)) return DragMode::ResizeR;

        return DragMode::None;
    }

    LPCWSTR CursorForDragMode(DragMode m) const {
        switch (m) {
            case DragMode::ResizeTL:
            case DragMode::ResizeBR:
                return IDC_SIZENWSE;
            case DragMode::ResizeTR:
            case DragMode::ResizeBL:
                return IDC_SIZENESW;
            case DragMode::ResizeT:
            case DragMode::ResizeB:
                return IDC_SIZENS;
            case DragMode::ResizeL:
            case DragMode::ResizeR:
                return IDC_SIZEWE;
            case DragMode::CornerRadius:
                return IDC_HAND;
            case DragMode::MoveSelection:
            case DragMode::MoveAnnotation:
                return IDC_SIZEALL;
            default:
                return IDC_CROSS;
        }
    }

    void ToggleBeautify() {
        beautify.enabled = !beautify.enabled;
        if (beautify.enabled) {
            if (beautify.padding <= 0 && !beautify.shadow_enabled) {
                beautify.padding = 24;
                beautify.shadow_enabled = true;
                beautify.shadow_blur = 16.0f;
                beautify.shadow_offset_y = 8.0f;
                beautify.use_gradient = true;
            }
            ShowToast(rounded_corner_mode
                ? L"底图美化已开启（已叠加圆角效果，Shift+Q 关闭）"
                : L"底图美化已开启（可另点“圆角”开关调整内图圆角）");
        } else {
            ShowToast(L"底图美化已关闭");
        }
        ComputeToolbarLayout();
        InvalidateRect(overlay_hwnd, nullptr, FALSE);
    }

    void ToggleRoundedCornerMode() {
        rounded_corner_mode = !rounded_corner_mode;
        if (rounded_corner_mode && corner_radius < 1.0f) {
            const float s = ComputeUiScale();
            const float base_r = options.corner_radius > 0.5f ? options.corner_radius : 12.0f;
            corner_radius = std::max(12.0f * s, base_r * s);
        }
        ClampCornerRadius();
        beautify.corner_radius = corner_radius;
        ShowToast(rounded_corner_mode ? L"圆角裁剪已开启（拖动左上橙点或点击下方档位调节）" : L"圆角裁剪已关闭");
        ComputeToolbarLayout();
        InvalidateRect(overlay_hwnd, nullptr, FALSE);
    }

    bool BuildFinalImage(BgraImage& out_final, bool& out_has_alpha) {
        out_final.ClearAll();
        out_has_alpha = false;
        DestroyTextEdit(true);

        if (selection.empty()) return false;
        if (selection_base.empty()) {
            UpdateSelectionBase();
        }
        if (selection_base.empty()) return false;

        std::vector<PointF> local_poly;
        const std::vector<PointF>* poly_ptr = nullptr;
        if (freeform_mode && freeform_points.size() >= 3) {
            local_poly.reserve(freeform_points.size());
            for (const auto& p : freeform_points) {
                local_poly.push_back(PointF{
                    p.x - static_cast<float>(selection.left),
                    p.y - static_cast<float>(selection.top)
                });
            }
            poly_ptr = &local_poly;
        }

        const float apply_radius =
            (!beautify.enabled && rounded_corner_mode && corner_radius > 0.5f && !poly_ptr)
                ? corner_radius
                : 0.0f;

        BgraImage rendered;
        if (!renderer.RenderToImage(selection_base, doc, rendered, poly_ptr, apply_radius)) {
            rendered = selection_base.Clone();
        }

        if (beautify.enabled) {
            BeautifyOptions opt = beautify;
            opt.rounded_corners = rounded_corner_mode;
            opt.corner_radius = rounded_corner_mode ? corner_radius : 0.0f;
            if (!ImageBeautifier::ApplyBeautify(rendered, opt, out_final)) {
                out_final = std::move(rendered);
            }
        } else {
            out_final = std::move(rendered);
        }

        out_has_alpha = out_final.HasTransparency();
        return !out_final.empty();
    }

    void ExecuteToolbarAction(TbButtonId id) {
        if (IsToolAnnotation(id)) {
            DestroyTextEdit(true);
            current_tool = ButtonToTool(id);
            if (current_tool != AnnotationTool::Select) {
                doc.ClearSelection();
            }
            ComputeToolbarLayout();
            InvalidateRect(overlay_hwnd, nullptr, FALSE);
            return;
        }

        switch (id) {
            case TbButtonId::RoundedCorner:
                ToggleRoundedCornerMode();
                break;
            case TbButtonId::Beautify:
                ToggleBeautify();
                break;
            case TbButtonId::Undo:
                DestroyTextEdit(false);
                if (doc.Undo()) {
                    InvalidateRect(overlay_hwnd, nullptr, FALSE);
                }
                break;
            case TbButtonId::Redo:
                DestroyTextEdit(false);
                if (doc.Redo()) {
                    InvalidateRect(overlay_hwnd, nullptr, FALSE);
                }
                break;
            case TbButtonId::Ocr:
                CompleteCaptureAction(CaptureAction::Ocr);
                break;
            case TbButtonId::ScrollCapture:
                CompleteCaptureAction(CaptureAction::ScrollCapture);
                break;
            case TbButtonId::Record:
                CompleteCaptureAction(CaptureAction::Record);
                break;
            case TbButtonId::Pin:
                CompleteCaptureAction(CaptureAction::Pin);
                break;
            case TbButtonId::Save:
                HandleSaveDialog();
                break;
            case TbButtonId::QuickSave:
                HandleQuickSave();
                break;
            case TbButtonId::Cancel:
                CancelOverlay();
                break;
            case TbButtonId::Copy:
                CompleteCaptureAction(CaptureAction::Copy);
                break;
            default:
                break;
        }
    }

    void CompleteCaptureAction(CaptureAction action) {
        CaptureResult res;
        res.action = action;
        res.region = selection;

        if (action != CaptureAction::ScrollCapture && action != CaptureAction::Record) {
            if (!BuildFinalImage(res.image, res.has_alpha)) {
                CancelOverlay();
                return;
            }
            if (action == CaptureAction::Copy) {
                Clipboard::WriteImage(owner_hwnd ? owner_hwnd : overlay_hwnd, res.image, true);
            }
        } else {
            // For ScrollCapture / Record pass current region and clean base image preview.
            DestroyTextEdit(true);
            res.image = selection_base.Clone();
        }

        FinishWithResult(std::move(res));
    }

    void HandleSaveDialog() {
        BgraImage img;
        bool has_alpha = false;
        if (!BuildFinalImage(img, has_alpha)) {
            return;
        }

        const std::wstring default_ext = EnsureExtFromFormat(options.default_format);
        std::wstring save_dir = options.default_save_dir.empty()
            ? ConfigStore::GetDefaultSaveDir()
            : options.default_save_dir;
        PathUtil::EnsureDirectoryExists(save_dir);

        std::wstring default_name = PathUtil::GenerateTimestampFileName(L"SnapPin_", default_ext);
        wchar_t file_buf[MAX_PATH * 2]{};
        wcsncpy_s(file_buf, default_name.c_str(), _TRUNCATE);

        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = overlay_hwnd;
        ofn.lpstrFilter = L"PNG 图片 (*.png)\0*.png\0JPEG 图片 (*.jpg;*.jpeg)\0*.jpg;*.jpeg\0BMP 图片 (*.bmp)\0*.bmp\0WebP 图片 (*.webp)\0*.webp\0\0";
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = static_cast<DWORD>(std::size(file_buf));
        ofn.lpstrInitialDir = save_dir.c_str();
        ofn.lpstrDefExt = default_ext.c_str();
        ofn.nFilterIndex = (default_ext == L"jpg") ? 2 : (default_ext == L"bmp") ? 3 : (default_ext == L"webp") ? 4 : 1;
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

        if (!GetSaveFileNameW(&ofn)) {
            // User canceled dialog; keep overlay active.
            SetFocus(overlay_hwnd);
            return;
        }

        std::wstring path(file_buf);
        std::wstring err;
        if (!WicIo::SaveImage(img, path, WicIo::ImageFormat::Auto, options.jpg_quality, &err)) {
            ShowToast(L"保存失败: " + err, 2500);
            return;
        }

        CaptureResult res;
        res.action = CaptureAction::Save;
        res.region = selection;
        res.image = std::move(img);
        res.has_alpha = has_alpha;
        res.saved_path = std::move(path);
        FinishWithResult(std::move(res));
    }

    void HandleQuickSave() {
        BgraImage img;
        bool has_alpha = false;
        if (!BuildFinalImage(img, has_alpha)) {
            return;
        }

        const std::wstring ext = EnsureExtFromFormat(options.default_format);
        std::wstring dir = options.default_save_dir.empty()
            ? ConfigStore::GetDefaultSaveDir()
            : options.default_save_dir;
        if (!PathUtil::EnsureDirectoryExists(dir)) {
            ShowToast(L"无法创建保存目录", 2000);
            return;
        }

        std::wstring full_path = dir;
        if (!full_path.empty() && full_path.back() != L'\\' && full_path.back() != L'/') {
            full_path.push_back(L'\\');
        }
        full_path += PathUtil::GenerateTimestampFileName(L"SnapPin_", ext);

        std::wstring err;
        if (!WicIo::SaveImage(img, full_path, WicIo::ImageFormat::Auto, options.jpg_quality, &err)) {
            ShowToast(L"快速保存失败: " + err, 2500);
            return;
        }

        CaptureResult res;
        res.action = CaptureAction::QuickSave;
        res.region = selection;
        res.image = std::move(img);
        res.has_alpha = has_alpha;
        res.saved_path = std::move(full_path);
        FinishWithResult(std::move(res));
    }

    void SpawnInlineTextEdit(int32_t sx, int32_t sy, uint64_t reedit_id = 0, const std::wstring& initial_text = L"") {
        DestroyTextEdit(true);
        editing_text_id = reedit_id;
        text_anchor_local = ScreenToSelectionLocal(sx, sy);

        const float s = ComputeUiScale();
        const int32_t cx = sx - virtual_bounds.left;
        const int32_t cy = sy - virtual_bounds.top;
        const int32_t font_px = std::max(12, static_cast<int>(std::lround(kFontSizes[current_size_idx] * s)));
        const int32_t ew = static_cast<int32_t>(std::lround(260.0f * s));
        const int32_t eh = static_cast<int32_t>(std::lround(static_cast<float>(font_px) * 2.2f));

        edit_bg_brush.reset(CreateSolidBrush(RGB(28, 30, 36)));
        edit_hwnd = CreateWindowExW(
            0,
            L"EDIT",
            initial_text.c_str(),
            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
            cx,
            cy,
            ew,
            eh,
            overlay_hwnd,
            nullptr,
            GetModuleHandleW(nullptr),
            nullptr);

        if (!edit_hwnd) {
            editing_text_id = 0;
            return;
        }

        edit_font.reset(CreateFontW(
            -font_px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI"));
        if (edit_font) {
            SendMessageW(edit_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(edit_font.get()), TRUE);
        }
        SetWindowSubclass(edit_hwnd, EditSubclassProc, kEditSubclassId, reinterpret_cast<DWORD_PTR>(this));
        if (!initial_text.empty()) {
            SendMessageW(edit_hwnd, EM_SETSEL, 0, -1);
        }
        SetFocus(edit_hwnd);
    }

    static LRESULT CALLBACK EditSubclassProc(
        HWND hwnd,
        UINT msg,
        WPARAM wparam,
        LPARAM lparam,
        UINT_PTR,
        DWORD_PTR ref_data) {
        auto* self = reinterpret_cast<Impl*>(ref_data);
        if (self && msg == WM_KEYDOWN) {
            if (wparam == VK_ESCAPE) {
                self->DestroyTextEdit(false);
                return 0;
            }
            if (wparam == VK_RETURN && (GetKeyState(VK_SHIFT) & 0x8000) == 0) {
                self->DestroyTextEdit(true);
                return 0;
            }
        }
        if (self && msg == WM_KILLFOCUS) {
            self->DestroyTextEdit(true);
            return 0;
        }
        return DefSubclassProc(hwnd, msg, wparam, lparam);
    }

    void StartOverlayNow() {
        if (!EnsureWindowClassesRegistered(OverlayWndProcStatic, DelayHudWndProcStatic)) {
            CancelOverlay();
            return;
        }

        // Capture full virtual screen snapshot BEFORE creating our overlay window.
        std::wstring err;
        if (!ScreenCapture::CaptureVirtualScreen(snapshot, virtual_bounds, options.include_cursor, &err)) {
            Logger::Error("ScreenCapture::CaptureVirtualScreen failed: " + PathUtil::WideToUtf8(err));
            CancelOverlay();
            return;
        }

        detector.SetUiAutomationEnabled(options.enable_ui_elements);
        detector.RefreshWindows();

        GetCursorPos(reinterpret_cast<POINT*>(&cursor_screen));
        detector.HitTest(cursor_screen.x, cursor_screen.y, hover_candidate);

        phase = freeform_mode ? Phase::FreeformDrawing : Phase::Selecting;
        selection = {};
        selection_base.ClearAll();
        freeform_points.clear();
        doc.Clear();
        preview_doc.Clear();
        current_tool = AnnotationTool::Select;

        overlay_hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kOverlayClassName,
            L"SnapPin 截图",
            WS_POPUP,
            virtual_bounds.left,
            virtual_bounds.top,
            virtual_bounds.width(),
            virtual_bounds.height(),
            owner_hwnd,
            nullptr,
            GetModuleHandleW(nullptr),
            this);

        if (!overlay_hwnd) {
            CancelOverlay();
            return;
        }

        ShowWindow(overlay_hwnd, SW_SHOW);
        SetWindowPos(
            overlay_hwnd,
            HWND_TOPMOST,
            virtual_bounds.left,
            virtual_bounds.top,
            virtual_bounds.width(),
            virtual_bounds.height(),
            SWP_SHOWWINDOW);
        ForceForegroundWindow(overlay_hwnd);
        UpdateWindow(overlay_hwnd);
    }

    void StartDelayHud(int32_t seconds) {
        if (!EnsureWindowClassesRegistered(OverlayWndProcStatic, DelayHudWndProcStatic)) {
            CancelOverlay();
            return;
        }

        delay_remaining = seconds;
        phase = Phase::Delaying;

        const MonitorInfo mon = MonitorManager::PrimaryMonitor();
        const float s = std::clamp(mon.scale(), 1.0f, 3.0f);
        const int32_t hud_w = static_cast<int32_t>(std::lround(196.0f * s));
        const int32_t hud_h = static_cast<int32_t>(std::lround(92.0f * s));
        const int32_t x = mon.work_area.left + (mon.work_area.width() - hud_w) / 2;
        const int32_t y = mon.work_area.top + static_cast<int32_t>(std::lround(60.0f * s));

        delay_hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
            kDelayHudClassName,
            L"SnapPin 延时截图",
            WS_POPUP,
            x, y, hud_w, hud_h,
            owner_hwnd,
            nullptr,
            GetModuleHandleW(nullptr),
            this);

        if (!delay_hwnd) {
            StartOverlayNow();
            return;
        }

        const int rgn_r = static_cast<int>(std::lround(18.0f * s));
        RegionGuard rgn(CreateRoundRectRgn(0, 0, hud_w + 1, hud_h + 1, rgn_r, rgn_r));
        SetWindowRgn(delay_hwnd, rgn.release(), TRUE);
        SetLayeredWindowAttributes(delay_hwnd, 0, 232, LWA_ALPHA);
        ShowWindow(delay_hwnd, SW_SHOW);
        UpdateWindow(delay_hwnd);
        SetTimer(delay_hwnd, kTimerDelay, 1000, nullptr);
    }

    // ---- Rendering helpers ----

    void DrawDimmedMask() {
        const float fw = static_cast<float>(virtual_bounds.width());
        const float fh = static_cast<float>(virtual_bounds.height());
        brush->SetColor(HexColor(0x000000, 0.48f));

        if (phase == Phase::Selecting) {
            if (!hover_candidate.bounds.empty()) {
                const D2D1_RECT_F hr = D2D1::RectF(
                    static_cast<float>(hover_candidate.bounds.left - virtual_bounds.left),
                    static_cast<float>(hover_candidate.bounds.top - virtual_bounds.top),
                    static_cast<float>(hover_candidate.bounds.right - virtual_bounds.left),
                    static_cast<float>(hover_candidate.bounds.bottom - virtual_bounds.top));
                rt->FillRectangle(D2D1::RectF(0, 0, fw, hr.top), brush.Get());
                rt->FillRectangle(D2D1::RectF(0, hr.bottom, fw, fh), brush.Get());
                rt->FillRectangle(D2D1::RectF(0, hr.top, hr.left, hr.bottom), brush.Get());
                rt->FillRectangle(D2D1::RectF(hr.right, hr.top, fw, hr.bottom), brush.Get());
                brush->SetColor(HexColor(0x3B82F6, 1.0f));
                rt->DrawRectangle(hr, brush.Get(), 2.5f);
                return;
            }
            rt->FillRectangle(D2D1::RectF(0, 0, fw, fh), brush.Get());
            return;
        }

        if (phase == Phase::FreeformDrawing) {
            rt->FillRectangle(D2D1::RectF(0, 0, fw, fh), brush.Get());
            if (freeform_points.size() >= 2) {
                ComPtr<ID2D1PathGeometry> poly;
                if (SUCCEEDED(d2d_factory->CreatePathGeometry(&poly))) {
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(poly->Open(&sink))) {
                        sink->BeginFigure(
                            ScreenToClientF(static_cast<int32_t>(freeform_points[0].x), static_cast<int32_t>(freeform_points[0].y)),
                            D2D1_FIGURE_BEGIN_FILLED);
                        for (size_t i = 1; i < freeform_points.size(); ++i) {
                            sink->AddLine(ScreenToClientF(static_cast<int32_t>(freeform_points[i].x), static_cast<int32_t>(freeform_points[i].y)));
                        }
                        sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        sink->Close();
                    }
                    brush->SetColor(HexColor(0x3B82F6, 1.0f));
                    rt->DrawGeometry(poly.Get(), brush.Get(), 2.5f);
                }
            }
            return;
        }

        if (selection.empty()) {
            rt->FillRectangle(D2D1::RectF(0, 0, fw, fh), brush.Get());
            return;
        }

        const D2D1_RECT_F sr = SelectionToClientF();

        if (freeform_mode && freeform_points.size() >= 3) {
            ComPtr<ID2D1RectangleGeometry> full_geo;
            ComPtr<ID2D1PathGeometry> poly_geo;
            ComPtr<ID2D1PathGeometry> mask_geo;
            if (SUCCEEDED(d2d_factory->CreateRectangleGeometry(D2D1::RectF(0, 0, fw, fh), &full_geo)) &&
                SUCCEEDED(d2d_factory->CreatePathGeometry(&poly_geo)) &&
                SUCCEEDED(d2d_factory->CreatePathGeometry(&mask_geo))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(poly_geo->Open(&sink))) {
                    sink->BeginFigure(
                        D2D1::Point2F(freeform_points[0].x - static_cast<float>(virtual_bounds.left),
                                      freeform_points[0].y - static_cast<float>(virtual_bounds.top)),
                        D2D1_FIGURE_BEGIN_FILLED);
                    for (size_t i = 1; i < freeform_points.size(); ++i) {
                        sink->AddLine(D2D1::Point2F(
                            freeform_points[i].x - static_cast<float>(virtual_bounds.left),
                            freeform_points[i].y - static_cast<float>(virtual_bounds.top)));
                    }
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                }
                ComPtr<ID2D1GeometrySink> msink;
                if (SUCCEEDED(mask_geo->Open(&msink))) {
                    full_geo->CombineWithGeometry(poly_geo.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, msink.Get());
                    msink->Close();
                }
                rt->FillGeometry(mask_geo.Get(), brush.Get());
                brush->SetColor(HexColor(0x3B82F6, 1.0f));
                rt->DrawGeometry(poly_geo.Get(), brush.Get(), 2.0f);
                return;
            }
        }

        if (rounded_corner_mode && corner_radius > 0.5f) {
            ComPtr<ID2D1RectangleGeometry> full_geo;
            ComPtr<ID2D1RoundedRectangleGeometry> rr_geo;
            ComPtr<ID2D1PathGeometry> mask_geo;
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(sr, corner_radius, corner_radius);
            if (SUCCEEDED(d2d_factory->CreateRectangleGeometry(D2D1::RectF(0, 0, fw, fh), &full_geo)) &&
                SUCCEEDED(d2d_factory->CreateRoundedRectangleGeometry(rr, &rr_geo)) &&
                SUCCEEDED(d2d_factory->CreatePathGeometry(&mask_geo))) {
                ComPtr<ID2D1GeometrySink> msink;
                if (SUCCEEDED(mask_geo->Open(&msink))) {
                    full_geo->CombineWithGeometry(rr_geo.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, msink.Get());
                    msink->Close();
                }
                rt->FillGeometry(mask_geo.Get(), brush.Get());
                brush->SetColor(HexColor(0x3B82F6, 1.0f));
                rt->DrawRoundedRectangle(rr, brush.Get(), 2.0f);
                return;
            }
        }

        // Fast 4-strip rectangular mask
        rt->FillRectangle(D2D1::RectF(0, 0, fw, sr.top), brush.Get());
        rt->FillRectangle(D2D1::RectF(0, sr.bottom, fw, fh), brush.Get());
        rt->FillRectangle(D2D1::RectF(0, sr.top, sr.left, sr.bottom), brush.Get());
        rt->FillRectangle(D2D1::RectF(sr.right, sr.top, fw, sr.bottom), brush.Get());
        brush->SetColor(HexColor(0x3B82F6, 1.0f));
        rt->DrawRectangle(sr, brush.Get(), 2.0f);
    }

    void DrawSelectionHandlesAndBadge() {
        if (selection.empty()) return;
        const float s = ui_scale;
        const D2D1_RECT_F sr = SelectionToClientF();

        if (phase == Phase::Editing && !(freeform_mode && freeform_points.size() >= 3)) {
            const float mx = (sr.left + sr.right) * 0.5f;
            const float my = (sr.top + sr.bottom) * 0.5f;
            const D2D1_POINT_2F pts[8] = {
                {sr.left, sr.top}, {mx, sr.top}, {sr.right, sr.top},
                {sr.right, my}, {sr.right, sr.bottom}, {mx, sr.bottom},
                {sr.left, sr.bottom}, {sr.left, my}
            };
            const float hh = 5.0f * s;
            for (const auto& p : pts) {
                const D2D1_RECT_F h = D2D1::RectF(p.x - hh, p.y - hh, p.x + hh, p.y + hh);
                brush->SetColor(HexColor(0xFFFFFF, 1.0f));
                rt->FillRectangle(h, brush.Get());
                brush->SetColor(HexColor(0x3B82F6, 1.0f));
                rt->DrawRectangle(h, brush.Get(), 1.5f * s);
            }

            if (rounded_corner_mode) {
                const PointF ch = CornerHandlePosClient();
                const D2D1_ELLIPSE ell = D2D1::Ellipse(D2D1::Point2F(ch.x, ch.y), 6.5f * s, 6.5f * s);
                brush->SetColor(HexColor(0xF59E0B, 1.0f));
                rt->FillEllipse(ell, brush.Get());
                brush->SetColor(HexColor(0xFFFFFF, 1.0f));
                rt->DrawEllipse(ell, brush.Get(), 1.6f * s);
            }
        }

        // Size badge above selection
        wchar_t info[96]{};
        if (beautify.enabled && rounded_corner_mode) {
            swprintf_s(info, L"%d × %d  R:%.0f  美化", selection.width(), selection.height(), corner_radius);
        } else if (beautify.enabled) {
            swprintf_s(info, L"%d × %d  美化", selection.width(), selection.height());
        } else if (rounded_corner_mode) {
            swprintf_s(info, L"%d × %d  R:%.0f", selection.width(), selection.height(), corner_radius);
        } else if (freeform_mode) {
            swprintf_s(info, L"%d × %d  自由套索", selection.width(), selection.height());
        } else {
            swprintf_s(info, L"%d × %d", selection.width(), selection.height());
        }

        const std::wstring info_str(info);
        const float bw = std::max(96.0f * s, MeasureTextWidth(fmt_small.Get(), info_str) + 18.0f * s);
        const float bh = 26.0f * s;
        const float bx = std::max(4.0f * s, sr.left);
        const float by = (sr.top >= bh + 8.0f * s) ? (sr.top - bh - 6.0f * s) : (sr.top + 6.0f * s);
        const D2D1_ROUNDED_RECT badge = D2D1::RoundedRect(D2D1::RectF(bx, by, bx + bw, by + bh), 5.0f * s, 5.0f * s);
        brush->SetColor(HexColor(0x111827, 0.88f));
        rt->FillRoundedRectangle(badge, brush.Get());
        brush->SetColor(HexColor(0xF3F4F6, 1.0f));
        if (fmt_small) {
            fmt_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            rt->DrawTextW(info_str.c_str(), static_cast<UINT32>(info_str.size()), fmt_small.Get(), badge.rect, brush.Get());
        }
    }

    void DrawMagnifierLoupe() {
        const bool show =
            phase == Phase::Selecting ||
            phase == Phase::DraggingSelection ||
            phase == Phase::FreeformDrawing ||
            (drag_mode >= DragMode::ResizeTL && drag_mode <= DragMode::ResizeL);
        if (!show || snapshot.empty()) return;

        const float s = ui_scale;
        constexpr int32_t kGrid = 13;
        constexpr int32_t kHalf = kGrid / 2;
        const float zoom_px = 10.0f * s;
        const float loupe_w = kGrid * zoom_px;
        const float info_h = 62.0f * s;
        const float total_h = loupe_w + info_h;

        const D2D1_POINT_2F cp = ScreenToClientF(cursor_screen.x, cursor_screen.y);
        const MonitorInfo mon = MonitorManager::MonitorFromPoint(cursor_screen.x, cursor_screen.y);
        const float mon_right = static_cast<float>(mon.bounds.right - virtual_bounds.left);
        const float mon_bottom = static_cast<float>(mon.bounds.bottom - virtual_bounds.top);

        const float offset = 18.0f * s;
        float lx = cp.x + offset;
        float ly = cp.y + offset;
        if (lx + loupe_w + 4.0f * s > mon_right) lx = cp.x - loupe_w - offset;
        if (ly + total_h + 4.0f * s > mon_bottom) ly = cp.y - total_h - offset;

        const D2D1_RECT_F card = D2D1::RectF(lx, ly, lx + loupe_w, ly + total_h);
        const D2D1_ROUNDED_RECT rcard = D2D1::RoundedRect(card, 7.0f * s, 7.0f * s);
        brush->SetColor(HexColor(0x181A20, 0.94f));
        rt->FillRoundedRectangle(rcard, brush.Get());

        // Source patch
        const float px = static_cast<float>(cursor_screen.x - virtual_bounds.left);
        const float py = static_cast<float>(cursor_screen.y - virtual_bounds.top);
        const D2D1_RECT_F src_r = D2D1::RectF(
            px - static_cast<float>(kHalf),
            py - static_cast<float>(kHalf),
            px + static_cast<float>(kHalf + 1),
            py + static_cast<float>(kHalf + 1));
        const D2D1_RECT_F dst_r = D2D1::RectF(lx + 1.0f, ly + 1.0f, lx + loupe_w - 1.0f, ly + loupe_w - 1.0f);

        rt->DrawBitmap(
            snapshot_bmp.Get(),
            dst_r,
            1.0f,
            D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
            src_r);

        // Crosshair highlight on center pixel
        const float cx = lx + kHalf * zoom_px;
        const float cy = ly + kHalf * zoom_px;
        brush->SetColor(HexColor(0x3B82F6, 0.85f));
        rt->FillRectangle(D2D1::RectF(lx, cy + zoom_px * 0.5f - 0.5f * s, cx, cy + zoom_px * 0.5f + 0.5f * s), brush.Get());
        rt->FillRectangle(D2D1::RectF(cx + zoom_px, cy + zoom_px * 0.5f - 0.5f * s, lx + loupe_w, cy + zoom_px * 0.5f + 0.5f * s), brush.Get());
        rt->FillRectangle(D2D1::RectF(cx + zoom_px * 0.5f - 0.5f * s, ly, cx + zoom_px * 0.5f + 0.5f * s, cy), brush.Get());
        rt->FillRectangle(D2D1::RectF(cx + zoom_px * 0.5f - 0.5f * s, cy + zoom_px, cx + zoom_px * 0.5f + 0.5f * s, ly + loupe_w), brush.Get());
        rt->DrawRectangle(D2D1::RectF(cx, cy, cx + zoom_px, cy + zoom_px), brush.Get(), 1.5f * s);

        // Info area
        const ColorRgba color = SamplePixelAtScreen(cursor_screen.x, cursor_screen.y);
        const D2D1_RECT_F swatch = D2D1::RectF(lx + 8.0f * s, ly + loupe_w + 9.0f * s, lx + 24.0f * s, ly + loupe_w + 25.0f * s);
        brush->SetColor(ToD2DColor(color));
        rt->FillRectangle(swatch, brush.Get());
        brush->SetColor(HexColor(0x9CA3AF, 1.0f));
        rt->DrawRectangle(swatch, brush.Get(), 1.0f * s);

        const std::wstring col_str = color_hex_mode ? FormatColorHex(color) : FormatColorRgb(color);
        if (fmt_mono) {
            fmt_mono->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            fmt_mono->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            brush->SetColor(HexColor(0xF9FAFB, 1.0f));
            rt->DrawTextW(
                col_str.c_str(),
                static_cast<UINT32>(col_str.size()),
                fmt_mono.Get(),
                D2D1::RectF(lx + 30.0f * s, ly + loupe_w + 5.0f * s, lx + loupe_w - 6.0f * s, ly + loupe_w + 29.0f * s),
                brush.Get());
        }

        wchar_t pos_buf[48]{};
        swprintf_s(pos_buf, L"%d, %d  C复制 Shift切换", cursor_screen.x, cursor_screen.y);
        if (fmt_small) {
            fmt_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            fmt_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            brush->SetColor(HexColor(0x9CA3AF, 1.0f));
            rt->DrawTextW(
                pos_buf,
                static_cast<UINT32>(wcslen(pos_buf)),
                fmt_small.Get(),
                D2D1::RectF(lx + 8.0f * s, ly + loupe_w + 30.0f * s, lx + loupe_w - 6.0f * s, ly + total_h - 4.0f * s),
                brush.Get());
        }

        brush->SetColor(HexColor(0x4B5563, 1.0f));
        rt->DrawRoundedRectangle(rcard, brush.Get(), 1.0f * s);
    }

    void DrawToolbarIcon(TbButtonId id, const D2D1_RECT_F& r, D2D1_COLOR_F col) {
        const float cx = (r.left + r.right) * 0.5f;
        const float cy = (r.top + r.bottom) * 0.5f;
        const float icon_s = ui_scale * 1.15f;
        D2D1_MATRIX_3X2_F prev_xform;
        rt->GetTransform(&prev_xform);
        rt->SetTransform(D2D1::Matrix3x2F::Scale(icon_s, icon_s, D2D1::Point2F(cx, cy)) * prev_xform);
        const D2D1_RECT_F ir = D2D1::RectF(cx - 12.0f, cy - 12.0f, cx + 12.0f, cy + 12.0f);
        brush->SetColor(col);

        switch (id) {
            case TbButtonId::Select: {
                ComPtr<ID2D1PathGeometry> geo;
                if (SUCCEEDED(d2d_factory->CreatePathGeometry(&geo))) {
                    ComPtr<ID2D1GeometrySink> s;
                    if (SUCCEEDED(geo->Open(&s))) {
                        s->BeginFigure(D2D1::Point2F(cx - 5, cy - 7), D2D1_FIGURE_BEGIN_FILLED);
                        s->AddLine(D2D1::Point2F(cx - 5, cy + 6));
                        s->AddLine(D2D1::Point2F(cx - 1, cy + 3));
                        s->AddLine(D2D1::Point2F(cx + 2, cy + 7));
                        s->AddLine(D2D1::Point2F(cx + 4, cy + 6));
                        s->AddLine(D2D1::Point2F(cx + 1, cy + 2));
                        s->AddLine(D2D1::Point2F(cx + 5, cy + 2));
                        s->EndFigure(D2D1_FIGURE_END_CLOSED);
                        s->Close();
                    }
                    rt->FillGeometry(geo.Get(), brush.Get());
                }
                break;
            }
            case TbButtonId::Rect:
                rt->DrawRectangle(D2D1::RectF(cx - 7, cy - 5.5f, cx + 7, cy + 5.5f), brush.Get(), 1.7f);
                break;
            case TbButtonId::Ellipse:
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7, 5.5f), brush.Get(), 1.7f);
                break;
            case TbButtonId::Arrow:
                rt->DrawLine(D2D1::Point2F(cx - 6, cy + 5), D2D1::Point2F(cx + 6, cy - 5), brush.Get(), 1.8f);
                rt->DrawLine(D2D1::Point2F(cx + 6, cy - 5), D2D1::Point2F(cx + 1, cy - 5), brush.Get(), 1.8f);
                rt->DrawLine(D2D1::Point2F(cx + 6, cy - 5), D2D1::Point2F(cx + 6, cy), brush.Get(), 1.8f);
                break;
            case TbButtonId::Line:
                rt->DrawLine(D2D1::Point2F(cx - 6.5f, cy + 5.5f), D2D1::Point2F(cx + 6.5f, cy - 5.5f), brush.Get(), 1.9f);
                break;
            case TbButtonId::Pen:
                rt->DrawLine(D2D1::Point2F(cx - 6, cy + 6), D2D1::Point2F(cx + 4, cy - 6), brush.Get(), 2.0f);
                rt->DrawLine(D2D1::Point2F(cx + 3, cy - 7), D2D1::Point2F(cx + 7, cy - 3), brush.Get(), 2.0f);
                rt->DrawLine(D2D1::Point2F(cx - 7, cy + 7), D2D1::Point2F(cx - 3, cy + 6), brush.Get(), 1.5f);
                break;
            case TbButtonId::Highlighter: {
                brush->SetColor(D2D1::ColorF(col.r, col.g, col.b, 0.45f));
                rt->FillRectangle(D2D1::RectF(cx - 7, cy + 2, cx + 7, cy + 6), brush.Get());
                brush->SetColor(col);
                rt->DrawLine(D2D1::Point2F(cx - 4, cy + 2), D2D1::Point2F(cx + 4, cy - 6), brush.Get(), 3.0f);
                break;
            }
            case TbButtonId::Number:
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7.5f, 7.5f), brush.Get());
                brush->SetColor(HexColor(0x1E1F24, 1.0f));
                if (fmt_icon_small) {
                    fmt_icon_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    fmt_icon_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    rt->DrawTextW(L"1", 1, fmt_icon_small.Get(), ir, brush.Get());
                }
                break;
            case TbButtonId::Text:
                if (fmt_icon_ui) {
                    fmt_icon_ui->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    fmt_icon_ui->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    rt->DrawTextW(L"T", 1, fmt_icon_ui.Get(), ir, brush.Get());
                }
                break;
            case TbButtonId::Mosaic:
                for (int gy = 0; gy < 3; ++gy) {
                    for (int gx = 0; gx < 3; ++gx) {
                        const float alpha = ((gx + gy) % 2 == 0) ? 1.0f : 0.38f;
                        brush->SetColor(D2D1::ColorF(col.r, col.g, col.b, alpha));
                        const float bx = cx - 6.0f + gx * 4.2f;
                        const float by = cy - 6.0f + gy * 4.2f;
                        rt->FillRectangle(D2D1::RectF(bx, by, bx + 3.6f, by + 3.6f), brush.Get());
                    }
                }
                break;
            case TbButtonId::Blur:
                brush->SetColor(D2D1::ColorF(col.r, col.g, col.b, 0.30f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7.5f, 7.5f), brush.Get());
                brush->SetColor(D2D1::ColorF(col.r, col.g, col.b, 0.65f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 4.8f, 4.8f), brush.Get());
                brush->SetColor(col);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.3f, 2.3f), brush.Get());
                break;
            case TbButtonId::Eraser:
                rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6, cy - 4, cx + 6, cy + 4), 2, 2), brush.Get(), 1.6f);
                rt->DrawLine(D2D1::Point2F(cx - 6, cy + 6.5f), D2D1::Point2F(cx + 6, cy + 6.5f), brush.Get(), 1.6f);
                break;
            case TbButtonId::RoundedCorner: {
                const D2D1_ROUNDED_RECT outer = D2D1::RoundedRect(D2D1::RectF(cx - 7, cy - 6, cx + 7, cy + 6), 4.5f, 4.5f);
                rt->DrawRoundedRectangle(outer, brush.Get(), 1.9f);
                brush->SetColor(HexColor(0xF59E0B, 1.0f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 4.0f, cy - 3.0f), 1.8f, 1.8f), brush.Get());
                break;
            }
            case TbButtonId::Beautify: {
                // Layered card icon: outer gradient frame + inner snapshot rectangle.
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 7.5f, cy - 6.5f, cx + 7.5f, cy + 6.5f), 2.5f, 2.5f), brush.Get());
                brush->SetColor(HexColor(0x1E1F24, 0.92f));
                rt->FillRectangle(D2D1::RectF(cx - 4.5f, cy - 3.5f, cx + 4.5f, cy + 3.5f), brush.Get());
                brush->SetColor(col);
                rt->FillRectangle(D2D1::RectF(cx - 3.2f, cy - 2.2f, cx + 3.2f, cy + 2.2f), brush.Get());
                break;
            }
            case TbButtonId::Undo:
                rt->DrawLine(D2D1::Point2F(cx - 5, cy - 1), D2D1::Point2F(cx + 3, cy - 1), brush.Get(), 1.7f);
                rt->DrawLine(D2D1::Point2F(cx - 5, cy - 1), D2D1::Point2F(cx - 1.5f, cy - 4.5f), brush.Get(), 1.7f);
                rt->DrawLine(D2D1::Point2F(cx - 5, cy - 1), D2D1::Point2F(cx - 1.5f, cy + 2.5f), brush.Get(), 1.7f);
                rt->DrawLine(D2D1::Point2F(cx + 3, cy - 1), D2D1::Point2F(cx + 5.5f, cy + 2.0f), brush.Get(), 1.7f);
                rt->DrawLine(D2D1::Point2F(cx + 5.5f, cy + 2.0f), D2D1::Point2F(cx + 2.5f, cy + 5.0f), brush.Get(), 1.7f);
                break;
            case TbButtonId::Redo:
                rt->DrawLine(D2D1::Point2F(cx + 5, cy - 1), D2D1::Point2F(cx - 3, cy - 1), brush.Get(), 1.7f);
                rt->DrawLine(D2D1::Point2F(cx + 5, cy - 1), D2D1::Point2F(cx + 1.5f, cy - 4.5f), brush.Get(), 1.7f);
                rt->DrawLine(D2D1::Point2F(cx + 5, cy - 1), D2D1::Point2F(cx + 1.5f, cy + 2.5f), brush.Get(), 1.7f);
                rt->DrawLine(D2D1::Point2F(cx - 3, cy - 1), D2D1::Point2F(cx - 5.5f, cy + 2.0f), brush.Get(), 1.7f);
                rt->DrawLine(D2D1::Point2F(cx - 5.5f, cy + 2.0f), D2D1::Point2F(cx - 2.5f, cy + 5.0f), brush.Get(), 1.7f);
                break;
            case TbButtonId::Ocr:
                // Corner brackets + A
                rt->DrawLine(D2D1::Point2F(cx - 7, cy - 3), D2D1::Point2F(cx - 7, cy - 7), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx - 7, cy - 7), D2D1::Point2F(cx - 3, cy - 7), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx + 7, cy - 3), D2D1::Point2F(cx + 7, cy - 7), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx + 7, cy - 7), D2D1::Point2F(cx + 3, cy - 7), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx - 7, cy + 3), D2D1::Point2F(cx - 7, cy + 7), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx - 7, cy + 7), D2D1::Point2F(cx - 3, cy + 7), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx + 7, cy + 3), D2D1::Point2F(cx + 7, cy + 7), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx + 7, cy + 7), D2D1::Point2F(cx + 3, cy + 7), brush.Get(), 1.5f);
                if (fmt_icon_small) {
                    fmt_icon_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    fmt_icon_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    rt->DrawTextW(L"文", 1, fmt_icon_small.Get(), ir, brush.Get());
                }
                break;
            case TbButtonId::ScrollCapture:
                rt->DrawRectangle(D2D1::RectF(cx - 5, cy - 7, cx + 5, cy + 7), brush.Get(), 1.4f);
                rt->DrawLine(D2D1::Point2F(cx, cy - 4), D2D1::Point2F(cx, cy + 4), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx - 3, cy + 1.5f), D2D1::Point2F(cx, cy + 4.5f), brush.Get(), 1.5f);
                rt->DrawLine(D2D1::Point2F(cx + 3, cy + 1.5f), D2D1::Point2F(cx, cy + 4.5f), brush.Get(), 1.5f);
                break;
            case TbButtonId::Record:
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7, 7), brush.Get(), 1.5f);
                brush->SetColor(HexColor(0xEF4444, 1.0f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.6f, 3.6f), brush.Get());
                break;
            case TbButtonId::Pin:
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.5f, cy - 6.5f, cx + 4.5f, cy + 0.5f), 1.5f, 1.5f), brush.Get());
                rt->DrawLine(D2D1::Point2F(cx - 6, cy + 0.5f), D2D1::Point2F(cx + 6, cy + 0.5f), brush.Get(), 1.8f);
                rt->DrawLine(D2D1::Point2F(cx, cy + 0.5f), D2D1::Point2F(cx, cy + 7.5f), brush.Get(), 1.8f);
                break;
            case TbButtonId::Save:
                rt->DrawLine(D2D1::Point2F(cx, cy - 6), D2D1::Point2F(cx, cy + 3), brush.Get(), 1.8f);
                rt->DrawLine(D2D1::Point2F(cx - 4, cy - 0.5f), D2D1::Point2F(cx, cy + 3.5f), brush.Get(), 1.8f);
                rt->DrawLine(D2D1::Point2F(cx + 4, cy - 0.5f), D2D1::Point2F(cx, cy + 3.5f), brush.Get(), 1.8f);
                rt->DrawLine(D2D1::Point2F(cx - 6.5f, cy + 6), D2D1::Point2F(cx + 6.5f, cy + 6), brush.Get(), 1.8f);
                break;
            case TbButtonId::QuickSave:
                rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 6, cy - 6, cx + 6, cy + 6), 1.5f, 1.5f), brush.Get(), 1.4f);
                brush->SetColor(HexColor(0xF59E0B, 1.0f));
                rt->DrawLine(D2D1::Point2F(cx + 1, cy - 4), D2D1::Point2F(cx - 2, cy + 0.5f), brush.Get(), 1.8f);
                rt->DrawLine(D2D1::Point2F(cx - 2, cy + 0.5f), D2D1::Point2F(cx + 2, cy + 0.5f), brush.Get(), 1.8f);
                rt->DrawLine(D2D1::Point2F(cx + 2, cy + 0.5f), D2D1::Point2F(cx - 1, cy + 4.5f), brush.Get(), 1.8f);
                break;
            case TbButtonId::Cancel:
                brush->SetColor(HexColor(0xF87171, 1.0f));
                rt->DrawLine(D2D1::Point2F(cx - 5, cy - 5), D2D1::Point2F(cx + 5, cy + 5), brush.Get(), 2.0f);
                rt->DrawLine(D2D1::Point2F(cx + 5, cy - 5), D2D1::Point2F(cx - 5, cy + 5), brush.Get(), 2.0f);
                break;
            case TbButtonId::Copy:
                brush->SetColor(HexColor(0x4ADE80, 1.0f));
                rt->DrawLine(D2D1::Point2F(cx - 6, cy + 0.5f), D2D1::Point2F(cx - 1.5f, cy + 5), brush.Get(), 2.2f);
                rt->DrawLine(D2D1::Point2F(cx - 1.5f, cy + 5), D2D1::Point2F(cx + 6.5f, cy - 4.5f), brush.Get(), 2.2f);
                break;
        }
        rt->SetTransform(prev_xform);
    }

    void DrawToolbar() {
        ComputeToolbarLayout();
        if (tb_buttons.empty()) return;
        const float s = ui_scale;

        // Shadow + dark glass container
        const float bar_rad = 8.0f * s;
        const D2D1_ROUNDED_RECT shadow_rr = D2D1::RoundedRect(
            D2D1::RectF(toolbar_rect.left, toolbar_rect.top + 2.0f * s, toolbar_rect.right, toolbar_rect.bottom + 3.5f * s),
            bar_rad, bar_rad);
        brush->SetColor(HexColor(0x000000, 0.38f));
        rt->FillRoundedRectangle(shadow_rr, brush.Get());

        const D2D1_ROUNDED_RECT bar_rr = D2D1::RoundedRect(toolbar_rect, bar_rad, bar_rad);
        brush->SetColor(HexColor(0x1E1F24, 0.96f));
        rt->FillRoundedRectangle(bar_rr, brush.Get());
        brush->SetColor(HexColor(0x3A3D47, 1.0f));
        rt->DrawRoundedRectangle(bar_rr, brush.Get(), 1.0f * s);

        for (size_t i = 0; i < tb_buttons.size(); ++i) {
            const auto& btn = tb_buttons[i];
            if (kToolbarDefs[i].separator_before && i > 0) {
                const bool same_row = std::fabs(btn.rect.top - tb_buttons[i - 1].rect.top) < 2.0f;
                if (same_row) {
                    const float sx = btn.rect.left - 5.5f * s;
                    brush->SetColor(HexColor(0x3A3D47, 1.0f));
                    rt->DrawLine(
                        D2D1::Point2F(sx, btn.rect.top + 5.0f * s),
                        D2D1::Point2F(sx, btn.rect.bottom - 5.0f * s),
                        brush.Get(), 1.0f * s);
                }
            }

            const bool is_active =
                (IsToolAnnotation(btn.id) && ButtonToTool(btn.id) == current_tool) ||
                (btn.id == TbButtonId::RoundedCorner && rounded_corner_mode) ||
                (btn.id == TbButtonId::Beautify && beautify.enabled);
            const bool is_disabled =
                (btn.id == TbButtonId::Undo && !doc.CanUndo()) ||
                (btn.id == TbButtonId::Redo && !doc.CanRedo());
            const bool is_hover = (static_cast<int>(i) == hovered_tb_idx) && !is_disabled;

            const D2D1_ROUNDED_RECT br = D2D1::RoundedRect(btn.rect, 6.0f * s, 6.0f * s);
            if (is_active) {
                const D2D1_COLOR_F active_bg = (btn.id == TbButtonId::RoundedCorner)
                    ? HexColor(0xD97706, 0.95f)
                    : (btn.id == TbButtonId::Beautify ? HexColor(0x7C3AED, 0.95f) : HexColor(0x3B82F6, 0.95f));
                brush->SetColor(active_bg);
                rt->FillRoundedRectangle(br, brush.Get());
            } else if (is_hover) {
                brush->SetColor(HexColor(0x2F323D, 1.0f));
                rt->FillRoundedRectangle(br, brush.Get());
            }

            const D2D1_COLOR_F icon_col = is_disabled
                ? HexColor(0x6B7280, 0.55f)
                : (is_active ? HexColor(0xFFFFFF, 1.0f) : HexColor(0xE5E7EB, 1.0f));
            DrawToolbarIcon(btn.id, btn.rect, icon_col);
        }

        // Secondary Style Bar
        if (ToolNeedsStyleBar(current_tool)) {
            const D2D1_ROUNDED_RECT sb = D2D1::RoundedRect(style_bar_rect, 7.0f * s, 7.0f * s);
            brush->SetColor(HexColor(0x1E1F24, 0.96f));
            rt->FillRoundedRectangle(sb, brush.Get());
            brush->SetColor(HexColor(0x3A3D47, 1.0f));
            rt->DrawRoundedRectangle(sb, brush.Get(), 1.0f * s);

            for (size_t i = 0; i < color_swatches.size(); ++i) {
                const auto& sw = color_swatches[i];
                const float cx = (sw.left + sw.right) * 0.5f;
                const float cy = (sw.top + sw.bottom) * 0.5f;
                brush->SetColor(ToD2DColor(kPaletteColors[i]));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.0f * s, 9.0f * s), brush.Get());
                if (kPaletteColors[i] == current_color) {
                    brush->SetColor(HexColor(0xFFFFFF, 1.0f));
                    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 11.0f * s, 11.0f * s), brush.Get(), 2.0f * s);
                }
            }
            for (size_t i = 0; i < size_dots.size(); ++i) {
                const auto& dr = size_dots[i];
                const float cx = (dr.left + dr.right) * 0.5f;
                const float cy = (dr.top + dr.bottom) * 0.5f;
                if (i == current_size_idx) {
                    brush->SetColor(HexColor(0x3B82F6, 0.4f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(dr, 5.0f * s, 5.0f * s), brush.Get());
                }
                const float rad = (3.0f + static_cast<float>(i) * 2.4f) * s;
                brush->SetColor(HexColor(0xF3F4F6, 1.0f));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), brush.Get());
            }
            if (ToolIsFilledCapable(current_tool)) {
                brush->SetColor(current_filled ? HexColor(0x3B82F6, 0.9f) : HexColor(0x374151, 0.8f));
                const D2D1_RECT_F inner = D2D1::RectF(
                    filled_toggle_rect.left + 4.5f * s, filled_toggle_rect.top + 3.5f * s,
                    filled_toggle_rect.right - 4.5f * s, filled_toggle_rect.bottom - 3.5f * s);
                if (current_filled) {
                    rt->FillRectangle(inner, brush.Get());
                } else {
                    brush->SetColor(HexColor(0xE5E7EB, 1.0f));
                    rt->DrawRectangle(inner, brush.Get(), 1.6f * s);
                }
            }
        }

        // Rounded corner quick preset bar
        if (rounded_corner_mode && radius_bar_rect.right > radius_bar_rect.left) {
            const D2D1_ROUNDED_RECT rb = D2D1::RoundedRect(radius_bar_rect, 7.0f * s, 7.0f * s);
            brush->SetColor(HexColor(0x1E1F24, 0.96f));
            rt->FillRoundedRectangle(rb, brush.Get());
            brush->SetColor(HexColor(0x3A3D47, 1.0f));
            rt->DrawRoundedRectangle(rb, brush.Get(), 1.0f * s);

            if (fmt_small) {
                fmt_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fmt_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

                brush->SetColor(HexColor(0xD1D5DB, 1.0f));
                const D2D1_RECT_F lbl_r = D2D1::RectF(
                    radius_bar_rect.left + 8.0f * s,
                    radius_bar_rect.top,
                    radius_minus_rect.left - 2.0f * s,
                    radius_bar_rect.bottom);
                rt->DrawTextW(L"圆角", 2, fmt_small.Get(), lbl_r, brush.Get());

                // - button
                brush->SetColor(HexColor(0x2F323D, 1.0f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(radius_minus_rect, 4.0f * s, 4.0f * s), brush.Get());
                brush->SetColor(HexColor(0xF3F4F6, 1.0f));
                rt->DrawTextW(L"-", 1, fmt_small.Get(), radius_minus_rect, brush.Get());

                // Presets
                for (size_t i = 0; i < radius_preset_rects.size(); ++i) {
                    const float target_px = kCornerPresets[i] * s;
                    const bool matched = std::fabs(corner_radius - target_px) < (2.5f * s);
                    brush->SetColor(matched ? HexColor(0xD97706, 0.95f) : HexColor(0x2F323D, 1.0f));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(radius_preset_rects[i], 4.0f * s, 4.0f * s), brush.Get());
                    wchar_t pbuf[16]{};
                    swprintf_s(pbuf, L"%.0f", kCornerPresets[i]);
                    brush->SetColor(matched ? HexColor(0xFFFFFF, 1.0f) : HexColor(0xE5E7EB, 1.0f));
                    rt->DrawTextW(pbuf, static_cast<UINT32>(wcslen(pbuf)), fmt_small.Get(), radius_preset_rects[i], brush.Get());
                }

                // + button
                brush->SetColor(HexColor(0x2F323D, 1.0f));
                rt->FillRoundedRectangle(D2D1::RoundedRect(radius_plus_rect, 4.0f * s, 4.0f * s), brush.Get());
                brush->SetColor(HexColor(0xF3F4F6, 1.0f));
                rt->DrawTextW(L"+", 1, fmt_small.Get(), radius_plus_rect, brush.Get());

                // Current px value
                wchar_t vbuf[24]{};
                swprintf_s(vbuf, L"%.0fpx", corner_radius);
                const D2D1_RECT_F vr = D2D1::RectF(
                    radius_plus_rect.right + 4.0f * s,
                    radius_bar_rect.top,
                    radius_bar_rect.right - 6.0f * s,
                    radius_bar_rect.bottom);
                brush->SetColor(HexColor(0xFBBF24, 1.0f));
                rt->DrawTextW(vbuf, static_cast<UINT32>(wcslen(vbuf)), fmt_small.Get(), vr, brush.Get());
            }
        }

        // Hover tooltip
        if (hovered_tb_idx >= 0 && hovered_tb_idx < static_cast<int>(tb_buttons.size()) && fmt_small) {
            const auto& btn = tb_buttons[static_cast<size_t>(hovered_tb_idx)];
            const std::wstring tip = btn.label;
            const float tw = std::max(68.0f * s, MeasureTextWidth(fmt_small.Get(), tip) + 18.0f * s);
            const float th = 28.0f * s;
            const float tx = std::clamp(
                (btn.rect.left + btn.rect.right - tw) * 0.5f,
                4.0f * s,
                static_cast<float>(virtual_bounds.width()) - tw - 4.0f * s);
            const float ty = toolbar_above ? (toolbar_rect.bottom + 7.0f * s) : (toolbar_rect.top - th - 7.0f * s);
            const D2D1_ROUNDED_RECT tr = D2D1::RoundedRect(D2D1::RectF(tx, ty, tx + tw, ty + th), 5.0f * s, 5.0f * s);
            brush->SetColor(HexColor(0x111827, 0.94f));
            rt->FillRoundedRectangle(tr, brush.Get());
            brush->SetColor(HexColor(0xF9FAFB, 1.0f));
            fmt_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            rt->DrawTextW(tip.c_str(), static_cast<UINT32>(tip.size()), fmt_small.Get(), tr.rect, brush.Get());
        }
    }

    void DrawToast() {
        if (!toast_visible || toast_text.empty() || !fmt_ui) return;
        const float s = ui_scale;
        const MonitorInfo mon = MonitorManager::PrimaryMonitor();
        const float cx = static_cast<float>(mon.work_area.left - virtual_bounds.left) +
                         static_cast<float>(mon.work_area.width()) * 0.5f;
        const float top = static_cast<float>(mon.work_area.top - virtual_bounds.top) + 32.0f * s;
        const float tw = std::clamp(MeasureTextWidth(fmt_ui.Get(), toast_text) + 38.0f * s, 160.0f * s, 560.0f * s);
        const float th = 38.0f * s;
        const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(D2D1::RectF(cx - tw * 0.5f, top, cx + tw * 0.5f, top + th), 19.0f * s, 19.0f * s);
        brush->SetColor(HexColor(0x111827, 0.92f));
        rt->FillRoundedRectangle(pill, brush.Get());
        brush->SetColor(HexColor(0x3B82F6, 0.7f));
        rt->DrawRoundedRectangle(pill, brush.Get(), 1.2f * s);
        brush->SetColor(HexColor(0xF9FAFB, 1.0f));
        fmt_ui->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmt_ui->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        rt->DrawTextW(toast_text.c_str(), static_cast<UINT32>(toast_text.size()), fmt_ui.Get(), pill.rect, brush.Get());
    }

    void RenderOverlay() {
        if (!EnsureD2DResources()) return;

        rt->BeginDraw();

        // Draw frozen desktop snapshot
        const D2D1_RECT_F full_rect = D2D1::RectF(
            0.0f, 0.0f,
            static_cast<float>(virtual_bounds.width()),
            static_cast<float>(virtual_bounds.height()));
        rt->DrawBitmap(snapshot_bmp.Get(), full_rect);

        // Draw live annotations inside selection
        if (phase == Phase::Editing && !selection.empty()) {
            const D2D1_RECT_F sr = SelectionToClientF();
            const float ox = sr.left;
            const float oy = sr.top;
            rt->PushAxisAlignedClip(sr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            if (doc.Count() > 0) {
                renderer.RenderToTarget(rt.Get(), doc, ox, oy, 1.0f, selection_base.empty() ? nullptr : &selection_base);
            }
            if (preview_doc.Count() > 0) {
                renderer.RenderToTarget(rt.Get(), preview_doc, ox, oy, 1.0f, selection_base.empty() ? nullptr : &selection_base);
            }
            rt->PopAxisAlignedClip();
        }

        DrawDimmedMask();
        DrawSelectionHandlesAndBadge();
        if (phase == Phase::Editing) {
            DrawToolbar();
        }
        DrawMagnifierLoupe();
        DrawToast();

        const HRESULT hr = rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            brush.Reset();
            snapshot_bmp.Reset();
            rt.Reset();
            InvalidateRect(overlay_hwnd, nullptr, FALSE);
        }
    }

    // ---- Message Handlers ----

    LRESULT OnOverlayMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
            case WM_ERASEBKGND:
                return 1;

            case WM_PAINT: {
                PAINTSTRUCT ps{};
                BeginPaint(hwnd, &ps);
                RenderOverlay();
                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_TIMER:
                if (wparam == kTimerToast) {
                    KillTimer(hwnd, kTimerToast);
                    toast_visible = false;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;

            case WM_CTLCOLOREDIT: {
                HDC hdc = reinterpret_cast<HDC>(wparam);
                SetTextColor(hdc, RGB(current_color.r, current_color.g, current_color.b));
                SetBkColor(hdc, RGB(28, 30, 36));
                return reinterpret_cast<LRESULT>(edit_bg_brush.get());
            }

            case WM_SETCURSOR:
                return TRUE;

            case WM_MOUSEWHEEL: {
                if (phase == Phase::Selecting) {
                    const short delta = GET_WHEEL_DELTA_WPARAM(wparam);
                    POINT pt{};
                    GetCursorPos(&pt);
                    cursor_screen = {pt.x, pt.y};
                    if (delta > 0) {
                        detector.StepParent(hover_candidate);
                    } else {
                        detector.StepChild(pt.x, pt.y, hover_candidate);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            case WM_RBUTTONDOWN:
                if (edit_hwnd) {
                    DestroyTextEdit(true);
                } else {
                    CancelOverlay();
                }
                return 0;

            case WM_LBUTTONDBLCLK: {
                if (phase == Phase::FreeformDrawing && freeform_points.size() >= 3) {
                    selection = ComputePolygonBounds(freeform_points).intersected(virtual_bounds);
                    if (!selection.empty()) {
                        UpdateSelectionBase();
                        phase = Phase::Editing;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
                if (phase == Phase::Editing && !selection.empty()) {
                    const int32_t sx = virtual_bounds.left + GET_X_LPARAM(lparam);
                    const int32_t sy = virtual_bounds.top + GET_Y_LPARAM(lparam);
                    const D2D1_POINT_2F cp = ScreenToClientF(sx, sy);
                    if (!PointInRectF(toolbar_rect, cp.x, cp.y) &&
                        !PointInRectF(style_bar_rect, cp.x, cp.y) &&
                        !PointInRectF(radius_bar_rect, cp.x, cp.y)) {
                        if (selection.contains(sx, sy)) {
                            const PointF local = ScreenToSelectionLocal(sx, sy);
                            const int64_t hit = doc.HitTest(local, 10.0f * ui_scale);
                            if (hit > 0) {
                                if (auto* existing = doc.FindById(static_cast<uint64_t>(hit));
                                    existing && existing->tool == AnnotationTool::Text) {
                                    doc.Select(existing->id);
                                    const int32_t tx = selection.left + static_cast<int32_t>(std::lround(existing->points[0].x));
                                    const int32_t ty = selection.top + static_cast<int32_t>(std::lround(existing->points[0].y));
                                    current_color = existing->color;
                                    SpawnInlineTextEdit(tx, ty, existing->id, existing->text);
                                    return 0;
                                }
                            } else if (current_tool == AnnotationTool::Select) {
                                CompleteCaptureAction(CaptureAction::Copy);
                            }
                        } else if (current_tool == AnnotationTool::Select) {
                            CompleteCaptureAction(CaptureAction::Copy);
                        }
                    }
                }
                return 0;
            }

            case WM_LBUTTONDOWN: {
                const int32_t sx = virtual_bounds.left + GET_X_LPARAM(lparam);
                const int32_t sy = virtual_bounds.top + GET_Y_LPARAM(lparam);
                cursor_screen = {sx, sy};
                drag_start_screen = {sx, sy};
                const D2D1_POINT_2F cp = ScreenToClientF(sx, sy);

                if (edit_hwnd) {
                    DestroyTextEdit(true);
                    return 0;
                }

                if (phase == Phase::FreeformDrawing) {
                    freeform_dragging = true;
                    freeform_points.push_back(PointF{static_cast<float>(sx), static_cast<float>(sy)});
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                if (phase == Phase::Selecting) {
                    drag_mode = DragMode::NewSelection;
                    SetCapture(hwnd);
                    return 0;
                }

                if (phase == Phase::Editing) {
                    const int tb_idx = HitTestToolbar(cp.x, cp.y);
                    if (tb_idx >= 0) {
                        ExecuteToolbarAction(tb_buttons[static_cast<size_t>(tb_idx)].id);
                        return 0;
                    }
                    if (HandleStyleBarClick(cp.x, cp.y) || HandleRadiusBarClick(cp.x, cp.y)) {
                        return 0;
                    }

                    const DragMode handle = HitTestSelectionHandle(sx, sy);
                    if (handle != DragMode::None) {
                        drag_mode = handle;
                        drag_start_selection = selection;
                        SetCapture(hwnd);
                        SetCursor(LoadCursorW(nullptr, CursorForDragMode(drag_mode)));
                        return 0;
                    }

                    if (selection.contains(sx, sy)) {
                        const PointF local = ScreenToSelectionLocal(sx, sy);
                        const float hit_tol = 10.0f * ui_scale;
                        if (CanDirectSelectAnnotation(current_tool)) {
                            const int64_t hit = doc.HitTest(local, hit_tol);
                            if (hit > 0) {
                                doc.Select(static_cast<uint64_t>(hit));
                                active_annot_id = static_cast<uint64_t>(hit);
                                move_annot_last_local = local;
                                drag_mode = DragMode::MoveAnnotation;
                                doc.PushUndoSnapshot();
                                SetCapture(hwnd);
                                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                                InvalidateRect(hwnd, nullptr, FALSE);
                                return 0;
                            }
                        }
                        if (current_tool == AnnotationTool::Select) {
                            doc.ClearSelection();
                            drag_mode = DragMode::MoveSelection;
                            drag_start_selection = selection;
                            SetCapture(hwnd);
                            InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }
                        doc.ClearSelection();
                        if (current_tool == AnnotationTool::Number) {
                            AnnotationObject obj;
                            obj.tool = AnnotationTool::Number;
                            obj.color = current_color;
                            obj.number_value = doc.NextNumber();
                            obj.stroke_width = kStrokeSizes[current_size_idx] * ComputeUiScale();
                            obj.points.push_back(local);
                            const uint64_t new_id = doc.AddObject(std::move(obj));
                            doc.Select(new_id);
                            InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }
                        if (current_tool == AnnotationTool::Text) {
                            SpawnInlineTextEdit(sx, sy);
                            return 0;
                        }
                        if (current_tool == AnnotationTool::Eraser) {
                            drag_mode = DragMode::EraseAnnotation;
                            const int64_t hit = doc.HitTest(local, hit_tol);
                            if (hit > 0) {
                                doc.RemoveObject(static_cast<uint64_t>(hit));
                            }
                            SetCapture(hwnd);
                            InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }

                        // Begin shape/stroke preview
                        drag_mode = DragMode::AnnotateDraw;
                        preview_doc.Clear();
                        AnnotationObject obj;
                        obj.tool = current_tool;
                        obj.color = current_color;
                        obj.stroke_width = kStrokeSizes[current_size_idx] * ComputeUiScale();
                        obj.effect_strength = kEffectStrengths[current_size_idx];
                        obj.filled = current_filled;
                        obj.opacity = (current_tool == AnnotationTool::Highlighter) ? 0.45f : 1.0f;
                        obj.points.push_back(local);
                        if (current_tool != AnnotationTool::Pen && current_tool != AnnotationTool::Highlighter) {
                            obj.points.push_back(local);
                        }
                        active_annot_id = preview_doc.AddObject(std::move(obj));
                        SetCapture(hwnd);
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
                return 0;
            }

            case WM_MOUSEMOVE: {
                const int32_t sx = virtual_bounds.left + GET_X_LPARAM(lparam);
                const int32_t sy = virtual_bounds.top + GET_Y_LPARAM(lparam);
                cursor_screen = {sx, sy};
                const D2D1_POINT_2F cp = ScreenToClientF(sx, sy);

                if (phase == Phase::FreeformDrawing && freeform_dragging) {
                    const PointF pt{static_cast<float>(sx), static_cast<float>(sy)};
                    if (freeform_points.empty() || Dist2(freeform_points.back(), pt) >= 16.0f) {
                        freeform_points.push_back(pt);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                if (phase == Phase::Selecting) {
                    if (drag_mode == DragMode::NewSelection) {
                        const int32_t dx = std::abs(sx - drag_start_screen.x);
                        const int32_t dy = std::abs(sy - drag_start_screen.y);
                        if (dx > 3 || dy > 3) {
                            phase = Phase::DraggingSelection;
                            selection = RectI{drag_start_screen.x, drag_start_screen.y, sx, sy}.normalized();
                        }
                    } else {
                        detector.HitTest(sx, sy, hover_candidate);
                    }
                    SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                if (phase == Phase::DraggingSelection && drag_mode == DragMode::NewSelection) {
                    selection = RectI{drag_start_screen.x, drag_start_screen.y, sx, sy}.normalized()
                                    .intersected(virtual_bounds);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                if (phase == Phase::Editing) {
                    if (drag_mode == DragMode::None) {
                        const int new_hover = HitTestToolbar(cp.x, cp.y);
                        if (new_hover != hovered_tb_idx) {
                            hovered_tb_idx = new_hover;
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        if (hovered_tb_idx >= 0 ||
                            PointInRectF(style_bar_rect, cp.x, cp.y) ||
                            PointInRectF(radius_bar_rect, cp.x, cp.y)) {
                            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                        } else {
                            const DragMode hm = HitTestSelectionHandle(sx, sy);
                            if (hm != DragMode::None) {
                                SetCursor(LoadCursorW(nullptr, CursorForDragMode(hm)));
                            } else if (selection.contains(sx, sy)) {
                                const PointF local = ScreenToSelectionLocal(sx, sy);
                                const bool over_annot = CanDirectSelectAnnotation(current_tool) &&
                                                        doc.HitTest(local, 10.0f * ui_scale) > 0;
                                if (over_annot || current_tool == AnnotationTool::Select) {
                                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                                } else {
                                    SetCursor(LoadCursorW(nullptr, current_tool == AnnotationTool::Text ? IDC_IBEAM : IDC_CROSS));
                                }
                            } else {
                                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                            }
                        }
                        return 0;
                    }

                    if (drag_mode == DragMode::CornerRadius) {
                        const float max_r = static_cast<float>(std::min(selection.width(), selection.height())) * 0.5f;
                        corner_radius = std::clamp(static_cast<float>(sx - selection.left), 0.0f, max_r);
                        beautify.corner_radius = corner_radius;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }

                    if (drag_mode == DragMode::MoveSelection) {
                        const int32_t dx = sx - drag_start_screen.x;
                        const int32_t dy = sy - drag_start_screen.y;
                        RectI moved{
                            drag_start_selection.left + dx,
                            drag_start_selection.top + dy,
                            drag_start_selection.right + dx,
                            drag_start_selection.bottom + dy
                        };
                        selection = ClampRectToBounds(moved, virtual_bounds);
                        UpdateSelectionBase();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }

                    if (drag_mode >= DragMode::ResizeTL && drag_mode <= DragMode::ResizeL) {
                        RectI r = drag_start_selection;
                        if (drag_mode == DragMode::ResizeTL || drag_mode == DragMode::ResizeL || drag_mode == DragMode::ResizeBL) r.left = sx;
                        if (drag_mode == DragMode::ResizeTR || drag_mode == DragMode::ResizeR || drag_mode == DragMode::ResizeBR) r.right = sx;
                        if (drag_mode == DragMode::ResizeTL || drag_mode == DragMode::ResizeT || drag_mode == DragMode::ResizeTR) r.top = sy;
                        if (drag_mode == DragMode::ResizeBL || drag_mode == DragMode::ResizeB || drag_mode == DragMode::ResizeBR) r.bottom = sy;
                        r = r.normalized().intersected(virtual_bounds);
                        if (r.width() >= kMinSelectionSize && r.height() >= kMinSelectionSize) {
                            selection = r;
                            ClampCornerRadius();
                            UpdateSelectionBase();
                        }
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }

                    if (drag_mode == DragMode::MoveAnnotation) {
                        const PointF local = ScreenToSelectionLocal(sx, sy);
                        doc.MoveObject(active_annot_id, local.x - move_annot_last_local.x, local.y - move_annot_last_local.y, false);
                        move_annot_last_local = local;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }

                    if (drag_mode == DragMode::EraseAnnotation) {
                        const PointF local = ScreenToSelectionLocal(sx, sy);
                        const int64_t hit = doc.HitTest(local, 10.0f);
                        if (hit > 0) {
                            doc.RemoveObject(static_cast<uint64_t>(hit));
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        return 0;
                    }

                    if (drag_mode == DragMode::AnnotateDraw) {
                        if (auto* obj = preview_doc.FindById(active_annot_id)) {
                            const PointF local = ScreenToSelectionLocal(sx, sy);
                            if (obj->tool == AnnotationTool::Pen || obj->tool == AnnotationTool::Highlighter) {
                                if (obj->points.empty() || Dist2(obj->points.back(), local) >= 4.0f) {
                                    obj->points.push_back(local);
                                }
                            } else if (obj->points.size() >= 2) {
                                obj->points[1] = local;
                            }
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        return 0;
                    }
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                if (GetCapture() == hwnd) {
                    ReleaseCapture();
                }

                if (phase == Phase::FreeformDrawing && freeform_dragging) {
                    freeform_dragging = false;
                    if (freeform_points.size() >= 8) {
                        selection = ComputePolygonBounds(freeform_points).intersected(virtual_bounds);
                        if (selection.width() >= kMinSelectionSize && selection.height() >= kMinSelectionSize) {
                            UpdateSelectionBase();
                            phase = Phase::Editing;
                        }
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                if (phase == Phase::Selecting && drag_mode == DragMode::NewSelection) {
                    drag_mode = DragMode::None;
                    if (!hover_candidate.bounds.empty()) {
                        selection = hover_candidate.bounds.intersected(virtual_bounds);
                        ClampCornerRadius();
                        UpdateSelectionBase();
                        phase = Phase::Editing;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }

                if (phase == Phase::DraggingSelection && drag_mode == DragMode::NewSelection) {
                    drag_mode = DragMode::None;
                    if (selection.width() >= kMinSelectionSize && selection.height() >= kMinSelectionSize) {
                        ClampCornerRadius();
                        UpdateSelectionBase();
                        phase = Phase::Editing;
                    } else {
                        selection = {};
                        phase = Phase::Selecting;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                if (phase == Phase::Editing && drag_mode == DragMode::AnnotateDraw) {
                    if (const auto* obj = preview_doc.FindById(active_annot_id)) {
                        AnnotationObject final_obj = *obj;
                        final_obj.id = 0; // Ensure main document assigns a unique ID.
                        bool valid = !final_obj.points.empty();
                        if (valid && final_obj.points.size() >= 2 &&
                            final_obj.tool != AnnotationTool::Pen &&
                            final_obj.tool != AnnotationTool::Highlighter) {
                            valid = Dist2(final_obj.points[0], final_obj.points[1]) >= 4.0f;
                        }
                        if (valid) {
                            const uint64_t new_id = doc.AddObject(std::move(final_obj));
                            doc.Select(new_id);
                        }
                    }
                    preview_doc.Clear();
                    active_annot_id = 0;
                }

                drag_mode = DragMode::None;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            case WM_KEYUP: {
                if (wparam == VK_SHIFT && shift_solo_candidate) {
                    shift_solo_candidate = false;
                    color_hex_mode = !color_hex_mode;
                    ShowToast(color_hex_mode ? L"取色格式: HEX" : L"取色格式: RGB", 900);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            case WM_KEYDOWN: {
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

                if (wparam == VK_SHIFT) {
                    if (!ctrl && ((lparam & (1 << 30)) == 0)) {
                        shift_solo_candidate = true;
                    }
                    return 0;
                }
                shift_solo_candidate = false;

                if (wparam == VK_ESCAPE) {
                    CancelOverlay();
                    return 0;
                }

                if (wparam == VK_RETURN) {
                    if (phase == Phase::FreeformDrawing && freeform_points.size() >= 3) {
                        selection = ComputePolygonBounds(freeform_points).intersected(virtual_bounds);
                        if (!selection.empty()) {
                            UpdateSelectionBase();
                            phase = Phase::Editing;
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        return 0;
                    }
                    if (phase == Phase::Editing && !selection.empty()) {
                        CompleteCaptureAction(CaptureAction::Copy);
                    }
                    return 0;
                }

                if (wparam == VK_TAB && phase == Phase::Selecting) {
                    if (shift) {
                        detector.StepParent(hover_candidate);
                    } else {
                        detector.StepChild(cursor_screen.x, cursor_screen.y, hover_candidate);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                // Arrow-key nudging (1px / Shift+Arrow 10px)
                if (wparam == VK_LEFT || wparam == VK_RIGHT || wparam == VK_UP || wparam == VK_DOWN) {
                    const int32_t step = shift ? 10 : 1;
                    int32_t dx = 0;
                    int32_t dy = 0;
                    if (wparam == VK_LEFT) dx = -step;
                    if (wparam == VK_RIGHT) dx = step;
                    if (wparam == VK_UP) dy = -step;
                    if (wparam == VK_DOWN) dy = step;

                    if (phase == Phase::Editing && !selection.empty()) {
                        if (doc.SelectedId() != 0) {
                            doc.MoveObject(doc.SelectedId(), static_cast<float>(dx), static_cast<float>(dy), true);
                        } else {
                            RectI moved{selection.left + dx, selection.top + dy, selection.right + dx, selection.bottom + dy};
                            selection = ClampRectToBounds(moved, virtual_bounds);
                            UpdateSelectionBase();
                        }
                        InvalidateRect(hwnd, nullptr, FALSE);
                    } else {
                        cursor_screen.x = std::clamp(cursor_screen.x + dx, virtual_bounds.left, virtual_bounds.right - 1);
                        cursor_screen.y = std::clamp(cursor_screen.y + dy, virtual_bounds.top, virtual_bounds.bottom - 1);
                        SetCursorPos(cursor_screen.x, cursor_screen.y);
                        detector.HitTest(cursor_screen.x, cursor_screen.y, hover_candidate);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }

                if (ctrl && shift && wparam == 'S' && phase == Phase::Editing) {
                    HandleQuickSave();
                    return 0;
                }
                if (ctrl && !shift && wparam == 'S' && phase == Phase::Editing) {
                    HandleSaveDialog();
                    return 0;
                }
                if (ctrl && wparam == 'C' && phase == Phase::Editing) {
                    CompleteCaptureAction(CaptureAction::Copy);
                    return 0;
                }
                if (ctrl && wparam == 'T' && phase == Phase::Editing) {
                    CompleteCaptureAction(CaptureAction::Pin);
                    return 0;
                }
                if (ctrl && shift && wparam == 'Z' && phase == Phase::Editing) {
                    doc.Redo();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ctrl && wparam == 'Z' && phase == Phase::Editing) {
                    doc.Undo();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (ctrl && wparam == 'Y' && phase == Phase::Editing) {
                    doc.Redo();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (shift && !ctrl && wparam == 'Q') {
                    ToggleBeautify();
                    return 0;
                }
                if (shift && !ctrl && wparam == 'C' && phase == Phase::Editing) {
                    CompleteCaptureAction(CaptureAction::Ocr);
                    return 0;
                }
                if (!ctrl && !shift && wparam == 'C') {
                    const ColorRgba col = SamplePixelAtScreen(cursor_screen.x, cursor_screen.y);
                    const std::wstring text = color_hex_mode ? FormatColorHex(col) : FormatColorRgb(col);
                    Clipboard::WriteText(overlay_hwnd, text);
                    ShowToast(L"已复制色值 " + text, 1300);
                    return 0;
                }
                if (!ctrl && !shift && wparam == 'R') {
                    ToggleRoundedCornerMode();
                    return 0;
                }
                if (!ctrl && !shift && wparam == 'F' && (phase == Phase::Selecting || phase == Phase::FreeformDrawing)) {
                    freeform_mode = !freeform_mode;
                    freeform_points.clear();
                    phase = freeform_mode ? Phase::FreeformDrawing : Phase::Selecting;
                    ShowToast(freeform_mode ? L"自由套索模式: 拖动绘制闭合区域" : L"矩形/智能窗口模式");
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if ((wparam == VK_DELETE || wparam == VK_BACK) && phase == Phase::Editing) {
                    if (doc.DeleteSelected()) {
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
                return 0;
            }

            case WM_DESTROY:
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    LRESULT OnDelayHudMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        switch (msg) {
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT rc{};
                GetClientRect(hwnd, &rc);

                const float s = std::clamp(MonitorManager::PrimaryMonitor().scale(), 1.0f, 3.0f);
                BrushGuard bg(CreateSolidBrush(RGB(24, 26, 32)));
                FillRect(hdc, &rc, bg.get());

                PenGuard border(CreatePen(PS_SOLID, std::max(2, static_cast<int>(std::lround(2.0f * s))), RGB(59, 130, 246)));
                HGDIOBJ old_pen = SelectObject(hdc, border.get());
                HGDIOBJ old_br = SelectObject(hdc, GetStockObject(NULL_BRUSH));
                const int rr = static_cast<int>(std::lround(18.0f * s));
                RoundRect(hdc, 1, 1, rc.right - 1, rc.bottom - 1, rr, rr);
                SelectObject(hdc, old_br);
                SelectObject(hdc, old_pen);

                SetBkMode(hdc, TRANSPARENT);
                FontGuard big_font(CreateFontW(
                    -static_cast<int>(std::lround(40.0f * s)), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI"));
                HGDIOBJ old_font = SelectObject(hdc, big_font.get());
                SetTextColor(hdc, RGB(96, 165, 250));
                wchar_t num[16]{};
                swprintf_s(num, L"%d", std::max(1, delay_remaining));
                RECT num_rc{0, static_cast<LONG>(std::lround(6.0f * s)), rc.right, rc.bottom - static_cast<LONG>(std::lround(24.0f * s))};
                DrawTextW(hdc, num, -1, &num_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                FontGuard sub_font(CreateFontW(
                    -static_cast<int>(std::lround(13.0f * s)), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI"));
                SelectObject(hdc, sub_font.get());
                SetTextColor(hdc, RGB(156, 163, 175));
                RECT sub_rc{0, rc.bottom - static_cast<LONG>(std::lround(28.0f * s)), rc.right, rc.bottom - static_cast<LONG>(std::lround(6.0f * s))};
                DrawTextW(hdc, L"延时截图中 · Esc 取消", -1, &sub_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                SelectObject(hdc, old_font);

                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_KEYDOWN:
                if (wparam == VK_ESCAPE) {
                    CancelOverlay();
                }
                return 0;

            case WM_TIMER:
                if (wparam == kTimerDelay) {
                    --delay_remaining;
                    if (delay_remaining <= 0) {
                        KillTimer(hwnd, kTimerDelay);
                        delay_hwnd = nullptr;
                        DestroyWindow(hwnd);
                        DwmFlush();
                        Sleep(40);
                        StartOverlayNow();
                    } else {
                        InvalidateRect(hwnd, nullptr, TRUE);
                    }
                }
                return 0;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    static LRESULT CALLBACK OverlayWndProcStatic(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        Impl* impl = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
            impl = reinterpret_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl));
        } else {
            impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (impl) {
            return impl->OnOverlayMessage(hwnd, msg, wparam, lparam);
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    static LRESULT CALLBACK DelayHudWndProcStatic(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        Impl* impl = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
            impl = reinterpret_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl));
        } else {
            impl = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (impl) {
            return impl->OnDelayHudMessage(hwnd, msg, wparam, lparam);
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
};

CaptureOverlayController::CaptureOverlayController() : impl_(std::make_unique<Impl>()) {}
CaptureOverlayController::~CaptureOverlayController() = default;

void CaptureOverlayController::SetCallback(CaptureCompleteCallback cb) {
    impl_->callback = std::move(cb);
}

bool CaptureOverlayController::Start(HWND owner_hwnd, const CaptureOverlayOptions& options) {
    if (impl_->active) {
        impl_->CleanupInternal();
    }

    impl_->owner_hwnd = owner_hwnd;
    impl_->options = options;
    impl_->rounded_corner_mode = options.rounded_corner_mode;
    impl_->corner_radius = options.corner_radius > 0.0f ? options.corner_radius : 12.0f;
    impl_->freeform_mode = options.freeform_mode;
    impl_->beautify = options.beautify_defaults;
    impl_->active = true;

    if (options.delay_seconds > 0) {
        impl_->StartDelayHud(options.delay_seconds);
    } else {
        impl_->StartOverlayNow();
    }

    return impl_->active;
}

void CaptureOverlayController::Cancel() {
    impl_->CancelOverlay();
}

bool CaptureOverlayController::IsActive() const {
    return impl_->active;
}

} // namespace snappin
