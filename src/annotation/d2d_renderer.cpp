#include "annotation_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numbers>

namespace snappin::annot_internal {

bool CreateD2DAndDWriteFactories(
    ComPtr<ID2D1Factory1>& out_d2d,
    ComPtr<IDWriteFactory>& out_dwrite) {
    D2D1_FACTORY_OPTIONS opts{};
    if (FAILED(D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            __uuidof(ID2D1Factory1),
            &opts,
            reinterpret_cast<void**>(out_d2d.ReleaseAndGetAddressOf())))) {
        return false;
    }

    if (FAILED(DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(out_dwrite.ReleaseAndGetAddressOf())))) {
        out_d2d.Reset();
        return false;
    }
    return true;
}

bool CreateWicFactory(ComPtr<IWICImagingFactory>& out_wic) {
    const HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(out_wic.ReleaseAndGetAddressOf()));
    return SUCCEEDED(hr);
}

bool CreateWicRenderTarget(
    ID2D1Factory1* d2d_factory,
    IWICImagingFactory* wic_factory,
    int32_t width,
    int32_t height,
    ComPtr<IWICBitmap>& out_bitmap,
    ComPtr<ID2D1RenderTarget>& out_rt) {
    if (!d2d_factory || !wic_factory || width <= 0 || height <= 0) {
        return false;
    }
    if (FAILED(wic_factory->CreateBitmap(
            static_cast<UINT>(width),
            static_cast<UINT>(height),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad,
            out_bitmap.ReleaseAndGetAddressOf()))) {
        return false;
    }

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    if (FAILED(d2d_factory->CreateWicBitmapRenderTarget(
            out_bitmap.Get(),
            props,
            out_rt.ReleaseAndGetAddressOf()))) {
        out_bitmap.Reset();
        return false;
    }
    return true;
}

bool CopyWicBitmapToImage(IWICBitmap* wic_bitmap, int32_t width, int32_t height, BgraImage& out_img) {
    if (!wic_bitmap || width <= 0 || height <= 0) {
        return false;
    }
    out_img.Allocate(width, height);
    const UINT buffer_size = static_cast<UINT>(out_img.stride) * static_cast<UINT>(out_img.height);
    const HRESULT hr = wic_bitmap->CopyPixels(
        nullptr,
        static_cast<UINT>(out_img.stride),
        buffer_size,
        out_img.pixels.data());
    return SUCCEEDED(hr);
}

bool CreateD2DBitmapFromImage(
    ID2D1RenderTarget* rt,
    const BgraImage& img,
    ComPtr<ID2D1Bitmap>& out_bitmap) {
    if (!rt || img.empty()) {
        return false;
    }
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);
    const HRESULT hr = rt->CreateBitmap(
        D2D1::SizeU(static_cast<UINT32>(img.width), static_cast<UINT32>(img.height)),
        img.pixels.data(),
        static_cast<UINT32>(img.stride),
        props,
        out_bitmap.ReleaseAndGetAddressOf());
    return SUCCEEDED(hr);
}

bool CreatePolygonGeometry(
    ID2D1Factory* d2d_factory,
    const std::vector<PointF>& polygon,
    ComPtr<ID2D1PathGeometry>& out_geom) {
    if (!d2d_factory || polygon.size() < 3) {
        return false;
    }
    if (FAILED(d2d_factory->CreatePathGeometry(out_geom.ReleaseAndGetAddressOf()))) {
        return false;
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(out_geom->Open(sink.GetAddressOf()))) {
        out_geom.Reset();
        return false;
    }
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(D2D1::Point2F(polygon[0].x, polygon[0].y), D2D1_FIGURE_BEGIN_FILLED);
    for (size_t i = 1; i < polygon.size(); ++i) {
        sink->AddLine(D2D1::Point2F(polygon[i].x, polygon[i].y));
    }
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) {
        out_geom.Reset();
        return false;
    }
    return true;
}

bool CreateSmoothPathGeometry(
    ID2D1Factory* d2d_factory,
    const std::vector<PointF>& points,
    ComPtr<ID2D1PathGeometry>& out_geom) {
    if (!d2d_factory || points.size() < 2) {
        return false;
    }
    if (FAILED(d2d_factory->CreatePathGeometry(out_geom.ReleaseAndGetAddressOf()))) {
        return false;
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(out_geom->Open(sink.GetAddressOf()))) {
        out_geom.Reset();
        return false;
    }
    sink->BeginFigure(D2D1::Point2F(points[0].x, points[0].y), D2D1_FIGURE_BEGIN_HOLLOW);
    if (points.size() == 2) {
        sink->AddLine(D2D1::Point2F(points[1].x, points[1].y));
    } else {
        for (size_t i = 1; i + 1 < points.size(); ++i) {
            const float mid_x = (points[i].x + points[i + 1].x) * 0.5f;
            const float mid_y = (points[i].y + points[i + 1].y) * 0.5f;
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                D2D1::Point2F(points[i].x, points[i].y),
                D2D1::Point2F(mid_x, mid_y)));
        }
        sink->AddLine(D2D1::Point2F(points.back().x, points.back().y));
    }
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) {
        out_geom.Reset();
        return false;
    }
    return true;
}

