#include "annotation_internal.h"

#include <d3d11.h>
#include <dxgi.h>
#include <d2d1effects.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace snappin::annot_internal {

BgraImage BuildFallbackShadowImage(
    int32_t src_w,
    int32_t src_h,
    float corner_radius,
    float blur_radius,
    const ColorRgba& shadow_color) {
    BgraImage out;
    if (src_w <= 0 || src_h <= 0) {
        return out;
    }
    const int32_t rad = std::clamp(static_cast<int32_t>(std::ceil(blur_radius * 0.5f)), 1, 32);
    const int32_t margin = rad * 3;
    const int32_t total_w = src_w + margin * 2;
    const int32_t total_h = src_h + margin * 2;

    BgraImage mask;
    mask.Allocate(total_w, total_h);

    const float r = std::clamp(corner_radius, 0.0f, std::min(static_cast<float>(src_w), static_cast<float>(src_h)) * 0.5f);
    const uint8_t sa = shadow_color.a;
    const uint8_t sr = static_cast<uint8_t>((static_cast<uint32_t>(shadow_color.r) * sa) / 255);
    const uint8_t sg = static_cast<uint8_t>((static_cast<uint32_t>(shadow_color.g) * sa) / 255);
    const uint8_t sb = static_cast<uint8_t>((static_cast<uint32_t>(shadow_color.b) * sa) / 255);

    for (int32_t y = 0; y < src_h; ++y) {
        uint8_t* row = mask.RowPtr(margin + y);
        for (int32_t x = 0; x < src_w; ++x) {
            bool inside = true;
            if (r > 0.0f) {
                const float px = static_cast<float>(x) + 0.5f;
                const float py = static_cast<float>(y) + 0.5f;
                float cx = 0.0f, cy = 0.0f;
                bool in_corner = false;
                if (px < r && py < r) {
                    cx = r; cy = r; in_corner = true;
                } else if (px > src_w - r && py < r) {
                    cx = src_w - r; cy = r; in_corner = true;
                } else if (px < r && py > src_h - r) {
                    cx = r; cy = src_h - r; in_corner = true;
                } else if (px > src_w - r && py > src_h - r) {
                    cx = src_w - r; cy = src_h - r; in_corner = true;
                }
                if (in_corner) {
                    const float dx = px - cx;
                    const float dy = py - cy;
                    inside = (dx * dx + dy * dy <= r * r);
                }
            }
            if (inside) {
                const int32_t ox = margin + x;
                row[ox * 4 + 0] = sb;
                row[ox * 4 + 1] = sg;
                row[ox * 4 + 2] = sr;
                row[ox * 4 + 3] = sa;
            }
        }
    }

    return BuildBlurRegion(mask, RectI{0, 0, total_w, total_h}, rad);
}

namespace {

// Exact UUID of CLSID_D2D1Shadow from <d2d1effects.h> (avoids requiring dxguid.lib in CMakeLists.txt).
constexpr GUID kClsidD2D1Shadow = {
    0xC67EA361, 0x1863, 0x4E69, {0x89, 0xDB, 0x69, 0x5D, 0x3E, 0x9A, 0x5B, 0x6B}
};

bool FillCardBackground(
    ID2D1RenderTarget* rt,
    float out_w,
    float out_h,
    const BeautifyOptions& options) {
    if (options.transparent_background) {
        return true;
    }
    const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, out_w, out_h);
    if (options.use_gradient) {
        const float rad = options.gradient_angle_deg * (std::numbers::pi_v<float> / 180.0f);
        const float dir_x = std::cos(rad);
        const float dir_y = std::sin(rad);
        const float half_len = 0.5f * (std::abs(dir_x) * out_w + std::abs(dir_y) * out_h);
        const float cx = out_w * 0.5f;
        const float cy = out_h * 0.5f;

        D2D1_GRADIENT_STOP stops[2]{};
        stops[0].position = 0.0f;
        stops[0].color = ToD2DColor(options.bg_color_start);
        stops[1].position = 1.0f;
        stops[1].color = ToD2DColor(options.bg_color_end);

        ComPtr<ID2D1GradientStopCollection> stop_col;
        if (FAILED(rt->CreateGradientStopCollection(stops, 2, stop_col.GetAddressOf()))) {
            return false;
        }
        ComPtr<ID2D1LinearGradientBrush> grad_brush;
        if (FAILED(rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(cx - dir_x * half_len, cy - dir_y * half_len),
                    D2D1::Point2F(cx + dir_x * half_len, cy + dir_y * half_len)),
                stop_col.Get(),
                grad_brush.GetAddressOf()))) {
            return false;
        }
        rt->FillRectangle(full, grad_brush.Get());
        return true;
    }

    ComPtr<ID2D1SolidColorBrush> solid;
    if (FAILED(rt->CreateSolidColorBrush(ToD2DColor(options.bg_color_start), solid.GetAddressOf()))) {
        return false;
    }
    rt->FillRectangle(full, solid.Get());
    return true;
}

