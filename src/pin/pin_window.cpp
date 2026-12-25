#include "pin_window.h"

#include <commdlg.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwchar>

#include "snappin/common.h"

namespace snappin::pin_detail {

namespace {

constexpr wchar_t kPinClassName[] = L"SnapPin_PinWindow";
constexpr wchar_t kPinToolbarClassName[] = L"SnapPin_PinAnnotateToolbar";

enum MenuCmd : UINT {
    ID_COPY = 1001,
    ID_SAVE_PNG,
    ID_FILE_OPEN,
    ID_FILE_REVEAL,
    ID_FILE_COPY_FILES,
    ID_TEXT_TOGGLE_THEME,
    ID_OCR,
    ID_ANNOTATE_INLINE,
    ID_ANNOTATE_CALLBACK,
    ID_ROTATE_CW,
    ID_FLIP_H,
    ID_FLIP_V,
    ID_RESET_VIEW,
    ID_TOGGLE_ROUNDED,
    ID_TOGGLE_SHADOW,
    ID_TOGGLE_CLICK_THROUGH,
    ID_HIDE_OTHERS,
    ID_SHOW_ALL,
    ID_RESTORE_LAST,
    ID_CLOSE,
    ID_CLOSE_ALL,
};

constexpr float kMinZoom = 0.05f;
constexpr float kMaxZoom = 5.0f;
constexpr float kMinOpacity = 0.10f;
constexpr float kMaxOpacity = 1.00f;

int32_t ToolbarLogicalWidth() noexcept {
    // 10 tools * 28 + 9*2 + 7 + 5 colors * 20 + 4*2 + 24 + 2 + 7 + 4 actions * 28 + 3*2 + 12 = 576
    return 578;
}

int32_t ToolbarLogicalHeight() noexcept {
    return 38;
}

} // namespace

bool PinWindow::RegisterWindowClasses() {
    static bool registered = false;
    if (registered) return true;

    const HINSTANCE hinst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = &PinWindow::StaticWndProc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kPinClassName;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Logger::Error("PinWindow: RegisterClassExW(pin) failed");
        return false;
    }

    WNDCLASSEXW tc{};
    tc.cbSize = sizeof(tc);
    tc.lpfnWndProc = &PinWindow::StaticToolbarWndProc;
    tc.hInstance = hinst;
    tc.hCursor = LoadCursorW(nullptr, IDC_HAND);
    tc.lpszClassName = kPinToolbarClassName;
    if (RegisterClassExW(&tc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        Logger::Error("PinWindow: RegisterClassExW(toolbar) failed");
        return false;
    }

    registered = true;
    return true;
}

PinWindow::PinWindow(
    uint64_t id,
    const PinPayload& payload,
    PinWindowManager* manager,
    PinRenderer* renderer,
    PinHostCallbacks callbacks)
    : id_(id),
      kind_(payload.kind),
      original_payload_(payload),
      manager_(manager),
      renderer_(renderer),
      callbacks_(std::move(callbacks)),
      base_image_(payload.image),
      text_(payload.text),
      files_(payload.files),
      opacity_(std::clamp(payload.initial_opacity, kMinOpacity, kMaxOpacity)),
      rounded_corners_(payload.initial_rounded),
      corner_radius_logical_(payload.corner_radius > 0.0f ? payload.corner_radius : 12.0f) {
    if (kind_ == PinKind::File && renderer_ != nullptr) {
        renderer_->ExtractFileCardInfo(files_, file_info_);
    }
}

PinWindow::~PinWindow() {
    DestroyHwnd();
}

uint8_t PinWindow::OpacityByte() const noexcept {
    return static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::round(opacity_ * 255.0f)), 25, 255));
}

RectI PinWindow::GetContentScreenRect() const noexcept {
    return RectI{
        content_screen_x_,
        content_screen_y_,
        content_screen_x_ + content_w_,
        content_screen_y_ + content_h_
    };
}

PinWindowInfo PinWindow::GetInfo() const noexcept {
    PinWindowInfo info;
    info.id = id_;
    info.kind = kind_;
    info.hwnd = hwnd_;
    info.bounds = GetContentScreenRect();
    info.opacity = opacity_;
    info.zoom = zoom_;
    info.click_through = click_through_;
    info.visible = visible_;
    return info;
}