bool CreateArrowGeometry(
    ID2D1Factory* d2d_factory,
    PointF start,
    PointF end,
    float stroke_width,
    ComPtr<ID2D1PathGeometry>& out_geom) {
    if (!d2d_factory) {
        return false;
    }
    const float dx = end.x - start.x;
    const float dy = end.y - start.y;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 1.0f) {
        return false;
    }
    const float ux = dx / len;
    const float uy = dy / len;
    const float nx = -uy;
    const float ny = ux;

    const float sw = std::max(1.5f, stroke_width);
    const float head_len = std::clamp(sw * 4.2f, 12.0f, std::max(12.0f, len * 0.45f));
    const float eff_head_len = std::min(head_len, len * 0.85f);
    const float head_half_w = eff_head_len * 0.42f;
    const float tail_half_w = std::max(0.8f, sw * 0.25f);
    const float neck_half_w = std::max(tail_half_w, sw * 0.68f);

    const float neck_dist = std::max(0.0f, len - eff_head_len);
    const float neck_x = start.x + ux * neck_dist;
    const float neck_y = start.y + uy * neck_dist;
    // Slight inward notch at the base of the arrowhead for crisp PixPin-style silhouette.
    const float wing_dist = std::max(0.0f, len - eff_head_len * 1.12f);
    const float wing_x = start.x + ux * wing_dist;
    const float wing_y = start.y + uy * wing_dist;

    if (FAILED(d2d_factory->CreatePathGeometry(out_geom.ReleaseAndGetAddressOf()))) {
        return false;
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(out_geom->Open(sink.GetAddressOf()))) {
        out_geom.Reset();
        return false;
    }
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(D2D1::Point2F(start.x + nx * tail_half_w, start.y + ny * tail_half_w), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(neck_x + nx * neck_half_w, neck_y + ny * neck_half_w));
    sink->AddLine(D2D1::Point2F(wing_x + nx * head_half_w, wing_y + ny * head_half_w));
    sink->AddLine(D2D1::Point2F(end.x, end.y));
    sink->AddLine(D2D1::Point2F(wing_x - nx * head_half_w, wing_y - ny * head_half_w));
    sink->AddLine(D2D1::Point2F(neck_x - nx * neck_half_w, neck_y - ny * neck_half_w));
    sink->AddLine(D2D1::Point2F(start.x - nx * tail_half_w, start.y - ny * tail_half_w));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) {
        out_geom.Reset();
        return false;
    }
    return true;
}

BgraImage BuildMosaicRegion(const BgraImage& src, const RectI& region, int32_t block_size) {
    BgraImage out;
    if (src.empty()) {
        return out;
    }
    const RectI src_bounds{0, 0, src.width, src.height};
    const RectI r = region.normalized().intersected(src_bounds);
    if (r.empty()) {
        return out;
    }
    const int32_t bs = std::clamp(block_size, 2, 64);
    out.Allocate(r.width(), r.height());

    const int32_t start_bx = (r.left / bs) * bs;
    const int32_t start_by = (r.top / bs) * bs;

    for (int32_t by = start_by; by < r.bottom; by += bs) {
        const int32_t sy0 = std::max(0, by);
        const int32_t sy1 = std::min(src.height, by + bs);
        for (int32_t bx = start_bx; bx < r.right; bx += bs) {
            const int32_t sx0 = std::max(0, bx);
            const int32_t sx1 = std::min(src.width, bx + bs);
            if (sx1 <= sx0 || sy1 <= sy0) {
                continue;
            }

            uint64_t sum_b = 0;
            uint64_t sum_g = 0;
            uint64_t sum_r = 0;
            uint64_t sum_a = 0;
            uint64_t count = 0;
            for (int32_t y = sy0; y < sy1; ++y) {
                const uint8_t* row = src.ConstRowPtr(y);
                for (int32_t x = sx0; x < sx1; ++x) {
                    sum_b += row[x * 4 + 0];
                    sum_g += row[x * 4 + 1];
                    sum_r += row[x * 4 + 2];
                    sum_a += row[x * 4 + 3];
                    ++count;
                }
            }
            const uint8_t ab = static_cast<uint8_t>(sum_b / count);
            const uint8_t ag = static_cast<uint8_t>(sum_g / count);
            const uint8_t ar = static_cast<uint8_t>(sum_r / count);
            const uint8_t aa = static_cast<uint8_t>(sum_a / count);

            const int32_t dy0 = std::max(r.top, sy0);
            const int32_t dy1 = std::min(r.bottom, sy1);
            const int32_t dx0 = std::max(r.left, sx0);
            const int32_t dx1 = std::min(r.right, sx1);
            for (int32_t y = dy0; y < dy1; ++y) {
                uint8_t* dst = out.RowPtr(y - r.top);
                for (int32_t x = dx0; x < dx1; ++x) {
                    const int32_t ox = x - r.left;
                    dst[ox * 4 + 0] = ab;
                    dst[ox * 4 + 1] = ag;
                    dst[ox * 4 + 2] = ar;
                    dst[ox * 4 + 3] = aa;
                }
            }
        }
    }
    return out;
}

