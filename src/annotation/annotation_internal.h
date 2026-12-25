#pragma once

#include <d2d1.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "snappin/annotation_api.h"
#include "snappin/common.h"

namespace snappin::annot_internal {

using Microsoft::WRL::ComPtr;

// Shared geometry / visual metrics used by both hit-testing and rendering.
inline float ComputeNumberBadgeRadius(const AnnotationObject& obj) noexcept {
    return std::max(12.0f, obj.stroke_width * 2.5f + 8.0f);
}

inline RectI ComputeBoundingRect(const std::vector<PointF>& pts, float pad = 0.0f) noexcept {
    if (pts.empty()) {
        return {};
    }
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
        static_cast<int32_t>(std::floor(min_x - pad)),
        static_cast<int32_t>(std::floor(min_y - pad)),
        static_cast<int32_t>(std::ceil(max_x + pad)),
        static_cast<int32_t>(std::ceil(max_y + pad))
    };
}

inline D2D1_RECT_F ComputeBoundsF(const std::vector<PointF>& pts) noexcept {
    if (pts.empty()) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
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
    return D2D1::RectF(min_x, min_y, max_x, max_y);
}

inline bool IsWideChar(wchar_t ch) noexcept {
    // Broad CJK / fullwidth detection for fallback hit-test estimation.
    const uint32_t c = static_cast<uint32_t>(ch);
    return (c >= 0x1100 && c <= 0x115F) ||
           (c >= 0x2E80 && c <= 0xA4CF) ||
           (c >= 0xAC00 && c <= 0xD7A3) ||
           (c >= 0xF900 && c <= 0xFAFF) ||
           (c >= 0xFE10 && c <= 0xFE6F) ||
           (c >= 0xFF00 && c <= 0xFF60) ||
           (c >= 0xFFE0 && c <= 0xFFE6);
}

inline D2D1_RECT_F EstimateTextBounds(const AnnotationObject& obj) noexcept {
    if (obj.points.empty()) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const float font_size = std::max(8.0f, obj.font_size);
    const float line_h = font_size * 1.32f;
    float max_w = font_size * 1.5f;
    float cur_w = 0.0f;
    int lines = 1;
    for (size_t i = 0; i < obj.text.size(); ++i) {
        const wchar_t ch = obj.text[i];
        if (ch == L'\r') {
            continue;
        }
        if (ch == L'\n') {
            max_w = std::max(max_w, cur_w);
            cur_w = 0.0f;
            ++lines;
            continue;
        }
        cur_w += IsWideChar(ch) ? font_size : (font_size * 0.58f);
    }
    max_w = std::max(max_w, cur_w);
    const float h = static_cast<float>(lines) * line_h;
    const PointF p = obj.points[0];
    return D2D1::RectF(p.x, p.y, p.x + max_w + 4.0f, p.y + h + 2.0f);
}

inline D2D1_COLOR_F ToD2DColor(const ColorRgba& c, float opacity_mul = 1.0f) noexcept {
    const float a = std::clamp((static_cast<float>(c.a) / 255.0f) * opacity_mul, 0.0f, 1.0f);
    return D2D1::ColorF(
        static_cast<float>(c.r) / 255.0f,
        static_cast<float>(c.g) / 255.0f,
        static_cast<float>(c.b) / 255.0f,
        a);
}

inline float DistanceToPoint(PointF a, PointF b) noexcept {
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

inline float DistanceToSegment(PointF pt, PointF a, PointF b) noexcept {
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;
    const float len_sq = dx * dx + dy * dy;
    if (len_sq <= 1e-6f) {
        return DistanceToPoint(pt, a);
    }
    const float t = std::clamp(((pt.x - a.x) * dx + (pt.y - a.y) * dy) / len_sq, 0.0f, 1.0f);
    return DistanceToPoint(pt, PointF{a.x + t * dx, a.y + t * dy});
}

// Create D2D1Factory1 and DWriteFactory (neither requires COM apartment init).
bool CreateD2DAndDWriteFactories(
    ComPtr<ID2D1Factory1>& out_d2d,
    ComPtr<IDWriteFactory>& out_dwrite);

// Create IWICImagingFactory on the current thread; if COM isn't initialized yet,
// initializes STA temporarily via the caller-provided optional flag.
bool CreateWicFactory(ComPtr<IWICImagingFactory>& out_wic);

// Create an offscreen 32bpp PBGRA WIC bitmap and matching Direct2D render target.
bool CreateWicRenderTarget(
    ID2D1Factory1* d2d_factory,
    IWICImagingFactory* wic_factory,
    int32_t width,
    int32_t height,
    ComPtr<IWICBitmap>& out_bitmap,
    ComPtr<ID2D1RenderTarget>& out_rt);

// Copy pixels from a 32bpp PBGRA IWICBitmap into a BgraImage.
bool CopyWicBitmapToImage(IWICBitmap* wic_bitmap, int32_t width, int32_t height, BgraImage& out_img);

// Build an ID2D1Bitmap directly from a premultiplied BGRA BgraImage.
bool CreateD2DBitmapFromImage(
    ID2D1RenderTarget* rt,
    const BgraImage& img,
    ComPtr<ID2D1Bitmap>& out_bitmap);

// Build a closed polygon ID2D1PathGeometry.
bool CreatePolygonGeometry(
    ID2D1Factory* d2d_factory,
    const std::vector<PointF>& polygon,
    ComPtr<ID2D1PathGeometry>& out_geom);

// Build a smooth quadratic Bezier polyline ID2D1PathGeometry.
bool CreateSmoothPathGeometry(
    ID2D1Factory* d2d_factory,
    const std::vector<PointF>& points,
    ComPtr<ID2D1PathGeometry>& out_geom);

// Build a solid tapered arrow ID2D1PathGeometry from start to end.
bool CreateArrowGeometry(
    ID2D1Factory* d2d_factory,
    PointF start,
    PointF end,
    float stroke_width,
    ComPtr<ID2D1PathGeometry>& out_geom);

// Generate pixelated mosaic patch covering `region` from `src`.
BgraImage BuildMosaicRegion(const BgraImage& src, const RectI& region, int32_t block_size);

// Generate smooth Gaussian-approximated (3-pass separable box) blur patch covering `region` from `src`.
BgraImage BuildBlurRegion(const BgraImage& src, const RectI& region, int32_t radius);

// Build a rounded-corner alpha mask (0..255) and blur it for CPU fallback soft shadow.
BgraImage BuildFallbackShadowImage(
    int32_t src_w,
    int32_t src_h,
    float corner_radius,
    float blur_radius,
    const ColorRgba& shadow_color);

// RAII helper that only calls CoInitializeEx/CoUninitialize when the calling thread
// has not initialized COM yet.
class ScopedComIfNeeded {
public:
    ScopedComIfNeeded() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            should_uninit_ = true;
            ok_ = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            // Thread already initialized as MTA — fine for WIC/D2D offscreen work.
            ok_ = true;
        } else {
            ok_ = false;
        }
    }
    ~ScopedComIfNeeded() noexcept {
        if (should_uninit_) {
            CoUninitialize();
        }
    }
    ScopedComIfNeeded(const ScopedComIfNeeded&) = delete;
    ScopedComIfNeeded& operator=(const ScopedComIfNeeded&) = delete;

    bool ok() const noexcept { return ok_; }

private:
    bool should_uninit_ = false;
    bool ok_ = false;
};

} // namespace snappin::annot_internal