bool DrawImageWithOptionalRoundClip(
    ID2D1Factory1* d2d_factory,
    ID2D1RenderTarget* rt,
    ID2D1Bitmap* img_bmp,
    const D2D1_RECT_F& dst_rect,
    bool rounded,
    float radius) {
    if (!rounded || radius <= 0.0f) {
        rt->DrawBitmap(img_bmp, dst_rect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return true;
    }
    const float w = dst_rect.right - dst_rect.left;
    const float h = dst_rect.bottom - dst_rect.top;
    const float r = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);

    ComPtr<ID2D1RoundedRectangleGeometry> rr_geom;
    ComPtr<ID2D1Layer> layer;
    if (FAILED(d2d_factory->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(dst_rect, r, r),
            rr_geom.GetAddressOf())) ||
        FAILED(rt->CreateLayer(layer.GetAddressOf()))) {
        return false;
    }

    rt->PushLayer(
        D2D1::LayerParameters(D2D1::InfiniteRect(), rr_geom.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
        layer.Get());
    rt->DrawBitmap(img_bmp, dst_rect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    rt->PopLayer();
    return true;
}

// Primary card beautify path using Direct2D 1.1 ID2D1DeviceContext + CLSID_D2D1Shadow.
bool ApplyBeautifyWithD2DEffect(
    ID2D1Factory1* d2d_factory,
    const BgraImage& src,
    const BeautifyOptions& options,
    int32_t pad,
    int32_t out_w,
    int32_t out_h,
    BgraImage& out_img) {
    D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3
    };
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    ComPtr<ID3D11Device> d3d_device;
    ComPtr<ID3D11DeviceContext> d3d_context;

    // WARP guarantees deterministic offscreen rendering even in headless / sandbox sessions.
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_WARP,
        nullptr,
        flags,
        feature_levels,
        static_cast<UINT>(std::size(feature_levels)),
        D3D11_SDK_VERSION,
        d3d_device.GetAddressOf(),
        nullptr,
        d3d_context.GetAddressOf());
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            feature_levels,
            static_cast<UINT>(std::size(feature_levels)),
            D3D11_SDK_VERSION,
            d3d_device.GetAddressOf(),
            nullptr,
            d3d_context.GetAddressOf());
        if (FAILED(hr)) {
            return false;
        }
    }

    ComPtr<IDXGIDevice> dxgi_device;
    if (FAILED(d3d_device.As(&dxgi_device))) {
        return false;
    }

    ComPtr<ID2D1Device> d2d_device;
    if (FAILED(d2d_factory->CreateDevice(dxgi_device.Get(), d2d_device.GetAddressOf()))) {
        return false;
    }
    ComPtr<ID2D1DeviceContext> dc;
    if (FAILED(d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc.GetAddressOf()))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC tex_desc{};
    tex_desc.Width = static_cast<UINT>(out_w);
    tex_desc.Height = static_cast<UINT>(out_h);
    tex_desc.MipLevels = 1;
    tex_desc.ArraySize = 1;
    tex_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    tex_desc.SampleDesc.Count = 1;
    tex_desc.Usage = D3D11_USAGE_DEFAULT;
    tex_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> target_tex;
    if (FAILED(d3d_device->CreateTexture2D(&tex_desc, nullptr, target_tex.GetAddressOf()))) {
        return false;
    }
    ComPtr<IDXGISurface> target_surface;
    if (FAILED(target_tex.As(&target_surface))) {
        return false;
    }

    const D2D1_BITMAP_PROPERTIES1 target_props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);
    ComPtr<ID2D1Bitmap1> target_bmp;
    if (FAILED(dc->CreateBitmapFromDxgiSurface(target_surface.Get(), target_props, target_bmp.GetAddressOf()))) {
        return false;
    }

    // Prepare the (optionally rounded-corner) inner image bitmap as both draw source and shadow alpha input.
    BgraImage inner_img;
    if (options.rounded_corners && options.corner_radius > 0.0f) {
        if (!ImageBeautifier::ApplyRoundedCorners(src, options.corner_radius, inner_img)) {
            return false;
        }
    } else {
        inner_img = src;
    }

    ComPtr<ID2D1Bitmap> inner_bmp;
    if (!CreateD2DBitmapFromImage(dc.Get(), inner_img, inner_bmp)) {
        return false;
    }

    // Build shadow input mask bitmap with opaque alpha inside the inner image shape.
    ComPtr<ID2D1Effect> shadow_effect;
    const bool draw_shadow = options.shadow_enabled && options.shadow_blur > 0.0f && options.shadow_color.a > 0;
    if (draw_shadow) {
        if (FAILED(dc->CreateEffect(kClsidD2D1Shadow, shadow_effect.GetAddressOf()))) {
            return false;
        }
        // Create an opaque silhouette bitmap if the source image itself has partial transparency,
        // or feed inner_bmp directly so transparent areas don't cast false shadows.
        shadow_effect->SetInput(0, inner_bmp.Get());
        const float std_dev = std::clamp(options.shadow_blur * 0.5f, 0.5f, 64.0f);
        shadow_effect->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, std_dev);
        shadow_effect->SetValue(D2D1_SHADOW_PROP_COLOR, ToD2DColor(options.shadow_color));
        shadow_effect->SetValue(D2D1_SHADOW_PROP_OPTIMIZATION, D2D1_SHADOW_OPTIMIZATION_BALANCED);
    }

    dc->SetTarget(target_bmp.Get());
    dc->BeginDraw();
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    if (!FillCardBackground(dc.Get(), static_cast<float>(out_w), static_cast<float>(out_h), options)) {
        dc->EndDraw();
        return false;
    }

    if (draw_shadow && shadow_effect) {
        dc->DrawImage(
            shadow_effect.Get(),
            D2D1::Point2F(
                static_cast<float>(pad) + options.shadow_offset_x,
                static_cast<float>(pad) + options.shadow_offset_y));
    }

    const D2D1_RECT_F inner_rect = D2D1::RectF(
        static_cast<float>(pad),
        static_cast<float>(pad),
        static_cast<float>(pad + src.width),
        static_cast<float>(pad + src.height));
    // inner_img already has rounded corners clipped via PushLayer+PER_PRIMITIVE AA.
    dc->DrawBitmap(inner_bmp.Get(), inner_rect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

    if (FAILED(dc->EndDraw())) {
        return false;
    }

    // Read pixels back through a CPU staging texture.
    D3D11_TEXTURE2D_DESC staging_desc = tex_desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging_tex;
    if (FAILED(d3d_device->CreateTexture2D(&staging_desc, nullptr, staging_tex.GetAddressOf()))) {
        return false;
    }
    d3d_context->CopyResource(staging_tex.Get(), target_tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3d_context->Map(staging_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }

    out_img.Allocate(out_w, out_h);
    const size_t row_bytes = static_cast<size_t>(out_w) * 4;
    const uint8_t* src_bytes = static_cast<const uint8_t*>(mapped.pData);
    for (int32_t y = 0; y < out_h; ++y) {
        std::memcpy(
            out_img.RowPtr(y),
            src_bytes + static_cast<size_t>(y) * static_cast<size_t>(mapped.RowPitch),
            row_bytes);
    }
    d3d_context->Unmap(staging_tex.Get(), 0);
    return true;
}

// Graceful WIC + CPU Gaussian shadow fallback if D3D11/D2D1 effect creation fails.
bool ApplyBeautifyFallbackWic(
    ID2D1Factory1* d2d_factory,
    IWICImagingFactory* wic_factory,
    const BgraImage& src,
    const BeautifyOptions& options,
    int32_t pad,
    int32_t out_w,
    int32_t out_h,
    BgraImage& out_img) {
    ComPtr<IWICBitmap> wic_bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (!CreateWicRenderTarget(d2d_factory, wic_factory, out_w, out_h, wic_bmp, rt)) {
        return false;
    }
    ComPtr<ID2D1Bitmap> src_bmp;
    if (!CreateD2DBitmapFromImage(rt.Get(), src, src_bmp)) {
        return false;
    }

    BgraImage shadow_img;
    ComPtr<ID2D1Bitmap> shadow_bmp;
    const bool draw_shadow = options.shadow_enabled && options.shadow_blur > 0.0f && options.shadow_color.a > 0;
    if (draw_shadow) {
        shadow_img = BuildFallbackShadowImage(
            src.width,
            src.height,
            options.rounded_corners ? options.corner_radius : 0.0f,
            options.shadow_blur,
            options.shadow_color);
        if (!shadow_img.empty()) {
            CreateD2DBitmapFromImage(rt.Get(), shadow_img, shadow_bmp);
        }
    }

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    if (!FillCardBackground(rt.Get(), static_cast<float>(out_w), static_cast<float>(out_h), options)) {
        rt->EndDraw();
        return false;
    }

    if (shadow_bmp) {
        const float margin_x = static_cast<float>(shadow_img.width - src.width) * 0.5f;
        const float margin_y = static_cast<float>(shadow_img.height - src.height) * 0.5f;
        const D2D1_RECT_F sh_rect = D2D1::RectF(
            static_cast<float>(pad) + options.shadow_offset_x - margin_x,
            static_cast<float>(pad) + options.shadow_offset_y - margin_y,
            static_cast<float>(pad) + options.shadow_offset_x - margin_x + static_cast<float>(shadow_img.width),
            static_cast<float>(pad) + options.shadow_offset_y - margin_y + static_cast<float>(shadow_img.height));
        rt->DrawBitmap(shadow_bmp.Get(), sh_rect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }

    const D2D1_RECT_F inner_rect = D2D1::RectF(
        static_cast<float>(pad),
        static_cast<float>(pad),
        static_cast<float>(pad + src.width),
        static_cast<float>(pad + src.height));
    if (!DrawImageWithOptionalRoundClip(
            d2d_factory,
            rt.Get(),
            src_bmp.Get(),
            inner_rect,
            options.rounded_corners,
            options.corner_radius)) {
        rt->EndDraw();
        return false;
    }

    if (FAILED(rt->EndDraw())) {
        return false;
    }
    return CopyWicBitmapToImage(wic_bmp.Get(), out_w, out_h, out_img);
}

} // namespace

} // namespace snappin::annot_internal