static void BoxBlurHorizontal(const BgraImage& src, BgraImage& dst, int32_t radius) {
    const int32_t w = src.width;
    const int32_t h = src.height;
    const int32_t diam = radius * 2 + 1;
    for (int32_t y = 0; y < h; ++y) {
        const uint8_t* srow = src.ConstRowPtr(y);
        uint8_t* drow = dst.RowPtr(y);
        int32_t sb = 0, sg = 0, sr = 0, sa = 0;
        for (int32_t k = -radius; k <= radius; ++k) {
            const int32_t sx = std::clamp(k, 0, w - 1);
            sb += srow[sx * 4 + 0];
            sg += srow[sx * 4 + 1];
            sr += srow[sx * 4 + 2];
            sa += srow[sx * 4 + 3];
        }
        for (int32_t x = 0; x < w; ++x) {
            drow[x * 4 + 0] = static_cast<uint8_t>(sb / diam);
            drow[x * 4 + 1] = static_cast<uint8_t>(sg / diam);
            drow[x * 4 + 2] = static_cast<uint8_t>(sr / diam);
            drow[x * 4 + 3] = static_cast<uint8_t>(sa / diam);

            const int32_t remove_x = std::clamp(x - radius, 0, w - 1);
            const int32_t add_x = std::clamp(x + radius + 1, 0, w - 1);
            sb += static_cast<int32_t>(srow[add_x * 4 + 0]) - static_cast<int32_t>(srow[remove_x * 4 + 0]);
            sg += static_cast<int32_t>(srow[add_x * 4 + 1]) - static_cast<int32_t>(srow[remove_x * 4 + 1]);
            sr += static_cast<int32_t>(srow[add_x * 4 + 2]) - static_cast<int32_t>(srow[remove_x * 4 + 2]);
            sa += static_cast<int32_t>(srow[add_x * 4 + 3]) - static_cast<int32_t>(srow[remove_x * 4 + 3]);
        }
    }
}

static void BoxBlurVertical(const BgraImage& src, BgraImage& dst, int32_t radius) {
    const int32_t w = src.width;
    const int32_t h = src.height;
    const int32_t diam = radius * 2 + 1;
    for (int32_t x = 0; x < w; ++x) {
        int32_t sb = 0, sg = 0, sr = 0, sa = 0;
        for (int32_t k = -radius; k <= radius; ++k) {
            const int32_t sy = std::clamp(k, 0, h - 1);
            const uint8_t* srow = src.ConstRowPtr(sy);
            sb += srow[x * 4 + 0];
            sg += srow[x * 4 + 1];
            sr += srow[x * 4 + 2];
            sa += srow[x * 4 + 3];
        }
        for (int32_t y = 0; y < h; ++y) {
            uint8_t* drow = dst.RowPtr(y);
            drow[x * 4 + 0] = static_cast<uint8_t>(sb / diam);
            drow[x * 4 + 1] = static_cast<uint8_t>(sg / diam);
            drow[x * 4 + 2] = static_cast<uint8_t>(sr / diam);
            drow[x * 4 + 3] = static_cast<uint8_t>(sa / diam);

            const int32_t remove_y = std::clamp(y - radius, 0, h - 1);
            const int32_t add_y = std::clamp(y + radius + 1, 0, h - 1);
            const uint8_t* rrow = src.ConstRowPtr(remove_y);
            const uint8_t* arow = src.ConstRowPtr(add_y);
            sb += static_cast<int32_t>(arow[x * 4 + 0]) - static_cast<int32_t>(rrow[x * 4 + 0]);
            sg += static_cast<int32_t>(arow[x * 4 + 1]) - static_cast<int32_t>(rrow[x * 4 + 1]);
            sr += static_cast<int32_t>(arow[x * 4 + 2]) - static_cast<int32_t>(rrow[x * 4 + 2]);
            sa += static_cast<int32_t>(arow[x * 4 + 3]) - static_cast<int32_t>(rrow[x * 4 + 3]);
        }
    }
}

BgraImage BuildBlurRegion(const BgraImage& src, const RectI& region, int32_t radius) {
    BgraImage out;
    if (src.empty()) {
        return out;
    }
    const RectI src_bounds{0, 0, src.width, src.height};
    const RectI r = region.normalized().intersected(src_bounds);
    if (r.empty()) {
        return out;
    }
    const int32_t rad = std::clamp(radius, 1, 40);
    const int32_t pad = std::min(rad * 2, 48);
    const RectI work_rect{
        std::max(0, r.left - pad),
        std::max(0, r.top - pad),
        std::min(src.width, r.right + pad),
        std::min(src.height, r.bottom + pad)
    };

    BgraImage buf_a = src.Crop(work_rect);
    BgraImage buf_b;
    buf_b.Allocate(buf_a.width, buf_a.height);

    // 3-pass separable box blur closely approximates a Gaussian kernel.
    for (int pass = 0; pass < 3; ++pass) {
        BoxBlurHorizontal(buf_a, buf_b, rad);
        BoxBlurVertical(buf_b, buf_a, rad);
    }

    const RectI local_crop{
        r.left - work_rect.left,
        r.top - work_rect.top,
        r.right - work_rect.left,
        r.bottom - work_rect.top
    };
    return buf_a.Crop(local_crop);
}