void PinWindow::ClampInitialPlacement(int32_t cascade_index) {
    const RectI& init_rc = original_payload_.initial_screen_rect;
    if (!init_rc.empty()) {
        content_screen_x_ = init_rc.left;
        content_screen_y_ = init_rc.top;
        const MonitorInfo mon = MonitorManager::MonitorFromRect(init_rc);
        dpi_scale_ = mon.scale();
        if (kind_ == PinKind::Image && !base_image_.empty() && init_rc.width() > 0 && init_rc.height() > 0) {
            const float zx = static_cast<float>(init_rc.width()) / static_cast<float>(base_image_.width);
            if (std::fabs(zx - 1.0f) > 0.05f) {
                zoom_ = std::clamp(zx, kMinZoom, kMaxZoom);
            }
        }
        return;
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    const MonitorInfo mon = MonitorManager::MonitorFromPoint(cursor.x, cursor.y);
    dpi_scale_ = mon.scale();

    const int32_t offset = (cascade_index % 8) * static_cast<int32_t>(std::round(24.0f * dpi_scale_));
    content_screen_x_ = cursor.x + 12 + offset;
    content_screen_y_ = cursor.y + 12 + offset;

    // Ensure initial position stays inside monitor work area once content size is known.
    const int32_t max_x = mon.work_area.right - std::max(content_w_, 80);
    const int32_t max_y = mon.work_area.bottom - std::max(content_h_, 60);
    if (content_screen_x_ > max_x) {
        content_screen_x_ = std::max(mon.work_area.left, max_x);
    }
    if (content_screen_y_ > max_y) {
        content_screen_y_ = std::max(mon.work_area.top, max_y);
    }
    if (content_screen_x_ < mon.work_area.left) content_screen_x_ = mon.work_area.left;
    if (content_screen_y_ < mon.work_area.top) content_screen_y_ = mon.work_area.top;
}

bool PinWindow::Create(int32_t cascade_index) {
    if (!RegisterWindowClasses() || renderer_ == nullptr) return false;
    if (kind_ == PinKind::Image && base_image_.empty()) return false;

    POINT cursor{};
    GetCursorPos(&cursor);
    const MonitorInfo init_mon = !original_payload_.initial_screen_rect.empty()
        ? MonitorManager::MonitorFromRect(original_payload_.initial_screen_rect)
        : MonitorManager::MonitorFromPoint(cursor.x, cursor.y);
    dpi_scale_ = init_mon.scale();

    const DWORD ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED;
    const DWORD style = WS_POPUP;

    const std::wstring title = original_payload_.title.empty() ? L"SnapPin 贴图" : original_payload_.title;

    hwnd_ = CreateWindowExW(
        ex_style,
        kPinClassName,
        title.c_str(),
        style,
        0, 0, 100, 100,
        nullptr,
        nullptr,
        GetModuleHandleW(nullptr),
        this);
    if (hwnd_ == nullptr) {
        Logger::Error("PinWindow: CreateWindowExW failed");
        return false;
    }

    const uint32_t win_dpi = MonitorManager::GetDpiForWindow(hwnd_);
    if (win_dpi > 0) {
        dpi_scale_ = MonitorManager::ScaleForDpi(win_dpi);
    }

    RenderAndPresent(false);
    ClampInitialPlacement(cascade_index);
    MoveAndFadeLayeredWindow(
        hwnd_,
        content_screen_x_ - shadow_pad_,
        content_screen_y_ - shadow_pad_,
        OpacityByte());

    visible_ = true;
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    return true;
}

void PinWindow::DestroyHwnd() noexcept {
    DestroyToolbarWindow();
    if (hwnd_ != nullptr) {
        KillTimer(hwnd_, kTimerHudFade);
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
    base_image_.ClearAll();
    annotate_base_snapshot_.ClearAll();
    file_info_.icon.ClearAll();
    annotation_doc_.Clear();
}

bool PinWindow::UpdateImage(const BgraImage& new_image) {
    if (new_image.empty() || hwnd_ == nullptr) return false;
    if (annotating_) {
        ExitInlineAnnotation(false);
    }
    kind_ = PinKind::Image;
    base_image_ = new_image.Clone();
    original_payload_.kind = PinKind::Image;
    original_payload_.image = new_image.Clone();
    transform_ = ImageTransform{};
    RenderAndPresent(false);
    return true;
}

void PinWindow::SetClickThrough(bool enabled) {
    if (click_through_ == enabled || hwnd_ == nullptr) return;
    click_through_ = enabled;
    if (click_through_ && annotating_) {
        ExitInlineAnnotation(false);
    }
    LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (click_through_) {
        ex |= WS_EX_TRANSPARENT;
    } else {
        ex &= ~WS_EX_TRANSPARENT;
    }
    SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
    ShowHud(click_through_ ? L"已开启鼠标穿透" : L"已关闭鼠标穿透");
}

void PinWindow::SetVisible(bool show) {
    visible_ = show;
    if (hwnd_ == nullptr) return;
    if (!show && toolbar_hwnd_ != nullptr) {
        ShowWindow(toolbar_hwnd_, SW_HIDE);
    }
    ShowWindow(hwnd_, show ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (show && annotating_ && toolbar_hwnd_ != nullptr) {
        ShowWindow(toolbar_hwnd_, SW_SHOWNOACTIVATE);
        RepositionToolbarWindow();
    }
}

BgraImage PinWindow::ExportCurrentImage() const {
    if (annotating_ && !annotate_base_snapshot_.empty()) {
        BgraImage flat;
        if (annotation_renderer_.RenderToImage(annotate_base_snapshot_, annotation_doc_, flat)) {
            return flat;
        }
        return annotate_base_snapshot_.Clone();
    }
    if (kind_ == PinKind::Image) {
        if (base_image_.empty()) return {};
        BgraImage img = TransformImage(base_image_, transform_);
        if (rounded_corners_) {
            BgraImage clipped;
            if (ImageBeautifier::ApplyRoundedCorners(img, corner_radius_logical_ * dpi_scale_, clipped)) {
                return clipped;
            }
        }
        return img;
    }
    if (renderer_ == nullptr) return {};

    PinRenderOptions opts;
    opts.zoom = 1.0f;
    opts.dpi_scale = dpi_scale_;
    opts.rounded_corners = rounded_corners_;
    opts.corner_radius_logical = corner_radius_logical_;
    opts.shadow_enabled = false;
    opts.dark_theme = dark_theme_;
    opts.transform = transform_;

    PinRenderOutput out;
    bool ok = false;
    if (kind_ == PinKind::Text) {
        ok = renderer_->RenderTextCard(text_, opts, out, false);
    } else if (kind_ == PinKind::File) {
        ok = renderer_->RenderFileCard(file_info_, opts, out, false);
    }
    return ok ? out.canvas : BgraImage{};
}

void PinWindow::RenderAndPresent(bool reposition_only, const ZoomAnchor* zoom_anchor) {
    if (hwnd_ == nullptr || renderer_ == nullptr) return;
    if (reposition_only) {
        MoveAndFadeLayeredWindow(
            hwnd_,
            content_screen_x_ - shadow_pad_,
            content_screen_y_ - shadow_pad_,
            OpacityByte());
        if (annotating_) {
            RepositionToolbarWindow();
        }
        return;
    }

    PinRenderOptions opts;
    opts.zoom = zoom_;
    opts.dpi_scale = dpi_scale_;
    opts.rounded_corners = rounded_corners_;
    opts.corner_radius_logical = corner_radius_logical_;
    opts.shadow_enabled = shadow_enabled_;
    opts.dark_theme = dark_theme_;
    opts.hovered = hovered_;
    opts.annotating = annotating_;
    opts.transform = annotating_ ? ImageTransform{} : transform_;
    opts.hud_text = hud_text_;
    opts.annotation_doc = annotating_ ? &annotation_doc_ : nullptr;
    opts.annotation_base = annotating_ ? &annotate_base_snapshot_ : nullptr;

    PinRenderOutput frame;
    bool ok = false;
    if (annotating_ && !annotate_base_snapshot_.empty()) {
        ok = renderer_->RenderImagePin(annotate_base_snapshot_, opts, frame);
    } else if (kind_ == PinKind::Image) {
        ok = renderer_->RenderImagePin(base_image_, opts, frame);
    } else if (kind_ == PinKind::Text) {
        ok = renderer_->RenderTextCard(text_, opts, frame, true);
    } else if (kind_ == PinKind::File) {
        ok = renderer_->RenderFileCard(file_info_, opts, frame, true);
    }

    if (!ok || frame.canvas.empty()) return;

    content_w_ = frame.content_w;
    content_h_ = frame.content_h;
    shadow_pad_ = frame.shadow_pad;

    if (zoom_anchor != nullptr) {
        content_screen_x_ = zoom_anchor->anchor_x - static_cast<int32_t>(std::round(zoom_anchor->rel_x * static_cast<float>(content_w_)));
        content_screen_y_ = zoom_anchor->anchor_y - static_cast<int32_t>(std::round(zoom_anchor->rel_y * static_cast<float>(content_h_)));
    }

    PresentLayeredWindow(
        hwnd_,
        content_screen_x_ - shadow_pad_,
        content_screen_y_ - shadow_pad_,
        frame.canvas,
        OpacityByte());

    if (annotating_) {
        RepositionToolbarWindow();
    }
}

void PinWindow::ShowHud(const std::wstring& text) {
    hud_text_ = text;
    RenderAndPresent(false);
    if (hwnd_ != nullptr) {
        SetTimer(hwnd_, kTimerHudFade, 850, nullptr);
    }
}

void PinWindow::RotateCw() {
    if (annotating_) return;
    transform_.rotation_deg = (transform_.rotation_deg + 90) % 360;
    const int32_t cx = content_screen_x_ + content_w_ / 2;
    const int32_t cy = content_screen_y_ + content_h_ / 2;
    content_screen_x_ = cx - content_h_ / 2;
    content_screen_y_ = cy - content_w_ / 2;
    ShowHud(L"旋转 " + std::to_wstring(transform_.rotation_deg) + L"°");
}

void PinWindow::FlipHorizontal() {
    if (annotating_) return;
    transform_.flip_h = !transform_.flip_h;
    ShowHud(transform_.flip_h ? L"已水平翻转" : L"取消水平翻转");
}

void PinWindow::FlipVertical() {
    if (annotating_) return;
    transform_.flip_v = !transform_.flip_v;
    ShowHud(transform_.flip_v ? L"已垂直翻转" : L"取消垂直翻转");
}

void PinWindow::ResetView() {
    if (annotating_) return;
    const int32_t cx = content_screen_x_ + content_w_ / 2;
    const int32_t cy = content_screen_y_ + content_h_ / 2;
    zoom_ = 1.0f;
    opacity_ = 1.0f;
    transform_ = ImageTransform{};
    RenderAndPresent(false);
    content_screen_x_ = cx - content_w_ / 2;
    content_screen_y_ = cy - content_h_ / 2;
    ShowHud(L"已重置 100%");
}

void PinWindow::ToggleRounded() {
    rounded_corners_ = !rounded_corners_;
    ShowHud(rounded_corners_ ? L"已开启圆角" : L"已关闭圆角");
}

void PinWindow::ToggleShadow() {
    shadow_enabled_ = !shadow_enabled_;
    ShowHud(shadow_enabled_ ? L"已开启阴影" : L"已关闭阴影");
}

void PinWindow::ToggleDarkTheme() {
    dark_theme_ = !dark_theme_;
    ShowHud(dark_theme_ ? L"深色卡片" : L"浅色卡片");
}

void PinWindow::ZoomAtScreenPoint(float new_zoom, POINT screen_pt) {
    const float clamped = std::clamp(new_zoom, kMinZoom, kMaxZoom);
    if (std::fabs(clamped - zoom_) < 0.001f) return;

    float rel_x = 0.5f;
    float rel_y = 0.5f;
    if (content_w_ > 0 && content_h_ > 0 &&
        screen_pt.x >= content_screen_x_ && screen_pt.x <= content_screen_x_ + content_w_ &&
        screen_pt.y >= content_screen_y_ && screen_pt.y <= content_screen_y_ + content_h_) {
        rel_x = static_cast<float>(screen_pt.x - content_screen_x_) / static_cast<float>(content_w_);
        rel_y = static_cast<float>(screen_pt.y - content_screen_y_) / static_cast<float>(content_h_);
    }

    ZoomAnchor anchor;
    anchor.rel_x = rel_x;
    anchor.rel_y = rel_y;
    anchor.anchor_x = content_screen_x_ + static_cast<int32_t>(std::round(rel_x * static_cast<float>(content_w_)));
    anchor.anchor_y = content_screen_y_ + static_cast<int32_t>(std::round(rel_y * static_cast<float>(content_h_)));

    zoom_ = clamped;
    hud_text_ = std::to_wstring(static_cast<int32_t>(std::round(zoom_ * 100.0f))) + L"%";
    // Compute anchored content_screen_x_/y_ before the single UpdateLayeredWindow call (no 1-frame jump).
    RenderAndPresent(false, &anchor);
    SetTimer(hwnd_, kTimerHudFade, 850, nullptr);
}

void PinWindow::AdjustOpacity(float delta) {
    const float next = std::clamp(opacity_ + delta, kMinOpacity, kMaxOpacity);
    if (std::fabs(next - opacity_) < 0.001f) return;
    opacity_ = next;
    const int32_t pct = static_cast<int32_t>(std::round(opacity_ * 100.0f));
    ShowHud(L"透明度 " + std::to_wstring(pct) + L"%");
}

void PinWindow::Nudge(int32_t dx, int32_t dy) {
    content_screen_x_ += dx;
    content_screen_y_ += dy;
    RenderAndPresent(true);
}

void PinWindow::CopyPrimary() {
    if (kind_ == PinKind::Text && !annotating_) {
        if (Clipboard::WriteText(hwnd_, text_)) {
            ShowHud(L"已复制文本");
        }
        return;
    }
    if (kind_ == PinKind::File && !annotating_) {
        std::wstring joined;
        for (size_t i = 0; i < files_.size(); ++i) {
            if (i > 0) joined += L"\r\n";
            joined += files_[i];
        }
        if (Clipboard::WriteText(hwnd_, joined)) {
            ShowHud(L"已复制路径");
        }
        return;
    }
    const BgraImage img = ExportCurrentImage();
    if (!img.empty() && Clipboard::WriteImage(hwnd_, img, true)) {
        ShowHud(L"已复制图片");
    }
}

void PinWindow::SaveAsPng() {
    const BgraImage img = ExportCurrentImage();
    if (img.empty()) return;

    std::wstring default_name = PathUtil::GenerateTimestampFileName(L"SnapPin_Pin", L"png");
    std::wstring initial_dir = ConfigStore::GetDefaultSaveDir();
    wchar_t file_buf[MAX_PATH * 2]{};
    wcsncpy_s(file_buf, default_name.c_str(), _TRUNCATE);

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = L"PNG 图片 (*.png)\0*.png\0JPEG 图片 (*.jpg;*.jpeg)\0*.jpg;*.jpeg\0BMP 图片 (*.bmp)\0*.bmp\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file_buf));
    ofn.lpstrInitialDir = initial_dir.empty() ? nullptr : initial_dir.c_str();
    ofn.lpstrDefExt = L"png";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetSaveFileNameW(&ofn)) {
        std::wstring err;
        if (WicIo::SaveImage(img, file_buf, WicIo::ImageFormat::Auto, 92, &err)) {
            ShowHud(L"已保存");
        } else {
            ShowHud(L"保存失败");
            Logger::Error("PinWindow: SaveAsPng failed: " + PathUtil::WideToUtf8(err));
        }
    }
}

void PinWindow::OpenFirstFile() {
    if (files_.empty()) return;
    ShellExecuteW(hwnd_, L"open", files_[0].c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void PinWindow::RevealFirstFile() {
    if (files_.empty()) return;
    const std::wstring params = L"/select,\"" + files_[0] + L"\"";
    ShellExecuteW(hwnd_, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
}

void PinWindow::HandleSpaceAnnotate() {
    if (annotating_) {
        ExitInlineAnnotation(true);
        return;
    }
    if (callbacks_.has_annotate_cb && callbacks_.has_annotate_cb()) {
        const BgraImage img = ExportCurrentImage();
        if (callbacks_.invoke_annotate_cb) {
            callbacks_.invoke_annotate_cb(id_, img);
        }
    } else {
        EnterInlineAnnotation();
    }
}

void PinWindow::EnterInlineAnnotation() {
    if (annotating_ || click_through_) return;
    annotate_base_snapshot_ = ExportCurrentImage();
    if (annotate_base_snapshot_.empty()) return;

    annotation_doc_.Clear();
    annotation_doc_.ResetNumberCounter(1);
    drawing_obj_id_ = 0;
    is_drawing_ = false;
    annotating_ = true;
    toolbar_hover_index_ = -1;

    CreateToolbarWindow();
    ShowHud(L"标注模式：Enter 应用 / Esc 取消");
}

void PinWindow::ExitInlineAnnotation(bool commit) {
    if (!annotating_) return;
    DestroyToolbarWindow();
    annotating_ = false;
    is_drawing_ = false;
    drawing_obj_id_ = 0;

    if (commit && !annotate_base_snapshot_.empty() && annotation_doc_.Count() > 0) {
        BgraImage flattened;
        if (annotation_renderer_.RenderToImage(annotate_base_snapshot_, annotation_doc_, flattened)) {
            kind_ = PinKind::Image;
            base_image_ = std::move(flattened);
            original_payload_.kind = PinKind::Image;
            original_payload_.image = base_image_.Clone();
            transform_ = ImageTransform{};
            rounded_corners_ = false; // Already baked into snapshot if originally rounded
        }
    }

    annotation_doc_.Clear();
    annotate_base_snapshot_.ClearAll();
    RenderAndPresent(false);
    if (commit) {
        ShowHud(L"已应用标注");
    }
}

void PinWindow::CreateToolbarWindow() {
    DestroyToolbarWindow();
    const int32_t w = static_cast<int32_t>(std::round(static_cast<float>(ToolbarLogicalWidth()) * dpi_scale_));
    const int32_t h = static_cast<int32_t>(std::round(static_cast<float>(ToolbarLogicalHeight()) * dpi_scale_));

    toolbar_hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE,
        kPinToolbarClassName,
        L"",
        WS_POPUP,
        0, 0, w, h,
        hwnd_,
        nullptr,
        GetModuleHandleW(nullptr),
        this);
    if (toolbar_hwnd_ == nullptr) return;

    RenderToolbarWindow();
    RepositionToolbarWindow();
    ShowWindow(toolbar_hwnd_, SW_SHOWNOACTIVATE);
}

void PinWindow::DestroyToolbarWindow() noexcept {
    if (toolbar_hwnd_ != nullptr) {
        HWND h = toolbar_hwnd_;
        toolbar_hwnd_ = nullptr;
        DestroyWindow(h);
    }
}

void PinWindow::RepositionToolbarWindow() {
    if (toolbar_hwnd_ == nullptr) return;
    const int32_t tw = static_cast<int32_t>(std::round(static_cast<float>(ToolbarLogicalWidth()) * dpi_scale_));
    const int32_t th = static_cast<int32_t>(std::round(static_cast<float>(ToolbarLogicalHeight()) * dpi_scale_));
    const int32_t gap = static_cast<int32_t>(std::round(8.0f * dpi_scale_));

    const MonitorInfo mon = MonitorManager::MonitorFromRect(GetContentScreenRect());
    int32_t x = content_screen_x_ + (content_w_ - tw) / 2;
    int32_t y = content_screen_y_ + content_h_ + gap;

    if (y + th > mon.work_area.bottom) {
        y = content_screen_y_ - th - gap;
    }
    if (y < mon.work_area.top) {
        y = mon.work_area.top + 4;
    }
    x = std::clamp(x, mon.work_area.left + 4, std::max(mon.work_area.left + 4, mon.work_area.right - tw - 4));

    SetWindowPos(toolbar_hwnd_, HWND_TOPMOST, x, y, tw, th, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    RenderToolbarWindow();
}

void PinWindow::RenderToolbarWindow() {
    if (toolbar_hwnd_ == nullptr || renderer_ == nullptr) return;
    RECT rc{};
    GetWindowRect(toolbar_hwnd_, &rc);
    const int32_t w = static_cast<int32_t>(std::round(static_cast<float>(ToolbarLogicalWidth()) * dpi_scale_));
    const int32_t h = static_cast<int32_t>(std::round(static_cast<float>(ToolbarLogicalHeight()) * dpi_scale_));
    BgraImage canvas;
    if (renderer_->RenderAnnotationToolbar(
            w, h, dpi_scale_,
            active_tool_, active_color_, active_stroke_width_,
            annotation_doc_.CanUndo(), annotation_doc_.CanRedo(),
            toolbar_hover_index_,
            canvas)) {
        PresentLayeredWindow(toolbar_hwnd_, rc.left, rc.top, canvas, 255);
    }
}

int32_t PinWindow::HitTestToolbar(int32_t lx, int32_t ly) const {
    const float s = std::max(0.5f, dpi_scale_);
    const float h = static_cast<float>(ToolbarLogicalHeight()) * s;
    const float btn_w = 28.0f * s;
    const float btn_h = 28.0f * s;
    const float gap = 2.0f * s;
    const float y0 = (h - btn_h) * 0.5f;
    if (static_cast<float>(ly) < y0 || static_cast<float>(ly) > y0 + btn_h) return -1;

    float x = 6.0f * s;
    const float fx = static_cast<float>(lx);
    for (int32_t i = 0; i < 10; ++i) {
        if (fx >= x && fx <= x + btn_w) return i;
        x += btn_w + gap;
    }
    x += 7.0f * s;
    const float c_sz = 20.0f * s;
    for (int32_t i = 10; i < 15; ++i) {
        if (fx >= x && fx <= x + c_sz) return i;
        x += c_sz + gap;
    }
    if (fx >= x && fx <= x + 24.0f * s) return 15;
    x += 24.0f * s + gap + 7.0f * s;
    for (int32_t i = 16; i < 20; ++i) {
        if (fx >= x && fx <= x + btn_w) return i;
        x += btn_w + gap;
    }
    return -1;
}

void PinWindow::HandleToolbarClick(int32_t idx) {
    static constexpr AnnotationTool kTools[10] = {
        AnnotationTool::Rect,
        AnnotationTool::Ellipse,
        AnnotationTool::Arrow,
        AnnotationTool::Line,
        AnnotationTool::Pen,
        AnnotationTool::Highlighter,
        AnnotationTool::Number,
        AnnotationTool::Mosaic,
        AnnotationTool::Blur,
        AnnotationTool::Eraser,
    };
    static constexpr ColorRgba kColors[5] = {
        {239, 68, 68, 255},
        {245, 158, 11, 255},
        {16, 185, 129, 255},
        {59, 130, 246, 255},
        {255, 255, 255, 255},
    };

    if (idx >= 0 && idx < 10) {
        active_tool_ = kTools[idx];
        RenderToolbarWindow();
    } else if (idx >= 10 && idx < 15) {
        active_color_ = kColors[idx - 10];
        RenderToolbarWindow();
    } else if (idx == 15) {
        active_stroke_width_ = (active_stroke_width_ <= 2.5f) ? 4.0f : (active_stroke_width_ <= 5.0f ? 7.0f : 2.0f);
        RenderToolbarWindow();
    } else if (idx == 16) {
        if (annotation_doc_.Undo()) {
            RenderAndPresent(false);
            RenderToolbarWindow();
        }
    } else if (idx == 17) {
        if (annotation_doc_.Redo()) {
            RenderAndPresent(false);
            RenderToolbarWindow();
        }
    } else if (idx == 18) {
        ExitInlineAnnotation(false);
    } else if (idx == 19) {
        ExitInlineAnnotation(true);
    }
}

PointF PinWindow::ScreenToContentDocPoint(int32_t sx, int32_t sy) const noexcept {
    const float inv_zoom = 1.0f / std::max(0.05f, zoom_);
    return PointF{
        static_cast<float>(sx - content_screen_x_) * inv_zoom,
        static_cast<float>(sy - content_screen_y_) * inv_zoom
    };
}

void PinWindow::HandleAnnotationLButtonDown(int32_t lx, int32_t ly) {
    POINT pt{lx, ly};
    ClientToScreen(hwnd_, &pt);
    const PointF doc_pt = ScreenToContentDocPoint(pt.x, pt.y);

    if (active_tool_ == AnnotationTool::Number) {
        AnnotationObject obj;
        obj.tool = AnnotationTool::Number;
        obj.color = active_color_;
        obj.stroke_width = active_stroke_width_;
        obj.points.push_back(doc_pt);
        obj.number_value = annotation_doc_.NextNumber();
        annotation_doc_.AddObject(std::move(obj));
        RenderAndPresent(false);
        RenderToolbarWindow();
        return;
    }

    AnnotationObject obj;
    obj.tool = active_tool_;
    obj.color = active_color_;
    obj.stroke_width = (active_tool_ == AnnotationTool::Highlighter)
        ? std::max(14.0f, active_stroke_width_ * 4.0f)
        : active_stroke_width_;
    obj.opacity = (active_tool_ == AnnotationTool::Highlighter) ? 0.35f : 1.0f;
    obj.effect_strength = (active_tool_ == AnnotationTool::Mosaic) ? 10 : 8;
    obj.points.push_back(doc_pt);
    if (active_tool_ == AnnotationTool::Rect ||
        active_tool_ == AnnotationTool::Ellipse ||
        active_tool_ == AnnotationTool::Arrow ||
        active_tool_ == AnnotationTool::Line ||
        active_tool_ == AnnotationTool::Mosaic ||
        active_tool_ == AnnotationTool::Blur) {
        obj.points.push_back(doc_pt);
    }

    draw_start_pt_ = doc_pt;
    drawing_obj_id_ = annotation_doc_.AddObject(std::move(obj));
    is_drawing_ = (drawing_obj_id_ != 0);
    if (is_drawing_) {
        SetCapture(hwnd_);
    }
}

void PinWindow::HandleAnnotationMouseMove(int32_t lx, int32_t ly) {
    if (!is_drawing_ || drawing_obj_id_ == 0) return;
    POINT pt{lx, ly};
    ClientToScreen(hwnd_, &pt);
    const PointF doc_pt = ScreenToContentDocPoint(pt.x, pt.y);

    AnnotationObject* obj = annotation_doc_.FindById(drawing_obj_id_);
    if (obj == nullptr) return;

    if (obj->tool == AnnotationTool::Pen ||
        obj->tool == AnnotationTool::Highlighter ||
        obj->tool == AnnotationTool::Eraser) {
        const PointF& last = obj->points.back();
        const float dx = doc_pt.x - last.x;
        const float dy = doc_pt.y - last.y;
        if (dx * dx + dy * dy >= 2.25f) {
            obj->points.push_back(doc_pt);
            RenderAndPresent(false);
        }
    } else if (obj->points.size() >= 2) {
        obj->points[1] = doc_pt;
        RenderAndPresent(false);
    }
}

void PinWindow::HandleAnnotationLButtonUp(int32_t, int32_t) {
    if (!is_drawing_) return;
    is_drawing_ = false;
    drawing_obj_id_ = 0;
    ReleaseCapture();
    RenderAndPresent(false);
    RenderToolbarWindow();
}

void PinWindow::ShowContextMenu(POINT screen_pt) {
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) return;

    if (kind_ == PinKind::Image) {
        AppendMenuW(menu, MF_STRING, ID_COPY, L"复制图片 (Ctrl+C)");
    } else if (kind_ == PinKind::Text) {
        AppendMenuW(menu, MF_STRING, ID_COPY, L"复制文本 (Ctrl+C)");
    } else {
        AppendMenuW(menu, MF_STRING, ID_COPY, L"复制文件路径 (Ctrl+C)");
    }
    AppendMenuW(menu, MF_STRING, ID_SAVE_PNG, L"另存为 PNG... (Ctrl+S)");

    if (kind_ == PinKind::File && !files_.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, ID_FILE_OPEN, L"打开文件");
        AppendMenuW(menu, MF_STRING, ID_FILE_REVEAL, L"在资源管理器中显示");
        AppendMenuW(menu, MF_STRING, ID_FILE_COPY_FILES, L"复制文件对象");
    } else if (kind_ == PinKind::Text) {
        AppendMenuW(menu, MF_STRING, ID_TEXT_TOGGLE_THEME, dark_theme_ ? L"切换浅色卡片" : L"切换深色卡片");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_OCR, L"文字识别 (OCR)");
    AppendMenuW(menu, MF_STRING, ID_ANNOTATE_INLINE, annotating_ ? L"应用并退出标注" : L"原位标注");
    if (callbacks_.has_annotate_cb && callbacks_.has_annotate_cb()) {
        AppendMenuW(menu, MF_STRING, ID_ANNOTATE_CALLBACK, L"标注编辑器 (Space)");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_ROTATE_CW, L"顺时针旋转 90° (R)");
    AppendMenuW(menu, MF_STRING, ID_FLIP_H, L"水平翻转 (H)");
    AppendMenuW(menu, MF_STRING, ID_FLIP_V, L"垂直翻转 (V)");
    AppendMenuW(menu, MF_STRING, ID_RESET_VIEW, L"重置缩放与变换 (0)");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (rounded_corners_ ? MF_CHECKED : 0), ID_TOGGLE_ROUNDED, L"圆角");
    AppendMenuW(menu, MF_STRING | (shadow_enabled_ ? MF_CHECKED : 0), ID_TOGGLE_SHADOW, L"阴影");
    AppendMenuW(menu, MF_STRING | (click_through_ ? MF_CHECKED : 0), ID_TOGGLE_CLICK_THROUGH, L"鼠标穿透");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_HIDE_OTHERS, L"隐藏其他贴图");
    AppendMenuW(menu, MF_STRING, ID_SHOW_ALL, L"显示全部贴图");
    const bool has_history = (manager_ != nullptr && manager_->HistoryCount() > 0);
    AppendMenuW(menu, MF_STRING | (has_history ? 0 : MF_GRAYED), ID_RESTORE_LAST, L"恢复上次关闭");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_CLOSE, L"关闭 (Esc)");
    AppendMenuW(menu, MF_STRING, ID_CLOSE_ALL, L"关闭全部贴图");

    SetForegroundWindow(hwnd_);
    const UINT cmd = TrackPopupMenu(
        menu,
        TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
        screen_pt.x,
        screen_pt.y,
        0,
        hwnd_,
        nullptr);
    DestroyMenu(menu);

    if (cmd != 0) {
        ExecuteMenuCommand(cmd);
    }
}