namespace snappin {

using namespace annot_internal;

bool ImageBeautifier::ApplyRoundedCorners(const BgraImage& src, float radius, BgraImage& out_img) {
    if (src.empty()) {
        return false;
    }
    if (radius <= 0.0f) {
        out_img = src.Clone();
        return true;
    }

    ScopedComIfNeeded com_guard;
    if (!com_guard.ok()) {
        return false;
    }

    ComPtr<ID2D1Factory1> d2d_factory;
    ComPtr<IDWriteFactory> dwrite_factory;
    if (!CreateD2DAndDWriteFactories(d2d_factory, dwrite_factory)) {
        return false;
    }
    ComPtr<IWICImagingFactory> wic_factory;
    if (!CreateWicFactory(wic_factory)) {
        return false;
    }

    ComPtr<IWICBitmap> wic_bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (!CreateWicRenderTarget(d2d_factory.Get(), wic_factory.Get(), src.width, src.height, wic_bmp, rt)) {
        return false;
    }
    ComPtr<ID2D1Bitmap> d2d_bmp;
    if (!CreateD2DBitmapFromImage(rt.Get(), src, d2d_bmp)) {
        return false;
    }

    const float w = static_cast<float>(src.width);
    const float h = static_cast<float>(src.height);
    const float r = std::clamp(radius, 0.0f, std::min(w, h) * 0.5f);

    ComPtr<ID2D1RoundedRectangleGeometry> rr_geom;
    if (FAILED(d2d_factory->CreateRoundedRectangleGeometry(
            D2D1::RoundedRect(D2D1::RectF(0.0f, 0.0f, w, h), r, r),
            rr_geom.GetAddressOf()))) {
        return false;
    }
    ComPtr<ID2D1Layer> layer;
    if (FAILED(rt->CreateLayer(layer.GetAddressOf()))) {
        return false;
    }

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    rt->PushLayer(
        D2D1::LayerParameters(D2D1::InfiniteRect(), rr_geom.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
        layer.Get());
    rt->DrawBitmap(d2d_bmp.Get(), D2D1::RectF(0.0f, 0.0f, w, h), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    rt->PopLayer();
    if (FAILED(rt->EndDraw())) {
        return false;
    }

    return CopyWicBitmapToImage(wic_bmp.Get(), src.width, src.height, out_img);
}

bool ImageBeautifier::ApplyFreeformClip(
    const BgraImage& src,
    const std::vector<PointF>& polygon,
    BgraImage& out_img) {
    if (src.empty() || polygon.size() < 3) {
        return false;
    }

    ScopedComIfNeeded com_guard;
    if (!com_guard.ok()) {
        return false;
    }

    ComPtr<ID2D1Factory1> d2d_factory;
    ComPtr<IDWriteFactory> dwrite_factory;
    if (!CreateD2DAndDWriteFactories(d2d_factory, dwrite_factory)) {
        return false;
    }
    ComPtr<IWICImagingFactory> wic_factory;
    if (!CreateWicFactory(wic_factory)) {
        return false;
    }

    ComPtr<IWICBitmap> wic_bmp;
    ComPtr<ID2D1RenderTarget> rt;
    if (!CreateWicRenderTarget(d2d_factory.Get(), wic_factory.Get(), src.width, src.height, wic_bmp, rt)) {
        return false;
    }
    ComPtr<ID2D1Bitmap> d2d_bmp;
    if (!CreateD2DBitmapFromImage(rt.Get(), src, d2d_bmp)) {
        return false;
    }

    ComPtr<ID2D1PathGeometry> poly_geom;
    if (!CreatePolygonGeometry(d2d_factory.Get(), polygon, poly_geom)) {
        return false;
    }
    ComPtr<ID2D1Layer> layer;
    if (FAILED(rt->CreateLayer(layer.GetAddressOf()))) {
        return false;
    }

    const float w = static_cast<float>(src.width);
    const float h = static_cast<float>(src.height);

    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    rt->PushLayer(
        D2D1::LayerParameters(D2D1::InfiniteRect(), poly_geom.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
        layer.Get());
    rt->DrawBitmap(d2d_bmp.Get(), D2D1::RectF(0.0f, 0.0f, w, h), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    rt->PopLayer();
    if (FAILED(rt->EndDraw())) {
        return false;
    }

    return CopyWicBitmapToImage(wic_bmp.Get(), src.width, src.height, out_img);
}

bool ImageBeautifier::ApplyBeautify(
    const BgraImage& src,
    const BeautifyOptions& options,
    BgraImage& out_img) {
    if (src.empty()) {
        return false;
    }

    const int32_t pad = std::max(0, options.padding);
    const int32_t out_w = src.width + pad * 2;
    const int32_t out_h = src.height + pad * 2;
    if (out_w <= 0 || out_h <= 0) {
        return false;
    }

    ScopedComIfNeeded com_guard;
    if (!com_guard.ok()) {
        return false;
    }

    ComPtr<ID2D1Factory1> d2d_factory;
    ComPtr<IDWriteFactory> dwrite_factory;
    if (!CreateD2DAndDWriteFactories(d2d_factory, dwrite_factory)) {
        return false;
    }

    // Prefer Direct2D 1.1 CLSID_D2D1Shadow effect path.
    if (ApplyBeautifyWithD2DEffect(d2d_factory.Get(), src, options, pad, out_w, out_h, out_img)) {
        return true;
    }

    // Graceful software fallback if D3D11/D2D1 effect path is unavailable.
    ComPtr<IWICImagingFactory> wic_factory;
    if (!CreateWicFactory(wic_factory)) {
        return false;
    }
    return ApplyBeautifyFallbackWic(d2d_factory.Get(), wic_factory.Get(), src, options, pad, out_w, out_h, out_img);
}

} // namespace snappin