namespace {

bool CreateWidenedStrokeGeometry(
    ID2D1Factory* d2d_factory,
    const std::vector<PointF>& points,
    float stroke_width,
    ID2D1StrokeStyle* stroke_style,
    ComPtr<ID2D1PathGeometry>& out_geom) {
    if (!d2d_factory || points.empty()) {
        return false;
    }
    const float half_w = std::max(1.0f, stroke_width * 0.5f);
    if (points.size() == 1) {
        ComPtr<ID2D1EllipseGeometry> ellipse;
        if (FAILED(d2d_factory->CreateEllipseGeometry(
                D2D1::Ellipse(D2D1::Point2F(points[0].x, points[0].y), half_w, half_w),
                ellipse.GetAddressOf()))) {
            return false;
        }
        if (FAILED(d2d_factory->CreatePathGeometry(out_geom.ReleaseAndGetAddressOf()))) {
            return false;
        }
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(out_geom->Open(sink.GetAddressOf()))) {
            out_geom.Reset();
            return false;
        }
        if (FAILED(ellipse->Widen(0.0f, nullptr, nullptr, sink.Get()))) {
            // Fall back to direct filled outline copy via Simplify.
            sink.Reset();
            if (FAILED(out_geom->Open(sink.GetAddressOf()))) {
                out_geom.Reset();
                return false;
            }
            if (FAILED(ellipse->Outline(nullptr, sink.Get()))) {
                out_geom.Reset();
                return false;
            }
        }
        return SUCCEEDED(sink->Close());
    }

    ComPtr<ID2D1PathGeometry> raw_path;
    if (!CreateSmoothPathGeometry(d2d_factory, points, raw_path)) {
        return false;
    }
    if (FAILED(d2d_factory->CreatePathGeometry(out_geom.ReleaseAndGetAddressOf()))) {
        return false;
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(out_geom->Open(sink.GetAddressOf()))) {
        out_geom.Reset();
        return false;
    }
    if (FAILED(raw_path->Widen(std::max(2.0f, stroke_width), stroke_style, nullptr, sink.Get()))) {
        out_geom.Reset();
        return false;
    }
    if (FAILED(sink->Close())) {
        out_geom.Reset();
        return false;
    }
    return true;
}

void DrawSelectionHandles(
    ID2D1RenderTarget* rt,
    ID2D1StrokeStyle* dashed_style,
    const AnnotationObject& obj) {
    if (obj.points.empty()) {
        return;
    }
    D2D1_RECT_F bounds{};
    if (obj.tool == AnnotationTool::Number) {
        const float r = ComputeNumberBadgeRadius(obj) + 4.0f;
        bounds = D2D1::RectF(obj.points[0].x - r, obj.points[0].y - r, obj.points[0].x + r, obj.points[0].y + r);
    } else if (obj.tool == AnnotationTool::Text) {
        bounds = EstimateTextBounds(obj);
        bounds.left -= 4.0f;
        bounds.top -= 3.0f;
        bounds.right += 4.0f;
        bounds.bottom += 3.0f;
    } else {
        bounds = ComputeBoundsF(obj.points);
        const float pad = std::max(4.0f, obj.stroke_width * 0.5f + 3.0f);
        bounds.left -= pad;
        bounds.top -= pad;
        bounds.right += pad;
        bounds.bottom += pad;
    }

    ComPtr<ID2D1SolidColorBrush> accent;
    ComPtr<ID2D1SolidColorBrush> white;
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0.20f, 0.56f, 1.0f, 0.95f), accent.GetAddressOf())) ||
        FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), white.GetAddressOf()))) {
        return;
    }

    const float line_w = std::max(1.5f, std::min(2.5f, obj.stroke_width * 0.35f + 1.0f));
    rt->DrawRectangle(bounds, accent.Get(), line_w, dashed_style);

    const float handle_r = std::max(4.5f, std::min(6.5f, obj.stroke_width * 0.5f + 3.5f));
    const PointF corners[4] = {
        {bounds.left, bounds.top},
        {bounds.right, bounds.top},
        {bounds.right, bounds.bottom},
        {bounds.left, bounds.bottom}
    };
    for (const auto& c : corners) {
        const D2D1_ELLIPSE e = D2D1::Ellipse(D2D1::Point2F(c.x, c.y), handle_r, handle_r);
        rt->FillEllipse(e, white.Get());
        rt->DrawEllipse(e, accent.Get(), 1.5f);
    }
}

