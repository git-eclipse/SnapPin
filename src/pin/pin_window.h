#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "pin_renderer.h"
#include "snappin/annotation_api.h"
#include "snappin/pin_api.h"
#include "snappin/types.h"

namespace snappin {

class PinWindowManager;

namespace pin_detail {

// Internal custom messages posted to a pin HWND.
constexpr UINT WM_PIN_DEFERRED_CLOSE = WM_APP + 101;
constexpr UINT WM_PIN_DEFERRED_CLOSE_ALL = WM_APP + 102;
constexpr UINT_PTR kTimerHudFade = 1;

struct PinHostCallbacks {
    std::function<bool()> has_annotate_cb;
    std::function<void(uint64_t, const BgraImage&)> invoke_annotate_cb;
    std::function<void(uint64_t, const BgraImage&)> invoke_ocr_cb;
};

class PinWindow {
public:
    PinWindow(
        uint64_t id,
        const PinPayload& payload,
        PinWindowManager* manager,
        PinRenderer* renderer,
        PinHostCallbacks callbacks);
    ~PinWindow();

    PinWindow(const PinWindow&) = delete;
    PinWindow& operator=(const PinWindow&) = delete;

    bool Create(int32_t cascade_index);
    void DestroyHwnd() noexcept;

    uint64_t id() const noexcept { return id_; }
    PinKind kind() const noexcept { return kind_; }
    HWND hwnd() const noexcept { return hwnd_; }
    float opacity() const noexcept { return opacity_; }
    float zoom() const noexcept { return zoom_; }
    bool click_through() const noexcept { return click_through_; }
    bool visible() const noexcept { return visible_; }

    RectI GetContentScreenRect() const noexcept;
    PinWindowInfo GetInfo() const noexcept;
    const PinPayload& OriginalPayload() const noexcept { return original_payload_; }

    bool UpdateImage(const BgraImage& new_image);
    void SetClickThrough(bool enabled);
    void SetVisible(bool show);

    // Produces the current flattened/unshadowed image (for OCR / Annotate callback / Save / Copy).
    BgraImage ExportCurrentImage() const;

    static bool RegisterWindowClasses();

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK StaticToolbarWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT ToolbarWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    struct ZoomAnchor {
        float rel_x = 0.5f;
        float rel_y = 0.5f;
        int32_t anchor_x = 0;
        int32_t anchor_y = 0;
    };

    void RenderAndPresent(bool reposition_only = false, const ZoomAnchor* zoom_anchor = nullptr);
    void ShowHud(const std::wstring& text);
    void ShowContextMenu(POINT screen_pt);
    void ExecuteMenuCommand(UINT cmd_id);

    void RotateCw();
    void FlipHorizontal();
    void FlipVertical();
    void ResetView();
    void ToggleRounded();
    void ToggleShadow();
    void ToggleDarkTheme();
    void ZoomAtScreenPoint(float new_zoom, POINT screen_pt);
    void AdjustOpacity(float delta);
    void Nudge(int32_t dx, int32_t dy);

    void CopyPrimary();
    void SaveAsPng();
    void OpenFirstFile();
    void RevealFirstFile();

    void HandleSpaceAnnotate();
    void EnterInlineAnnotation();
    void ExitInlineAnnotation(bool commit);
    void CreateToolbarWindow();
    void DestroyToolbarWindow() noexcept;
    void RepositionToolbarWindow();
    void RenderToolbarWindow();
    int32_t HitTestToolbar(int32_t lx, int32_t ly) const;
    void HandleToolbarClick(int32_t idx);

    PointF ScreenToContentDocPoint(int32_t sx, int32_t sy) const noexcept;
    void HandleAnnotationLButtonDown(int32_t lx, int32_t ly);
    void HandleAnnotationMouseMove(int32_t lx, int32_t ly);
    void HandleAnnotationLButtonUp(int32_t lx, int32_t ly);

    void ClampInitialPlacement(int32_t cascade_index);
    uint8_t OpacityByte() const noexcept;

    uint64_t id_ = 0;
    PinKind kind_ = PinKind::Image;
    PinPayload original_payload_;
    PinWindowManager* manager_ = nullptr;
    PinRenderer* renderer_ = nullptr;
    PinHostCallbacks callbacks_;

    HWND hwnd_ = nullptr;
    HWND toolbar_hwnd_ = nullptr;

    // Live data
    BgraImage base_image_;
    std::wstring text_;
    std::vector<std::wstring> files_;
    FileCardInfo file_info_;

    // Visual state
    int32_t content_screen_x_ = 0;
    int32_t content_screen_y_ = 0;
    int32_t content_w_ = 0;
    int32_t content_h_ = 0;
    int32_t shadow_pad_ = 0;
    float dpi_scale_ = 1.0f;

    float zoom_ = 1.0f;
    float opacity_ = 1.0f;
    bool rounded_corners_ = false;
    float corner_radius_logical_ = 12.0f;
    bool shadow_enabled_ = true;
    bool dark_theme_ = true;
    bool click_through_ = false;
    bool visible_ = true;
    bool hovered_ = false;
    ImageTransform transform_;
    std::wstring hud_text_;

    // Drag state
    bool dragging_ = false;
    POINT drag_start_cursor_{};
    int32_t drag_start_x_ = 0;
    int32_t drag_start_y_ = 0;

    // Built-in in-place annotation state
    bool annotating_ = false;
    BgraImage annotate_base_snapshot_;
    AnnotationDocument annotation_doc_;
    D2DAnnotationRenderer annotation_renderer_;
    AnnotationTool active_tool_ = AnnotationTool::Rect;
    ColorRgba active_color_{239, 68, 68, 255};
    float active_stroke_width_ = 3.0f;
    uint64_t drawing_obj_id_ = 0;
    bool is_drawing_ = false;
    PointF draw_start_pt_{};
    int32_t toolbar_hover_index_ = -1;
};

} // namespace pin_detail

} // namespace snappin