void PinWindow::ExecuteMenuCommand(UINT cmd_id) {
    // Capture manager and id locally in case command destroys this PinWindow.
    PinWindowManager* mgr = manager_;
    const uint64_t self_id = id_;

    switch (cmd_id) {
        case ID_COPY: CopyPrimary(); break;
        case ID_SAVE_PNG: SaveAsPng(); break;
        case ID_FILE_OPEN: OpenFirstFile(); break;
        case ID_FILE_REVEAL: RevealFirstFile(); break;
        case ID_FILE_COPY_FILES:
            if (!files_.empty() && Clipboard::WriteFiles(hwnd_, files_)) {
                ShowHud(L"已复制文件");
            }
            break;
        case ID_TEXT_TOGGLE_THEME: ToggleDarkTheme(); break;
        case ID_OCR:
            if (callbacks_.invoke_ocr_cb) {
                callbacks_.invoke_ocr_cb(self_id, ExportCurrentImage());
            }
            break;
        case ID_ANNOTATE_INLINE:
            if (annotating_) ExitInlineAnnotation(true);
            else EnterInlineAnnotation();
            break;
        case ID_ANNOTATE_CALLBACK:
            if (callbacks_.invoke_annotate_cb) {
                callbacks_.invoke_annotate_cb(self_id, ExportCurrentImage());
            }
            break;
        case ID_ROTATE_CW: RotateCw(); break;
        case ID_FLIP_H: FlipHorizontal(); break;
        case ID_FLIP_V: FlipVertical(); break;
        case ID_RESET_VIEW: ResetView(); break;
        case ID_TOGGLE_ROUNDED: ToggleRounded(); break;
        case ID_TOGGLE_SHADOW: ToggleShadow(); break;
        case ID_TOGGLE_CLICK_THROUGH: SetClickThrough(!click_through_); break;
        case ID_HIDE_OTHERS:
            if (mgr != nullptr) mgr->HideOthers(self_id);
            break;
        case ID_SHOW_ALL:
            if (mgr != nullptr) mgr->ShowAll();
            break;
        case ID_RESTORE_LAST:
            if (mgr != nullptr) mgr->RestoreLastClosed();
            break;
        case ID_CLOSE:
            if (hwnd_ != nullptr) {
                PostMessageW(hwnd_, WM_PIN_DEFERRED_CLOSE, 0, 0);
            }
            return;
        case ID_CLOSE_ALL:
            if (hwnd_ != nullptr) {
                PostMessageW(hwnd_, WM_PIN_DEFERRED_CLOSE_ALL, 0, 0);
            }
            return;
        default:
            break;
    }
}