void DrawPixelEffectObject(
    ID2D1Factory* d2d_factory,
    ID2D1RenderTarget* rt,
    ID2D1StrokeStyle* round_style,
    const AnnotationObject& obj,
    const BgraImage* base_image) {
    if (obj.points.empty()) {
        return;
    }

    const bool is_brush_mode = (obj.tool == AnnotationTool::Eraser) || (obj.points.size() > 2);
    const float stroke_w = std::max(
        obj.tool == AnnotationTool::Eraser ? 16.0f : static_cast<float>(std::max(4, obj.effect_strength)) * 1.6f,
        obj.stroke_width * 2.5f);
    const float pad = is_brush_mode ? (stroke_w * 0.6f + 2.0f) : 0.0f;
    RectI region = ComputeBoundingRect(obj.points, pad);

    if (!base_image || base_image->empty()) {
        // Live preview fallback when no base image is provided.
        if (obj.tool == AnnotationTool::Eraser) {
            return;
        }
        ComPtr<ID2D1SolidColorBrush> preview;
        const D2D1_COLOR_F col = (obj.tool == AnnotationTool::Mosaic)
            ? D2D1::ColorF(0.65f, 0.65f, 0.68f, 0.45f)
            : D2D1::ColorF(0.75f, 0.85f, 1.0f, 0.35f);
        if (FAILED(rt->CreateSolidColorBrush(col, preview.GetAddressOf()))) {
            return;
        }
        if (is_brush_mode && obj.points.size() >= 2) {
            ComPtr<ID2D1PathGeometry> path;
            if (CreateSmoothPathGeometry(d2d_factory, obj.points, path)) {
                rt->DrawGeometry(path.Get(), preview.Get(), stroke_w, round_style);
            }
        } else {
            rt->FillRectangle(ComputeBoundsF(obj.points), preview.Get());
        }
        return;
    }

    const RectI src_bounds{0, 0, base_image->width, base_image->height};
    region = region.intersected(src_bounds);
    if (region.empty()) {
        return;
    }

    BgraImage patch;
    if (obj.tool == AnnotationTool::Mosaic) {
        patch = BuildMosaicRegion(*base_image, region, obj.effect_strength);
    } else if (obj.tool == AnnotationTool::Blur) {
        patch = BuildBlurRegion(*base_image, region, obj.effect_strength);
    } else {
        patch = base_image->Crop(region);
    }
    if (patch.empty()) {
        return;
    }

    ComPtr<ID2D1Bitmap> patch_bmp;
    if (!CreateD2DBitmapFromImage(rt, patch, patch_bmp)) {
        return;
    }

    const D2D1_RECT_F dst_rect = D2D1::RectF(
        static_cast<float>(region.left),
        static_cast<float>(region.top),
        static_cast<float>(region.right),
        static_cast<float>(region.bottom));

    if (!is_brush_mode) {
        rt->DrawBitmap(patch_bmp.Get(), dst_rect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        return;
    }

    // Brush / Eraser mode: mask patch using widened stroke geometry via PushLayer.
    ComPtr<ID2D1PathGeometry> mask_geom;
    ComPtr<ID2D1EllipseGeometry> dot_geom;
    ID2D1Geometry* geom_ptr = nullptr;
    if (obj.points.size() == 1) {
        const float r = std::max(2.0f, stroke_w * 0.5f);
        if (SUCCEEDED(d2d_factory->CreateEllipseGeometry(
                D2D1::Ellipse(D2D1::Point2F(obj.points[0].x, obj.points[0].y), r, r),
                dot_geom.GetAddressOf()))) {
            geom_ptr = dot_geom.Get();
        }
    } else if (CreateWidenedStrokeGeometry(d2d_factory, obj.points, stroke_w, round_style, mask_geom)) {
        geom_ptr = mask_geom.Get();
    }

    if (!geom_ptr) {
        return;
    }

    ComPtr<ID2D1Layer> layer;
    if (FAILED(rt->CreateLayer(layer.GetAddressOf()))) {
        return;
    }
    rt->PushLayer(
        D2D1::LayerParameters(D2D1::InfiniteRect(), geom_ptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
        layer.Get());
    rt->DrawBitmap(patch_bmp.Get(), dst_rect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    rt->PopLayer();
}

void DrawVectorObject(
    ID2D1Factory* d2d_factory,
    IDWriteFactory* dwrite_factory,
    ID2D1RenderTarget* rt,
    ID2D1StrokeStyle* round_style,
    const AnnotationObject& obj) {
    if (obj.points.empty() || obj.tool == AnnotationTool::Select) {
        return;
    }

    const float eff_opacity = std::clamp(obj.opacity, 0.0f, 1.0f);
    const D2D1_COLOR_F color = ToD2DColor(obj.color, eff_opacity);
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) {
        return;
    }

    const float sw = std::max(1.0f, obj.stroke_width);

    switch (obj.tool) {
    case AnnotationTool::Rect: {
        const D2D1_RECT_F r = ComputeBoundsF(obj.points);
        if (obj.filled) {
            rt->FillRectangle(r, brush.Get());
        }
        if (!obj.filled || obj.stroke_width > 0.0f) {
            rt->DrawRectangle(r, brush.Get(), sw, round_style);
        }
        break;
    }
    case AnnotationTool::Ellipse: {
        const D2D1_RECT_F r = ComputeBoundsF(obj.points);
        const D2D1_ELLIPSE e = D2D1::Ellipse(
            D2D1::Point2F((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f),
            std::max(0.5f, (r.right - r.left) * 0.5f),
            std::max(0.5f, (r.bottom - r.top) * 0.5f));
        if (obj.filled) {
            rt->FillEllipse(e, brush.Get());
        }
        if (!obj.filled || obj.stroke_width > 0.0f) {
            rt->DrawEllipse(e, brush.Get(), sw, round_style);
        }
        break;
    }
    case AnnotationTool::Line: {
        if (obj.points.size() == 1) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(obj.points[0].x, obj.points[0].y), sw * 0.5f, sw * 0.5f), brush.Get());
        } else {
            for (size_t i = 1; i < obj.points.size(); ++i) {
                rt->DrawLine(
                    D2D1::Point2F(obj.points[i - 1].x, obj.points[i - 1].y),
                    D2D1::Point2F(obj.points[i].x, obj.points[i].y),
                    brush.Get(),
                    sw,
                    round_style);
            }
        }
        break;
    }
    case AnnotationTool::Arrow: {
        if (obj.points.size() == 1) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(obj.points[0].x, obj.points[0].y), sw * 0.5f, sw * 0.5f), brush.Get());
            break;
        }
        ComPtr<ID2D1PathGeometry> arrow_geom;
        if (CreateArrowGeometry(d2d_factory, obj.points.front(), obj.points.back(), sw, arrow_geom)) {
            rt->FillGeometry(arrow_geom.Get(), brush.Get());
        } else {
            rt->DrawLine(
                D2D1::Point2F(obj.points.front().x, obj.points.front().y),
                D2D1::Point2F(obj.points.back().x, obj.points.back().y),
                brush.Get(),
                sw,
                round_style);
        }
        break;
    }
    case AnnotationTool::Pen: {
        if (obj.points.size() == 1) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(obj.points[0].x, obj.points[0].y), sw * 0.5f, sw * 0.5f), brush.Get());
            break;
        }
        ComPtr<ID2D1PathGeometry> path;
        if (CreateSmoothPathGeometry(d2d_factory, obj.points, path)) {
            rt->DrawGeometry(path.Get(), brush.Get(), sw, round_style);
        }
        break;
    }
    case AnnotationTool::Highlighter: {
        const D2D1_COLOR_F hl_col = ToD2DColor(obj.color, eff_opacity * 0.42f);
        ComPtr<ID2D1SolidColorBrush> hl_brush;
        if (FAILED(rt->CreateSolidColorBrush(hl_col, hl_brush.GetAddressOf()))) {
            break;
        }
        const float hl_w = std::max(obj.stroke_width * 3.0f, 12.0f);
        if (obj.points.size() == 1) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(obj.points[0].x, obj.points[0].y), hl_w * 0.5f, hl_w * 0.5f), hl_brush.Get());
            break;
        }
        ComPtr<ID2D1PathGeometry> path;
        if (CreateSmoothPathGeometry(d2d_factory, obj.points, path)) {
            rt->DrawGeometry(path.Get(), hl_brush.Get(), hl_w, round_style);
        }
        break;
    }
    case AnnotationTool::Number: {
        const PointF center = obj.points[0];
        const float radius = ComputeNumberBadgeRadius(obj);

        // Subtle drop shadow under the badge.
        ComPtr<ID2D1SolidColorBrush> shadow_brush;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f * eff_opacity), shadow_brush.GetAddressOf()))) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(center.x, center.y + 1.5f), radius, radius), shadow_brush.Get());
        }

        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(center.x, center.y), radius, radius), brush.Get());

        // Crisp white ring border for contrast against any screenshot background.
        ComPtr<ID2D1SolidColorBrush> white_ring;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f * eff_opacity), white_ring.GetAddressOf()))) {
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(center.x, center.y), radius, radius), white_ring.Get(), 1.5f);
        }

        if (dwrite_factory) {
            const std::wstring label = std::to_wstring(obj.number_value > 0 ? obj.number_value : 1);
            const float size_scale = (label.size() >= 3) ? 0.78f : ((label.size() == 2) ? 0.96f : 1.15f);
            const float font_size = std::max(10.0f, radius * size_scale);
            ComPtr<IDWriteTextFormat> fmt;
            if (SUCCEEDED(dwrite_factory->CreateTextFormat(
                    L"Microsoft YaHei UI",
                    nullptr,
                    DWRITE_FONT_WEIGHT_BOLD,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL,
                    font_size,
                    L"zh-CN",
                    fmt.GetAddressOf()))) {
                fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

                const float lum = 0.299f * static_cast<float>(obj.color.r) +
                                  0.587f * static_cast<float>(obj.color.g) +
                                  0.114f * static_cast<float>(obj.color.b);
                const D2D1_COLOR_F text_col = (lum > 180.0f)
                    ? D2D1::ColorF(0.10f, 0.10f, 0.12f, eff_opacity)
                    : D2D1::ColorF(1.0f, 1.0f, 1.0f, eff_opacity);
                ComPtr<ID2D1SolidColorBrush> text_brush;
                if (SUCCEEDED(rt->CreateSolidColorBrush(text_col, text_brush.GetAddressOf()))) {
                    const D2D1_RECT_F layout = D2D1::RectF(
                        center.x - radius,
                        center.y - radius,
                        center.x + radius,
                        center.y + radius);
                    rt->DrawText(
                        label.c_str(),
                        static_cast<UINT32>(label.size()),
                        fmt.Get(),
                        layout,
                        text_brush.Get(),
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }
        break;
    }
    case AnnotationTool::Text: {
        if (obj.text.empty() || !dwrite_factory) {
            break;
        }
        const float font_size = std::max(8.0f, obj.font_size);
        ComPtr<IDWriteTextFormat> fmt;
        if (FAILED(dwrite_factory->CreateTextFormat(
                L"Microsoft YaHei UI",
                nullptr,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,
                font_size,
                L"zh-CN",
                fmt.GetAddressOf()))) {
            break;
        }
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        const PointF p = obj.points[0];
        const D2D1_RECT_F layout = D2D1::RectF(p.x, p.y, p.x + 8192.0f, p.y + 8192.0f);

        // Subtle readability shadow.
        const float lum = 0.299f * static_cast<float>(obj.color.r) +
                          0.587f * static_cast<float>(obj.color.g) +
                          0.114f * static_cast<float>(obj.color.b);
        if (lum > 70.0f) {
            ComPtr<ID2D1SolidColorBrush> sh_brush;
            if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.30f * eff_opacity), sh_brush.GetAddressOf()))) {
                const D2D1_RECT_F sh_layout = D2D1::RectF(p.x + 1.0f, p.y + 1.0f, p.x + 8193.0f, p.y + 8193.0f);
                rt->DrawText(
                    obj.text.c_str(),
                    static_cast<UINT32>(obj.text.size()),
                    fmt.Get(),
                    sh_layout,
                    sh_brush.Get(),
                    D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        rt->DrawText(
            obj.text.c_str(),
            static_cast<UINT32>(obj.text.size()),
            fmt.Get(),
            layout,
            brush.Get(),
            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        break;
    }
    case AnnotationTool::Mosaic:
    case AnnotationTool::Blur:
    case AnnotationTool::Eraser:
    case AnnotationTool::Select:
        break;
    }
}

