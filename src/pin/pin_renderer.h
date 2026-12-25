#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#include "snappin/annotation_api.h"
#include "snappin/pin_api.h"
#include "snappin/types.h"

namespace snappin::pin_detail {

struct ImageTransform {
    int32_t rotation_deg = 0; // 0, 90, 180, 270 clockwise
    bool flip_h = false;
    bool flip_v = false;

    bool IsIdentity() const noexcept {
        return ((rotation_deg % 360) == 0) && !flip_h && !flip_v;
    }

    void Normalize() noexcept {
        int32_t r = rotation_deg % 360;
        if (r < 0) r += 360;
        rotation_deg = (r / 90) * 90;
    }
};

struct PinRenderOptions {
    float zoom = 1.0f;
    float dpi_scale = 1.0f;
    bool rounded_corners = false;
    float corner_radius_logical = 12.0f;
    bool shadow_enabled = true;
    bool dark_theme = true;
    bool hovered = false;
    bool annotating = false;
    ImageTransform transform;
    std::wstring hud_text;
    const AnnotationDocument* annotation_doc = nullptr;
    const BgraImage* annotation_base = nullptr;
};

struct PinRenderOutput {
    BgraImage canvas; // Total layered surface (including shadow padding), 32bpp PBGRA
    int32_t content_x = 0;
    int32_t content_y = 0;
    int32_t content_w = 0;
    int32_t content_h = 0;
    int32_t shadow_pad = 0;
};

struct FileCardInfo {
    std::wstring display_name;
    std::wstring directory_line;
    std::wstring meta_line;
    BgraImage icon;
    bool is_directory = false;
};

// Pure pixel transform on 32bpp PBGRA image: rotate clockwise first, then screen-space flip.
BgraImage TransformImage(const BgraImage& src, const ImageTransform& xform);

// Formats a human-readable byte size string (e.g. "1.4 MB").
std::wstring FormatFileSize(uint64_t bytes);

// Updates a Win32 layered window using per-pixel premultiplied alpha.
bool PresentLayeredWindow(
    HWND hwnd,
    int32_t win_x,
    int32_t win_y,
    const BgraImage& canvas,
    uint8_t global_alpha);

// Fast move/opacity-only update without re-uploading pixel buffer.
bool MoveAndFadeLayeredWindow(
    HWND hwnd,
    int32_t win_x,
    int32_t win_y,
    uint8_t global_alpha);

// Fast 3-pass separable box blur approximation of a Gaussian on a 1-channel buffer.
void GaussianBlurMask(std::vector<uint8_t>& mask, int32_t width, int32_t height, int32_t radius);

// Shared Direct2D / DirectWrite / WIC renderer for pin windows.
class PinRenderer {
public:
    PinRenderer() = default;
    ~PinRenderer() = default;

    PinRenderer(const PinRenderer&) = delete;
    PinRenderer& operator=(const PinRenderer&) = delete;

    // Releases COM factories when all pins are closed to minimize idle working set.
    void ReleaseResources() noexcept;

    bool ExtractFileCardInfo(const std::vector<std::wstring>& files, FileCardInfo& out_info);

    bool RenderImagePin(
        const BgraImage& source_image,
        const PinRenderOptions& opts,
        PinRenderOutput& out_frame);

    // Also renders an unshadowed content-only snapshot (used for Copy/Save/OCR/Inline Annotate).
    bool RenderTextCard(
        const std::wstring& text,
        const PinRenderOptions& opts,
        PinRenderOutput& out_frame,
        bool include_shadow_and_hud = true);

    bool RenderFileCard(
        const FileCardInfo& file_info,
        const PinRenderOptions& opts,
        PinRenderOutput& out_frame,
        bool include_shadow_and_hud = true);

    // Renders the compact floating annotation toolbar used during built-in in-place annotation.
    bool RenderAnnotationToolbar(
        int32_t width,
        int32_t height,
        float dpi_scale,
        AnnotationTool active_tool,
        ColorRgba active_color,
        float stroke_width,
        bool can_undo,
        bool can_redo,
        int32_t hover_index,
        BgraImage& out_canvas);

private:
    bool EnsureFactories();
    bool ScaleImageWic(const BgraImage& src, int32_t dst_w, int32_t dst_h, BgraImage& out_dst);
    bool CreateWicBitmapFromBgra(const BgraImage& img, Microsoft::WRL::ComPtr<IWICBitmap>& out_bmp);
    bool ReadWicBitmapToBgra(IWICBitmap* bmp, BgraImage& out_img);

    void BuildRoundedRectFrame(
        const BgraImage& content,
        const PinRenderOptions& opts,
        float effective_radius,
        bool content_has_alpha_shape,
        PinRenderOutput& out_frame,
        bool include_shadow,
        bool include_hud);

    bool DrawHudPill(
        ID2D1RenderTarget* rt,
        float target_w,
        float target_h,
        float dpi_scale,
        const std::wstring& text);

    bool DrawRoundedBorder(
        ID2D1RenderTarget* rt,
        float x,
        float y,
        float w,
        float h,
        float radius,
        float dpi_scale,
        bool dark_theme,
        bool hovered,
        bool annotating);

    bool RenderTextToContentBitmap(
        const std::wstring& text,
        float dpi_scale,
        bool dark_theme,
        float corner_radius,
        BgraImage& out_content);

    bool RenderFileToContentBitmap(
        const FileCardInfo& info,
        float dpi_scale,
        bool dark_theme,
        float corner_radius,
        BgraImage& out_content);

    Microsoft::WRL::ComPtr<ID2D1Factory> d2d_factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_factory_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory_;
    D2DAnnotationRenderer annotation_renderer_;
};

} // namespace snappin::pin_detail