LRESULT CALLBACK PinWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PinWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<PinWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<PinWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        return self->WndProc(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PinWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCHITTEST: {
            if (click_through_) return HTTRANSPARENT;
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            // Only make the content area (not the transparent shadow halo) interactive.
            if (pt.x >= content_screen_x_ && pt.x < content_screen_x_ + content_w_ &&
                pt.y >= content_screen_y_ && pt.y < content_screen_y_ + content_h_) {
                return HTCLIENT;
            }
            return HTTRANSPARENT;
        }

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, annotating_ ? IDC_CROSS : IDC_SIZEALL));
                return TRUE;
            }
            break;

        case WM_LBUTTONDOWN:
            SetFocus(hwnd_);
            if (annotating_) {
                HandleAnnotationLButtonDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;
            }
            dragging_ = true;
            GetCursorPos(&drag_start_cursor_);
            drag_start_x_ = content_screen_x_;
            drag_start_y_ = content_screen_y_;
            SetCapture(hwnd_);
            return 0;

        case WM_MOUSEMOVE:
            if (!hovered_) {
                hovered_ = true;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                RenderAndPresent(false);
            }
            if (annotating_) {
                HandleAnnotationMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;
            }
            if (dragging_) {
                POINT cur{};
                GetCursorPos(&cur);
                content_screen_x_ = drag_start_x_ + (cur.x - drag_start_cursor_.x);
                content_screen_y_ = drag_start_y_ + (cur.y - drag_start_cursor_.y);
                RenderAndPresent(true);
                return 0;
            }
            return 0;

        case WM_MOUSELEAVE:
            if (hovered_) {
                hovered_ = false;
                RenderAndPresent(false);
            }
            return 0;

        case WM_LBUTTONUP:
            if (annotating_) {
                HandleAnnotationLButtonUp(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
                return 0;
            }
            if (dragging_) {
                dragging_ = false;
                ReleaseCapture();
            }
            return 0;

        case WM_LBUTTONDBLCLK:
            if (!annotating_) {
                PostMessageW(hwnd_, WM_PIN_DEFERRED_CLOSE, 0, 0);
            }
            return 0;

        case WM_RBUTTONUP: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd_, &pt);
            ShowContextMenu(pt);
            return 0;
        }

        case WM_CONTEXTMENU: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (pt.x == -1 && pt.y == -1) {
                pt.x = content_screen_x_ + content_w_ / 2;
                pt.y = content_screen_y_ + content_h_ / 2;
            }
            ShowContextMenu(pt);
            return 0;
        }

        case WM_MOUSEWHEEL: {
            const int16_t wheel = GET_WHEEL_DELTA_WPARAM(wParam);
            if (wheel == 0) return 0;
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const float notches = static_cast<float>(wheel) / static_cast<float>(WHEEL_DELTA);
            if (ctrl) {
                AdjustOpacity(notches * 0.05f);
            } else {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                const float factor = std::pow(1.10f, notches);
                ZoomAtScreenPoint(zoom_ * factor, pt);
            }
            return 0;
        }

        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

            if (wParam == VK_ESCAPE) {
                if (annotating_) {
                    ExitInlineAnnotation(false);
                } else {
                    PostMessageW(hwnd_, WM_PIN_DEFERRED_CLOSE, 0, 0);
                }
                return 0;
            }
            if (wParam == VK_RETURN && annotating_) {
                ExitInlineAnnotation(true);
                return 0;
            }
            if (wParam == VK_SPACE) {
                HandleSpaceAnnotate();
                return 0;
            }
            if (ctrl && wParam == 'C') {
                CopyPrimary();
                return 0;
            }
            if (ctrl && wParam == 'S') {
                SaveAsPng();
                return 0;
            }
            if (annotating_) {
                if (ctrl && wParam == 'Z') {
                    if (annotation_doc_.Undo()) {
                        RenderAndPresent(false);
                        RenderToolbarWindow();
                    }
                    return 0;
                }
                if (ctrl && wParam == 'Y') {
                    if (annotation_doc_.Redo()) {
                        RenderAndPresent(false);
                        RenderToolbarWindow();
                    }
                    return 0;
                }
                return 0;
            }

            switch (wParam) {
                case 'R': RotateCw(); return 0;
                case 'H': FlipHorizontal(); return 0;
                case 'V': FlipVertical(); return 0;
                case '0': ResetView(); return 0;
                case VK_OEM_PLUS:
                case VK_ADD: {
                    POINT center{content_screen_x_ + content_w_ / 2, content_screen_y_ + content_h_ / 2};
                    ZoomAtScreenPoint(zoom_ * 1.15f, center);
                    return 0;
                }
                case VK_OEM_MINUS:
                case VK_SUBTRACT: {
                    POINT center{content_screen_x_ + content_w_ / 2, content_screen_y_ + content_h_ / 2};
                    ZoomAtScreenPoint(zoom_ / 1.15f, center);
                    return 0;
                }
                case VK_LEFT: Nudge(shift ? -10 : -1, 0); return 0;
                case VK_RIGHT: Nudge(shift ? 10 : 1, 0); return 0;
                case VK_UP: Nudge(0, shift ? -10 : -1); return 0;
                case VK_DOWN: Nudge(0, shift ? 10 : 1); return 0;
                default: break;
            }
            break;
        }

        case WM_TIMER:
            if (wParam == kTimerHudFade) {
                KillTimer(hwnd_, kTimerHudFade);
                hud_text_.clear();
                RenderAndPresent(false);
                return 0;
            }
            break;

        case WM_DPICHANGED: {
            const uint32_t new_dpi = HIWORD(wParam);
            if (new_dpi > 0) {
                dpi_scale_ = MonitorManager::ScaleForDpi(new_dpi);
                RenderAndPresent(false);
            }
            return 0;
        }

        case WM_PIN_DEFERRED_CLOSE:
        case WM_CLOSE: {
            PinWindowManager* mgr = manager_;
            const uint64_t self_id = id_;
            if (mgr != nullptr) {
                mgr->ClosePin(self_id);
            }
            return 0;
        }

        case WM_PIN_DEFERRED_CLOSE_ALL: {
            PinWindowManager* mgr = manager_;
            if (mgr != nullptr) {
                mgr->CloseAll();
            }
            return 0;
        }

        case WM_NCDESTROY: {
            hwnd_ = nullptr;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            break;
        }

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK PinWindow::StaticToolbarWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PinWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<PinWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<PinWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        return self->ToolbarWndProc(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PinWindow::ToolbarWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_MOUSEMOVE: {
            const int32_t idx = HitTestToolbar(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (idx != toolbar_hover_index_) {
                toolbar_hover_index_ = idx;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, toolbar_hwnd_, 0};
                TrackMouseEvent(&tme);
                RenderToolbarWindow();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            if (toolbar_hover_index_ != -1) {
                toolbar_hover_index_ = -1;
                RenderToolbarWindow();
            }
            return 0;

        case WM_LBUTTONDOWN: {
            const int32_t idx = HitTestToolbar(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (idx >= 0) {
                HandleToolbarClick(idx);
            }
            return 0;
        }

        case WM_NCDESTROY: {
            toolbar_hwnd_ = nullptr;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            break;
        }

        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace snappin::pin_detail