bool ApplyGeometryClips(
    ID2D1Factory1* d2d_factory,
    IWICImagingFactory* wic_factory,
    const BgraImage& src,
    const std::vector<PointF>* freeform_clip,
    float corner_radius,
    BgraImage& out_img) {
    ComPtr<IWICBitmap> wic_bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (!CreateWicRenderTarget(d2d_factory, wic_factory, src.width, src.height, wic_bmp, rt)) {
        return false;
    }
    ComPtr<ID2D1Bitmap> d2d_bmp;
    if (!CreateD2DBitmapFromImage(rt.Get(), src, d2d_bmp)) {
        return false;
    }

    const float w = static_cast<float>(src.width);
    const float h = static_cast<float>(src.height);

    ComPtr<ID2D1RoundedRectangleGeometry> rr_geom;
    ComPtr<ID2D1Layer> rr_layer;
    const bool use_round = (corner_radius > 0.0f);
    if (use_round) {
        const float max_r = std::min(w, h) * 0.5f;
        const float r = std::clamp(corner_radius, 0.0f, max_r);
        if (FAILED(d2d_factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), r, r),
                rr_geom.GetAddressOf())) ||
            FAILED(rt->CreateLayer(rr_layer.GetAddressOf()))) {
            return false;
        }
    }

    ComPtr<ID2D1PathGeometry> poly_geom;
    ComPtr<ID2D1Layer> poly_layer;
    const bool use_poly = (freeform_clip != nullptr && freeform_clip->size() >= 3);
    if (use_poly) {
        if (!CreatePolygonGeometry(d2d_factory, *freeform_clip, poly_geom) ||
            FAILED(rt->CreateLayer(poly_layer.GetAddressOf()))) {
            return false;
        }
    }

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    if (use_round) {
        rt->PushLayer(
            D2D1::LayerParameters(D2D1::InfiniteRect(), rr_geom.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
            rr_layer.Get());
    }
    if (use_poly) {
        rt->PushLayer(
            D2D1::LayerParameters(D2D1::InfiniteRect(), poly_geom.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
            poly_layer.Get());
    }

    rt->DrawBitmap(d2d_bmp.Get(), D2D1::RectF(0.0f, 0.0f, w, h), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

    if (use_poly) {
        rt->PopLayer();
    }
    if (use_round) {
        rt->PopLayer();
    }

    if (FAILED(rt->EndDraw())) {
        return false;
    }
    return CopyWicBitmapToImage(wic_bmp.Get(), src.width, src.height, out_img);
}

} // namespace

} // namespace snappin::annot_internal

namespace snappin {

using namespace annot_internal;

struct D2DAnnotationRenderer::Impl {
    mutable std::mutex mutex;
    mutable ComPtr<ID2D1Factory1> d2d_factory;
    mutable ComPtr<IDWriteFactory> dwrite_factory;
    mutable ComPtr<ID2D1StrokeStyle> round_style;
    mutable ComPtr<ID2D1StrokeStyle> dashed_style;

    bool EnsureFactories() const {
        if (!d2d_factory || !dwrite_factory) {
            if (!CreateD2DAndDWriteFactories(d2d_factory, dwrite_factory)) {
                return false;
            }
            round_style.Reset();
            dashed_style.Reset();
        }
        if (!round_style) {
            const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND,
                D2D1_LINE_JOIN_ROUND);
            if (FAILED(d2d_factory->CreateStrokeStyle(props, nullptr, 0, round_style.GetAddressOf()))) {
                return false;
            }
        }
        if (!dashed_style) {
            const float dashes[] = {4.0f, 3.0f};
            const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_FLAT,
                D2D1_CAP_STYLE_FLAT,
                D2D1_CAP_STYLE_FLAT,
                D2D1_LINE_JOIN_MITER,
                10.0f,
                D2D1_DASH_STYLE_CUSTOM);
            if (FAILED(d2d_factory->CreateStrokeStyle(
                    props,
                    dashes,
                    static_cast<UINT32>(std::size(dashes)),
                    dashed_style.GetAddressOf()))) {
                return false;
            }
        }
        return true;
    }
};

D2DAnnotationRenderer::D2DAnnotationRenderer()
    : impl_(std::make_unique<Impl>()) {}

D2DAnnotationRenderer::~D2DAnnotationRenderer() = default;

bool D2DAnnotationRenderer::RenderToImage(
    const BgraImage& base_image,
    const AnnotationDocument& doc,
    BgraImage& out_image,
    const std::vector<PointF>* freeform_clip,
    float corner_radius) const {
    if (base_image.empty()) {
        return false;
    }

    ScopedComIfNeeded com_guard;
    if (!com_guard.ok()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->EnsureFactories()) {
        return false;
    }

    ComPtr<IWICImagingFactory> wic_factory;
    if (!CreateWicFactory(wic_factory)) {
        return false;
    }

    const int32_t w = base_image.width;
    const int32_t h = base_image.height;

    ComPtr<IWICBitmap> wic_bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (!CreateWicRenderTarget(impl_->d2d_factory.Get(), wic_factory.Get(), w, h, wic_bmp, rt)) {
        return false;
    }

    ComPtr<ID2D1Bitmap> base_bmp;
    if (!CreateD2DBitmapFromImage(rt.Get(), base_image, base_bmp)) {
        return false;
    }

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    rt->DrawBitmap(
        base_bmp.Get(),
        D2D1::RectF(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)),
        1.0f,
        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

    BgraImage working_snapshot;
    bool snapshot_dirty = true;

    const auto& objs = doc.Objects();
    for (const auto& obj : objs) {
        if (obj.tool == AnnotationTool::Mosaic || obj.tool == AnnotationTool::Blur) {
            if (snapshot_dirty) {
                if (FAILED(rt->EndDraw())) {
                    return false;
                }
                if (!CopyWicBitmapToImage(wic_bmp.Get(), w, h, working_snapshot)) {
                    return false;
                }
                rt->BeginDraw();
                rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                snapshot_dirty = false;
            }
            DrawPixelEffectObject(
                impl_->d2d_factory.Get(),
                rt.Get(),
                impl_->round_style.Get(),
                obj,
                &working_snapshot);
            snapshot_dirty = true;
        } else if (obj.tool == AnnotationTool::Eraser) {
            // Eraser always restores original clean base_image pixels.
            DrawPixelEffectObject(
                impl_->d2d_factory.Get(),
                rt.Get(),
                impl_->round_style.Get(),
                obj,
                &base_image);
            snapshot_dirty = true;
        } else {
            DrawVectorObject(
                impl_->d2d_factory.Get(),
                impl_->dwrite_factory.Get(),
                rt.Get(),
                impl_->round_style.Get(),
                obj);
            snapshot_dirty = true;
        }
    }

    if (FAILED(rt->EndDraw())) {
        return false;
    }

    BgraImage composited;
    if (!CopyWicBitmapToImage(wic_bmp.Get(), w, h, composited)) {
        return false;
    }

    const bool has_clip = (corner_radius > 0.0f) || (freeform_clip != nullptr && freeform_clip->size() >= 3);
    if (!has_clip) {
        out_image = std::move(composited);
        return true;
    }

    return ApplyGeometryClips(
        impl_->d2d_factory.Get(),
        wic_factory.Get(),
        composited,
        freeform_clip,
        corner_radius,
        out_image);
}

bool D2DAnnotationRenderer::RenderToTarget(
    ID2D1RenderTarget* target,
    const AnnotationDocument& doc,
    float offset_x,
    float offset_y,
    float scale,
    const BgraImage* base_image) const {
    if (!target) {
        return false;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->EnsureFactories()) {
        return false;
    }

    // Retrieve the render target's own factory so geometries and stroke styles
    // never trigger D2DERR_WRONG_FACTORY when called from CaptureOverlay / PinRenderer.
    ComPtr<ID2D1Factory> target_factory;
    target->GetFactory(target_factory.GetAddressOf());
    if (!target_factory) {
        return false;
    }

    ComPtr<ID2D1StrokeStyle> target_round_style;
    ComPtr<ID2D1StrokeStyle> target_dashed_style;
    if (target_factory.Get() == static_cast<ID2D1Factory*>(impl_->d2d_factory.Get())) {
        target_round_style = impl_->round_style;
        target_dashed_style = impl_->dashed_style;
    } else {
        const D2D1_STROKE_STYLE_PROPERTIES round_props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND);
        if (FAILED(target_factory->CreateStrokeStyle(round_props, nullptr, 0, target_round_style.GetAddressOf()))) {
            return false;
        }
        const float dashes[] = {4.0f, 3.0f};
        const D2D1_STROKE_STYLE_PROPERTIES dashed_props = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_FLAT,
            D2D1_CAP_STYLE_FLAT,
            D2D1_CAP_STYLE_FLAT,
            D2D1_LINE_JOIN_MITER,
            10.0f,
            D2D1_DASH_STYLE_CUSTOM);
        if (FAILED(target_factory->CreateStrokeStyle(
                dashed_props,
                dashes,
                static_cast<UINT32>(std::size(dashes)),
                target_dashed_style.GetAddressOf()))) {
            return false;
        }
    }

    D2D1_MATRIX_3X2_F old_transform{};
    target->GetTransform(&old_transform);
    const D2D1_ANTIALIAS_MODE old_aa = target->GetAntialiasMode();

    const float safe_scale = (scale > 1e-4f) ? scale : 1.0f;
    const D2D1_MATRIX_3X2_F local_xf =
        D2D1::Matrix3x2F::Scale(safe_scale, safe_scale) *
        D2D1::Matrix3x2F::Translation(offset_x, offset_y);
    target->SetTransform(local_xf * old_transform);
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    for (const auto& obj : doc.Objects()) {
        if (obj.tool == AnnotationTool::Mosaic ||
            obj.tool == AnnotationTool::Blur ||
            obj.tool == AnnotationTool::Eraser) {
            DrawPixelEffectObject(
                target_factory.Get(),
                target,
                target_round_style.Get(),
                obj,
                base_image);
        } else {
            DrawVectorObject(
                target_factory.Get(),
                impl_->dwrite_factory.Get(),
                target,
                target_round_style.Get(),
                obj);
        }

        if (obj.selected || obj.id == doc.SelectedId()) {
            DrawSelectionHandles(target, target_dashed_style.Get(), obj);
        }
    }

    target->SetAntialiasMode(old_aa);
    target->SetTransform(old_transform);
    return true;
}

} // namespace snappin
