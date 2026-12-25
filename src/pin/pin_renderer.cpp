#include "pin_renderer.h"

#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>

#include "snappin/common.h"

namespace snappin::pin_detail {

namespace {

struct IconGuard {
    HICON icon = nullptr;
    explicit IconGuard(HICON h = nullptr) noexcept : icon(h) {}
    ~IconGuard() noexcept {
        if (icon != nullptr) {
            DestroyIcon(icon);
        }
    }
    IconGuard(const IconGuard&) = delete;
    IconGuard& operator=(const IconGuard&) = delete;
    HICON get() const noexcept { return icon; }
    explicit operator bool() const noexcept { return icon != nullptr; }
};

inline uint8_t ClampByte(int32_t v) noexcept {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

inline D2D1_COLOR_F ToD2DColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return D2D1::ColorF(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        static_cast<float>(a) / 255.0f);
}

// Single-pass horizontal box blur on 8-bit grayscale buffer with clamped edges.
void BoxBlurH(const uint8_t* src, uint8_t* dst, int32_t w, int32_t h, int32_t r) {
    const float inv = 1.0f / static_cast<float>(r * 2 + 1);
    for (int32_t y = 0; y < h; ++y) {
        const uint8_t* srow = src + static_cast<size_t>(y) * static_cast<size_t>(w);
        uint8_t* drow = dst + static_cast<size_t>(y) * static_cast<size_t>(w);
        int32_t acc = srow[0] * (r + 1);
        for (int32_t x = 1; x <= r; ++x) {
            acc += srow[std::min(x, w - 1)];
        }
        for (int32_t x = 0; x < w; ++x) {
            drow[x] = static_cast<uint8_t>(static_cast<float>(acc) * inv + 0.5f);
            const int32_t add_idx = std::min(x + r + 1, w - 1);
            const int32_t sub_idx = std::max(x - r, 0);
            acc += static_cast<int32_t>(srow[add_idx]) - static_cast<int32_t>(srow[sub_idx]);
        }
    }
}

void BoxBlurV(const uint8_t* src, uint8_t* dst, int32_t w, int32_t h, int32_t r) {
    const float inv = 1.0f / static_cast<float>(r * 2 + 1);
    for (int32_t x = 0; x < w; ++x) {
        int32_t acc = src[x] * (r + 1);
        for (int32_t y = 1; y <= r; ++y) {
            const int32_t cy = std::min(y, h - 1);
            acc += src[static_cast<size_t>(cy) * static_cast<size_t>(w) + static_cast<size_t>(x)];
        }
        for (int32_t y = 0; y < h; ++y) {
            dst[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] =
                static_cast<uint8_t>(static_cast<float>(acc) * inv + 0.5f);
            const int32_t add_y = std::min(y + r + 1, h - 1);
            const int32_t sub_y = std::max(y - r, 0);
            acc += static_cast<int32_t>(src[static_cast<size_t>(add_y) * static_cast<size_t>(w) + static_cast<size_t>(x)]) -
                   static_cast<int32_t>(src[static_cast<size_t>(sub_y) * static_cast<size_t>(w) + static_cast<size_t>(x)]);
        }
    }
}

// Signed distance approximation for rounded rectangle alpha mask (anti-aliased edge).
void FillRoundedRectAlphaMask(
    std::vector<uint8_t>& mask,
    int32_t mask_w,
    int32_t mask_h,
    float rx,
    float ry,
    float rw,
    float rh,
    float radius) {
    const float r = std::clamp(radius, 0.0f, std::min(rw, rh) * 0.5f);
    const float cx = rx + rw * 0.5f;
    const float cy = ry + rh * 0.5f;
    const float half_w = rw * 0.5f - r;
    const float half_h = rh * 0.5f - r;

    const int32_t min_y = std::max(0, static_cast<int32_t>(std::floor(ry)) - 1);
    const int32_t max_y = std::min(mask_h - 1, static_cast<int32_t>(std::ceil(ry + rh)) + 1);
    const int32_t min_x = std::max(0, static_cast<int32_t>(std::floor(rx)) - 1);
    const int32_t max_x = std::min(mask_w - 1, static_cast<int32_t>(std::ceil(rx + rw)) + 1);

    for (int32_t y = min_y; y <= max_y; ++y) {
        const float dy = std::max(std::fabs((static_cast<float>(y) + 0.5f) - cy) - half_h, 0.0f);
        uint8_t* row = mask.data() + static_cast<size_t>(y) * static_cast<size_t>(mask_w);
        for (int32_t x = min_x; x <= max_x; ++x) {
            const float dx = std::max(std::fabs((static_cast<float>(x) + 0.5f) - cx) - half_w, 0.0f);
            const float dist = std::sqrt(dx * dx + dy * dy) - r;
            const float cov = std::clamp(0.5f - dist, 0.0f, 1.0f);
            row[x] = ClampByte(static_cast<int32_t>(cov * 255.0f + 0.5f));
        }
    }
}

void CompositePremulSrcOver(BgraImage& dst, const BgraImage& src, int32_t dst_x, int32_t dst_y) {
    if (dst.empty() || src.empty()) return;
    const int32_t x0 = std::max(0, dst_x);
    const int32_t y0 = std::max(0, dst_y);
    const int32_t x1 = std::min(dst.width, dst_x + src.width);
    const int32_t y1 = std::min(dst.height, dst_y + src.height);
    if (x0 >= x1 || y0 >= y1) return;

    for (int32_t y = y0; y < y1; ++y) {
        const uint8_t* srow = src.ConstRowPtr(y - dst_y) + static_cast<size_t>(x0 - dst_x) * 4;
        uint8_t* drow = dst.RowPtr(y) + static_cast<size_t>(x0) * 4;
        for (int32_t x = x0; x < x1; ++x) {
            const uint32_t sa = srow[3];
            if (sa == 255) {
                drow[0] = srow[0];
                drow[1] = srow[1];
                drow[2] = srow[2];
                drow[3] = 255;
            } else if (sa > 0) {
                const uint32_t inv = 255u - sa;
                drow[0] = static_cast<uint8_t>(std::min<uint32_t>(255u, srow[0] + (drow[0] * inv + 127u) / 255u));
                drow[1] = static_cast<uint8_t>(std::min<uint32_t>(255u, srow[1] + (drow[1] * inv + 127u) / 255u));
                drow[2] = static_cast<uint8_t>(std::min<uint32_t>(255u, srow[2] + (drow[2] * inv + 127u) / 255u));
                drow[3] = static_cast<uint8_t>(std::min<uint32_t>(255u, sa + (drow[3] * inv + 127u) / 255u));
            }
            srow += 4;
            drow += 4;
        }
    }
}

std::wstring ExtractFileName(const std::wstring& path) {
    std::wstring p = path;
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
        p.pop_back();
    }
    const size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return p;
    return p.substr(pos + 1);
}

std::wstring ExtractParentDir(const std::wstring& path) {
    std::wstring p = path;
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
        p.pop_back();
    }
    const size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return L"";
    if (pos == 2 && p[1] == L':') return p.substr(0, 3);
    return p.substr(0, pos);
}

std::wstring TruncateMiddlePath(const std::wstring& path, size_t max_chars) {
    if (path.size() <= max_chars || max_chars < 10) return path;
    const size_t head = (max_chars - 3) / 2;
    const size_t tail = max_chars - 3 - head;
    return path.substr(0, head) + L"..." + path.substr(path.size() - tail);
}

} // namespace

void GaussianBlurMask(std::vector<uint8_t>& mask, int32_t width, int32_t height, int32_t radius) {
    if (width <= 0 || height <= 0 || radius <= 0) return;
    if (mask.size() < static_cast<size_t>(width) * static_cast<size_t>(height)) return;

    const int32_t r = std::max(1, radius / 3);
    std::vector<uint8_t> tmp(static_cast<size_t>(width) * static_cast<size_t>(height), 0);

    // Three box blur passes approximate a true Gaussian blur cleanly.
    for (int pass = 0; pass < 3; ++pass) {
        BoxBlurH(mask.data(), tmp.data(), width, height, r);
        BoxBlurV(tmp.data(), mask.data(), width, height, r);
    }
}

BgraImage TransformImage(const BgraImage& src, const ImageTransform& raw_xform) {
    if (src.empty()) return {};
    ImageTransform xform = raw_xform;
    xform.Normalize();
    if (xform.IsIdentity()) {
        return src.Clone();
    }

    const int32_t sw = src.width;
    const int32_t sh = src.height;
    const bool swap_wh = (xform.rotation_deg == 90 || xform.rotation_deg == 270);
    const int32_t dw = swap_wh ? sh : sw;
    const int32_t dh = swap_wh ? sw : sh;

    BgraImage dst;
    dst.Allocate(dw, dh);

    for (int32_t dy = 0; dy < dh; ++dy) {
        const int32_t ry = xform.flip_v ? (dh - 1 - dy) : dy;
        uint8_t* drow = dst.RowPtr(dy);
        for (int32_t dx = 0; dx < dw; ++dx) {
            const int32_t rx = xform.flip_h ? (dw - 1 - dx) : dx;
            int32_t sx = rx;
            int32_t sy = ry;
            switch (xform.rotation_deg) {
                case 90:
                    sx = ry;
                    sy = sh - 1 - rx;
                    break;
                case 180:
                    sx = sw - 1 - rx;
                    sy = sh - 1 - ry;
                    break;
                case 270:
                    sx = sw - 1 - ry;
                    sy = rx;
                    break;
                default:
                    break;
            }
            const uint8_t* sp = src.ConstRowPtr(sy) + static_cast<size_t>(sx) * 4;
            uint8_t* dp = drow + static_cast<size_t>(dx) * 4;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = sp[3];
        }
    }
    return dst;
}

std::wstring FormatFileSize(uint64_t bytes) {
    wchar_t buf[64]{};
    constexpr double kKb = 1024.0;
    constexpr double kMb = kKb * 1024.0;
    constexpr double kGb = kMb * 1024.0;
    const double d = static_cast<double>(bytes);
    if (bytes < 1024ULL) {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (d < kMb) {
        swprintf_s(buf, L"%.1f KB", d / kKb);
    } else if (d < kGb) {
        swprintf_s(buf, L"%.2f MB", d / kMb);
    } else {
        swprintf_s(buf, L"%.2f GB", d / kGb);
    }
    return buf;
}

bool PresentLayeredWindow(
    HWND hwnd,
    int32_t win_x,
    int32_t win_y,
    const BgraImage& canvas,
    uint8_t global_alpha) {
    if (!IsWindow(hwnd) || canvas.empty()) return false;

    WindowDcGuard screen_dc(nullptr, GetDC(nullptr));
    if (!screen_dc) return false;

    DcGuard mem_dc(CreateCompatibleDC(screen_dc.get()));
    if (!mem_dc) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = canvas.width;
    bmi.bmiHeader.biHeight = -canvas.height; // Top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dib_bits = nullptr;
    BitmapGuard dib(CreateDIBSection(screen_dc.get(), &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0));
    if (!dib || dib_bits == nullptr) return false;

    const size_t row_bytes = static_cast<size_t>(canvas.width) * 4;
    uint8_t* dst = static_cast<uint8_t*>(dib_bits);
    for (int32_t y = 0; y < canvas.height; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * row_bytes, canvas.ConstRowPtr(y), row_bytes);
    }

    HGDIOBJ old_obj = SelectObject(mem_dc.get(), dib.get());

    POINT pt_dst{win_x, win_y};
    SIZE sz{canvas.width, canvas.height};
    POINT pt_src{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = global_alpha;
    bf.AlphaFormat = AC_SRC_ALPHA;

    const BOOL ok = UpdateLayeredWindow(
        hwnd,
        screen_dc.get(),
        &pt_dst,
        &sz,
        mem_dc.get(),
        &pt_src,
        0,
        &bf,
        ULW_ALPHA);

    SelectObject(mem_dc.get(), old_obj);
    return ok != FALSE;
}

bool MoveAndFadeLayeredWindow(HWND hwnd, int32_t win_x, int32_t win_y, uint8_t global_alpha) {
    if (!IsWindow(hwnd)) return false;
    POINT pt_dst{win_x, win_y};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = global_alpha;
    bf.AlphaFormat = AC_SRC_ALPHA;
    return UpdateLayeredWindow(hwnd, nullptr, &pt_dst, nullptr, nullptr, nullptr, 0, &bf, ULW_ALPHA) != FALSE;
}

void PinRenderer::ReleaseResources() noexcept {
    dwrite_factory_.Reset();
    d2d_factory_.Reset();
    wic_factory_.Reset();
}

bool PinRenderer::EnsureFactories() {
    if (!d2d_factory_) {
        const HRESULT hr = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            d2d_factory_.GetAddressOf());
        if (FAILED(hr)) {
            Logger::Error("PinRenderer: D2D1CreateFactory failed");
            return false;
        }
    }
    if (!dwrite_factory_) {
        const HRESULT hr = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwrite_factory_.GetAddressOf()));
        if (FAILED(hr)) {
            Logger::Error("PinRenderer: DWriteCreateFactory failed");
            return false;
        }
    }
    if (!wic_factory_) {
        const HRESULT hr = CoCreateInstance(
            CLSID_WICImagingFactory,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(wic_factory_.GetAddressOf()));
        if (FAILED(hr)) {
            Logger::Error("PinRenderer: CoCreateInstance(WIC) failed");
            return false;
        }
    }
    return true;
}

bool PinRenderer::CreateWicBitmapFromBgra(const BgraImage& img, Microsoft::WRL::ComPtr<IWICBitmap>& out_bmp) {
    out_bmp.Reset();
    if (img.empty() || !EnsureFactories()) return false;
    const HRESULT hr = wic_factory_->CreateBitmapFromMemory(
        static_cast<UINT>(img.width),
        static_cast<UINT>(img.height),
        GUID_WICPixelFormat32bppPBGRA,
        static_cast<UINT>(img.stride),
        static_cast<UINT>(static_cast<size_t>(img.stride) * static_cast<size_t>(img.height)),
        const_cast<BYTE*>(img.pixels.data()),
        out_bmp.GetAddressOf());
    return SUCCEEDED(hr);
}

bool PinRenderer::ReadWicBitmapToBgra(IWICBitmap* bmp, BgraImage& out_img) {
    out_img.ClearAll();
    if (bmp == nullptr) return false;
    UINT w = 0, h = 0;
    if (FAILED(bmp->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    out_img.Allocate(static_cast<int32_t>(w), static_cast<int32_t>(h));
    WICRect rc{0, 0, static_cast<INT>(w), static_cast<INT>(h)};
    const HRESULT hr = bmp->CopyPixels(
        &rc,
        static_cast<UINT>(out_img.stride),
        static_cast<UINT>(out_img.pixels.size()),
        out_img.pixels.data());
    return SUCCEEDED(hr);
}

bool PinRenderer::ScaleImageWic(const BgraImage& src, int32_t dst_w, int32_t dst_h, BgraImage& out_dst) {
    out_dst.ClearAll();
    if (src.empty() || dst_w <= 0 || dst_h <= 0) return false;
    if (src.width == dst_w && src.height == dst_h) {
        out_dst = src.Clone();
        return true;
    }
    if (!EnsureFactories()) return false;

    Microsoft::WRL::ComPtr<IWICBitmap> src_bmp;
    if (!CreateWicBitmapFromBgra(src, src_bmp)) return false;

    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic_factory_->CreateBitmapScaler(scaler.GetAddressOf()))) return false;

    // Fant yields crisp anti-aliased downscaling; HighQualityCubic is great for moderate scaling.
    const bool large_downscale = (dst_w * 2 < src.width || dst_h * 2 < src.height);
    const WICBitmapInterpolationMode mode = large_downscale
        ? WICBitmapInterpolationModeFant
        : WICBitmapInterpolationModeHighQualityCubic;

    HRESULT hr = scaler->Initialize(src_bmp.Get(), static_cast<UINT>(dst_w), static_cast<UINT>(dst_h), mode);
    if (FAILED(hr)) {
        hr = scaler->Initialize(src_bmp.Get(), static_cast<UINT>(dst_w), static_cast<UINT>(dst_h), WICBitmapInterpolationModeLinear);
        if (FAILED(hr)) return false;
    }

    Microsoft::WRL::ComPtr<IWICBitmap> dst_bmp;
    if (FAILED(wic_factory_->CreateBitmapFromSource(scaler.Get(), WICBitmapCacheOnLoad, dst_bmp.GetAddressOf()))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    if (SUCCEEDED(wic_factory_->CreateFormatConverter(converter.GetAddressOf())) &&
        SUCCEEDED(converter->Initialize(
            dst_bmp.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        out_dst.Allocate(dst_w, dst_h);
        WICRect rc{0, 0, dst_w, dst_h};
        hr = converter->CopyPixels(
            &rc,
            static_cast<UINT>(out_dst.stride),
            static_cast<UINT>(out_dst.pixels.size()),
            out_dst.pixels.data());
        return SUCCEEDED(hr);
    }

    return ReadWicBitmapToBgra(dst_bmp.Get(), out_dst);
}

bool PinRenderer::ExtractFileCardInfo(const std::vector<std::wstring>& files, FileCardInfo& out_info) {
    out_info = FileCardInfo{};
    if (files.empty()) {
        out_info.display_name = L"(空文件)";
        return false;
    }

    const std::wstring& primary = files[0];
    const DWORD attrs = GetFileAttributesW(primary.c_str());
    const bool exists = (attrs != INVALID_FILE_ATTRIBUTES);
    out_info.is_directory = exists && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);

    out_info.display_name = ExtractFileName(primary);
    if (out_info.display_name.empty()) {
        out_info.display_name = primary;
    }
    if (files.size() > 1) {
        out_info.display_name += L" 等 " + std::to_wstring(files.size()) + L" 项";
    }

    const std::wstring parent = ExtractParentDir(primary);
    out_info.directory_line = TruncateMiddlePath(parent.empty() ? primary : parent, 44);

    if (files.size() > 1) {
        out_info.meta_line = L"共 " + std::to_wstring(files.size()) + L" 个文件/文件夹 · 右键可打开或复制";
    } else if (out_info.is_directory) {
        out_info.meta_line = L"文件夹 · 右键可在资源管理器中显示";
    } else if (exists) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(primary.c_str(), GetFileExInfoStandard, &fad)) {
            ULARGE_INTEGER sz{};
            sz.LowPart = fad.nFileSizeLow;
            sz.HighPart = fad.nFileSizeHigh;
            out_info.meta_line = L"文件 · " + FormatFileSize(sz.QuadPart);
        } else {
            out_info.meta_line = L"文件";
        }
    } else {
        out_info.meta_line = L"路径不可访问（可能已移动或删除）";
    }

    SHFILEINFOW sfi{};
    DWORD flags = SHGFI_ICON | SHGFI_LARGEICON;
    DWORD_PTR res = SHGetFileInfoW(primary.c_str(), 0, &sfi, sizeof(sfi), flags);
    if (res == 0 || sfi.hIcon == nullptr) {
        flags = SHGFI_ICON | SHGFI_LARGEICON | SHGFI_USEFILEATTRIBUTES;
        const DWORD fallback_attr = out_info.is_directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        res = SHGetFileInfoW(primary.c_str(), fallback_attr, &sfi, sizeof(sfi), flags);
    }

    if (res != 0 && sfi.hIcon != nullptr && EnsureFactories()) {
        IconGuard icon(sfi.hIcon);
        Microsoft::WRL::ComPtr<IWICBitmap> wic_icon;
        if (SUCCEEDED(wic_factory_->CreateBitmapFromHICON(icon.get(), wic_icon.GetAddressOf()))) {
            Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
            if (SUCCEEDED(wic_factory_->CreateFormatConverter(converter.GetAddressOf())) &&
                SUCCEEDED(converter->Initialize(
                    wic_icon.Get(),
                    GUID_WICPixelFormat32bppPBGRA,
                    WICBitmapDitherTypeNone,
                    nullptr,
                    0.0,
                    WICBitmapPaletteTypeCustom))) {
                UINT w = 0, h = 0;
                if (SUCCEEDED(converter->GetSize(&w, &h)) && w > 0 && h > 0) {
                    out_info.icon.Allocate(static_cast<int32_t>(w), static_cast<int32_t>(h));
                    WICRect rc{0, 0, static_cast<INT>(w), static_cast<INT>(h)};
                    converter->CopyPixels(
                        &rc,
                        static_cast<UINT>(out_info.icon.stride),
                        static_cast<UINT>(out_info.icon.pixels.size()),
                        out_info.icon.pixels.data());
                }
            }
        }
    }
    return true;
}

bool PinRenderer::DrawHudPill(
    ID2D1RenderTarget* rt,
    float target_w,
    float target_h,
    float dpi_scale,
    const std::wstring& text) {
    if (rt == nullptr || text.empty() || !dwrite_factory_) return false;

    const float font_sz = 12.5f * dpi_scale;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(dwrite_factory_->CreateTextFormat(
            L"Microsoft YaHei UI",
            nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            font_sz,
            L"zh-CN",
            fmt.GetAddressOf()))) {
        return false;
    }
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_factory_->CreateTextLayout(
            text.c_str(),
            static_cast<UINT32>(text.size()),
            fmt.Get(),
            std::max(100.0f, target_w - 16.0f),
            40.0f * dpi_scale,
            layout.GetAddressOf()))) {
        return false;
    }

    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return false;

    const float pad_x = 12.0f * dpi_scale;
    const float pad_y = 5.0f * dpi_scale;
    const float pill_w = std::min(target_w - 8.0f * dpi_scale, metrics.widthIncludingTrailingWhitespace + pad_x * 2.0f);
    const float pill_h = metrics.height + pad_y * 2.0f;
    if (pill_w <= 4.0f || pill_h <= 4.0f || pill_h > target_h) return false;

    const float px = (target_w - pill_w) * 0.5f;
    const float py = std::max(6.0f * dpi_scale, target_h - pill_h - 10.0f * dpi_scale);
    const D2D1_ROUNDED_RECT rr{D2D1::RectF(px, py, px + pill_w, py + pill_h), pill_h * 0.5f, pill_h * 0.5f};

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> bg_brush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> border_brush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> text_brush;
    if (FAILED(rt->CreateSolidColorBrush(ToD2DColor(20, 22, 28, 220), bg_brush.GetAddressOf())) ||
        FAILED(rt->CreateSolidColorBrush(ToD2DColor(255, 255, 255, 42), border_brush.GetAddressOf())) ||
        FAILED(rt->CreateSolidColorBrush(ToD2DColor(248, 249, 252, 255), text_brush.GetAddressOf()))) {
        return false;
    }

    rt->FillRoundedRectangle(rr, bg_brush.Get());
    rt->DrawRoundedRectangle(rr, border_brush.Get(), std::max(1.0f, dpi_scale));
    rt->DrawText(
        text.c_str(),
        static_cast<UINT32>(text.size()),
        fmt.Get(),
        D2D1::RectF(px, py, px + pill_w, py + pill_h),
        text_brush.Get());
    return true;
}

bool PinRenderer::DrawRoundedBorder(
    ID2D1RenderTarget* rt,
    float x,
    float y,
    float w,
    float h,
    float radius,
    float dpi_scale,
    bool dark_theme,
    bool hovered,
    bool annotating) {
    if (rt == nullptr) return false;
    const float stroke = annotating ? std::max(2.0f, 2.0f * dpi_scale) : std::max(1.0f, dpi_scale);
    D2D1_COLOR_F color;
    if (annotating) {
        color = ToD2DColor(59, 130, 246, 235); // Accent blue in annotation mode
    } else if (hovered) {
        color = ToD2DColor(96, 165, 250, 170);
    } else {
        color = dark_theme ? ToD2DColor(255, 255, 255, 36) : ToD2DColor(0, 0, 0, 30);
    }

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(rt->CreateSolidColorBrush(color, brush.GetAddressOf()))) return false;

    const float half = stroke * 0.5f;
    const D2D1_ROUNDED_RECT rr{
        D2D1::RectF(x + half, y + half, x + w - half, y + h - half),
        std::max(0.0f, radius - half),
        std::max(0.0f, radius - half)
    };
    rt->DrawRoundedRectangle(rr, brush.Get(), stroke);
    return true;
}

void PinRenderer::BuildRoundedRectFrame(
    const BgraImage& content,
    const PinRenderOptions& opts,
    float effective_radius,
    bool content_has_alpha_shape,
    PinRenderOutput& out_frame,
    bool include_shadow,
    bool include_hud) {
    out_frame = PinRenderOutput{};
    if (content.empty() || !EnsureFactories()) return;

    const float scale = std::max(0.5f, opts.dpi_scale);
    const int32_t blur_radius = include_shadow ? std::max(6, static_cast<int32_t>(std::round(14.0f * scale))) : 0;
    const int32_t offset_y = include_shadow ? std::max(2, static_cast<int32_t>(std::round(4.0f * scale))) : 0;
    const int32_t pad = include_shadow ? (blur_radius + offset_y + 2) : 0;

    const int32_t total_w = content.width + pad * 2;
    const int32_t total_h = content.height + pad * 2;

    out_frame.canvas.Allocate(total_w, total_h);
    out_frame.content_x = pad;
    out_frame.content_y = pad;
    out_frame.content_w = content.width;
    out_frame.content_h = content.height;
    out_frame.shadow_pad = pad;

    // 1. Soft Gaussian drop shadow rendered directly into canvas (premultiplied black alpha).
    if (include_shadow && pad > 0) {
        std::vector<uint8_t> mask(static_cast<size_t>(total_w) * static_cast<size_t>(total_h), 0);
        if (content_has_alpha_shape) {
            for (int32_t y = 0; y < content.height; ++y) {
                const uint8_t* src_row = content.ConstRowPtr(y);
                const int32_t my = y + pad + offset_y;
                if (my < 0 || my >= total_h) continue;
                uint8_t* mrow = mask.data() + static_cast<size_t>(my) * static_cast<size_t>(total_w);
                for (int32_t x = 0; x < content.width; ++x) {
                    const int32_t mx = x + pad;
                    if (mx >= 0 && mx < total_w) {
                        mrow[mx] = src_row[x * 4 + 3];
                    }
                }
            }
        } else {
            FillRoundedRectAlphaMask(
                mask,
                total_w,
                total_h,
                static_cast<float>(pad),
                static_cast<float>(pad + offset_y),
                static_cast<float>(content.width),
                static_cast<float>(content.height),
                effective_radius);
        }

        GaussianBlurMask(mask, total_w, total_h, blur_radius);

        // Subtle outer shadow opacity (PixPin style ~38% peak opacity).
        constexpr uint32_t kShadowStrength = 104u;
        for (int32_t y = 0; y < total_h; ++y) {
            const uint8_t* mrow = mask.data() + static_cast<size_t>(y) * static_cast<size_t>(total_w);
            uint8_t* drow = out_frame.canvas.RowPtr(y);
            for (int32_t x = 0; x < total_w; ++x) {
                const uint8_t a = static_cast<uint8_t>((static_cast<uint32_t>(mrow[x]) * kShadowStrength) / 255u);
                drow[x * 4 + 3] = a; // B, G, R remain 0 for pure black premultiplied shadow
            }
        }
    }

    // 2. Render content with crisp D2D rounded-rect PushLayer clip + optional border + annotations + HUD.
    BgraImage rendered_content;
    rendered_content.Allocate(content.width, content.height);

    Microsoft::WRL::ComPtr<IWICBitmap> target_wic;
    if (SUCCEEDED(wic_factory_->CreateBitmap(
            static_cast<UINT>(rendered_content.width),
            static_cast<UINT>(rendered_content.height),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad,
            target_wic.GetAddressOf()))) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f,
            96.0f);

        Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
        if (SUCCEEDED(d2d_factory_->CreateWicBitmapRenderTarget(target_wic.Get(), props, rt.GetAddressOf()))) {
            rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));

            const float fw = static_cast<float>(content.width);
            const float fh = static_cast<float>(content.height);
            const float clamped_r = std::clamp(effective_radius, 0.0f, std::min(fw, fh) * 0.5f);

            Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clip_geo;
            Microsoft::WRL::ComPtr<ID2D1Layer> clip_layer;
            bool pushed_layer = false;
            if (clamped_r > 0.25f) {
                const D2D1_ROUNDED_RECT rr{D2D1::RectF(0.0f, 0.0f, fw, fh), clamped_r, clamped_r};
                if (SUCCEEDED(d2d_factory_->CreateRoundedRectangleGeometry(rr, clip_geo.GetAddressOf())) &&
                    SUCCEEDED(rt->CreateLayer(clip_layer.GetAddressOf()))) {
                    rt->PushLayer(
                        D2D1::LayerParameters(
                            D2D1::RectF(0.0f, 0.0f, fw, fh),
                            clip_geo.Get(),
                            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                        clip_layer.Get());
                    pushed_layer = true;
                }
            }

            Microsoft::WRL::ComPtr<IWICBitmap> src_wic;
            Microsoft::WRL::ComPtr<ID2D1Bitmap> d2d_bmp;
            if (CreateWicBitmapFromBgra(content, src_wic) &&
                SUCCEEDED(rt->CreateBitmapFromWicBitmap(src_wic.Get(), nullptr, d2d_bmp.GetAddressOf()))) {
                rt->DrawBitmap(
                    d2d_bmp.Get(),
                    D2D1::RectF(0.0f, 0.0f, fw, fh),
                    1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }

            // Live annotations via the frozen D2DAnnotationRenderer contract.
            if (opts.annotation_doc != nullptr && opts.annotation_doc->Count() > 0) {
                annotation_renderer_.RenderToTarget(
                    rt.Get(),
                    *opts.annotation_doc,
                    0.0f,
                    0.0f,
                    std::max(0.05f, opts.zoom),
                    opts.annotation_base);
            }

            if (pushed_layer) {
                rt->PopLayer();
            }

            if (!content_has_alpha_shape || opts.hovered || opts.annotating) {
                DrawRoundedBorder(
                    rt.Get(),
                    0.0f,
                    0.0f,
                    fw,
                    fh,
                    clamped_r,
                    scale,
                    opts.dark_theme,
                    opts.hovered,
                    opts.annotating);
            }

            if (include_hud && !opts.hud_text.empty()) {
                DrawHudPill(rt.Get(), fw, fh, scale, opts.hud_text);
            }

            if (FAILED(rt->EndDraw()) || !ReadWicBitmapToBgra(target_wic.Get(), rendered_content)) {
                rendered_content = content.Clone();
            }
        } else {
            rendered_content = content.Clone();
        }
    } else {
        rendered_content = content.Clone();
    }

    CompositePremulSrcOver(out_frame.canvas, rendered_content, pad, pad);
}

bool PinRenderer::RenderImagePin(
    const BgraImage& source_image,
    const PinRenderOptions& opts,
    PinRenderOutput& out_frame) {
    out_frame = PinRenderOutput{};
    if (source_image.empty()) return false;

    const BgraImage transformed = TransformImage(source_image, opts.transform);
    if (transformed.empty()) return false;

    const float zoom = std::clamp(opts.zoom, 0.05f, 5.0f);
    const int32_t dst_w = std::max(16, static_cast<int32_t>(std::round(static_cast<float>(transformed.width) * zoom)));
    const int32_t dst_h = std::max(16, static_cast<int32_t>(std::round(static_cast<float>(transformed.height) * zoom)));

    BgraImage scaled;
    if (!ScaleImageWic(transformed, dst_w, dst_h, scaled)) {
        scaled = transformed;
    }

    const float effective_r = opts.rounded_corners
        ? (opts.corner_radius_logical * std::max(0.5f, opts.dpi_scale))
        : 0.0f;

    const bool has_alpha = transformed.HasTransparency() && !opts.rounded_corners;
    BuildRoundedRectFrame(scaled, opts, effective_r, has_alpha, out_frame, opts.shadow_enabled, true);
    return !out_frame.canvas.empty();
}

bool PinRenderer::RenderTextToContentBitmap(
    const std::wstring& text,
    float dpi_scale,
    bool dark_theme,
    float corner_radius,
    BgraImage& out_content) {
    out_content.ClearAll();
    if (!EnsureFactories()) return false;

    const float scale = std::max(0.5f, dpi_scale);
    const std::wstring display_text = text.empty() ? L"(空文本)" : text;
    const float font_size = 14.5f * scale;
    const float pad_x = 18.0f * scale;
    const float pad_y = 14.0f * scale;
    const float min_w = 160.0f * scale;
    const float max_w = 480.0f * scale;
    const float min_h = 56.0f * scale;
    const float max_h = 640.0f * scale;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(dwrite_factory_->CreateTextFormat(
            L"Microsoft YaHei UI",
            nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            font_size,
            L"zh-CN",
            fmt.GetAddressOf()))) {
        return false;
    }
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    fmt->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_DEFAULT, font_size * 1.45f, font_size * 1.15f);

    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_factory_->CreateTextLayout(
            display_text.c_str(),
            static_cast<UINT32>(display_text.size()),
            fmt.Get(),
            max_w - pad_x * 2.0f,
            max_h - pad_y * 2.0f,
            layout.GetAddressOf()))) {
        return false;
    }

    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return false;

    const int32_t card_w = static_cast<int32_t>(std::ceil(
        std::clamp(metrics.widthIncludingTrailingWhitespace + pad_x * 2.0f + 4.0f, min_w, max_w)));
    const int32_t card_h = static_cast<int32_t>(std::ceil(
        std::clamp(metrics.height + pad_y * 2.0f + 4.0f, min_h, max_h)));

    out_content.Allocate(card_w, card_h);
    Microsoft::WRL::ComPtr<IWICBitmap> wic_bmp;
    if (FAILED(wic_factory_->CreateBitmap(
            static_cast<UINT>(card_w),
            static_cast<UINT>(card_h),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad,
            wic_bmp.GetAddressOf()))) {
        return false;
    }

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(d2d_factory_->CreateWicBitmapRenderTarget(wic_bmp.Get(), props, rt.GetAddressOf()))) {
        return false;
    }

    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const float fw = static_cast<float>(card_w);
    const float fh = static_cast<float>(card_h);
    const float r = std::clamp(corner_radius, 0.0f, std::min(fw, fh) * 0.5f);

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> bg_brush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> text_brush;
    const D2D1_COLOR_F bg = dark_theme ? ToD2DColor(30, 31, 38, 246) : ToD2DColor(255, 255, 255, 250);
    const D2D1_COLOR_F fg = dark_theme ? ToD2DColor(242, 244, 248, 255) : ToD2DColor(29, 29, 31, 255);
    if (SUCCEEDED(rt->CreateSolidColorBrush(bg, bg_brush.GetAddressOf())) &&
        SUCCEEDED(rt->CreateSolidColorBrush(fg, text_brush.GetAddressOf()))) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, fw, fh), r, r), bg_brush.Get());
        rt->DrawTextLayout(D2D1::Point2F(pad_x, pad_y), layout.Get(), text_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    if (FAILED(rt->EndDraw())) {
        return false;
    }
    return ReadWicBitmapToBgra(wic_bmp.Get(), out_content);
}

bool PinRenderer::RenderTextCard(
    const std::wstring& text,
    const PinRenderOptions& opts,
    PinRenderOutput& out_frame,
    bool include_shadow_and_hud) {
    out_frame = PinRenderOutput{};
    const float scale = std::max(0.5f, opts.dpi_scale);
    const float effective_r = opts.rounded_corners ? (opts.corner_radius_logical * scale) : 0.0f;

    BgraImage base_card;
    if (!RenderTextToContentBitmap(text, scale, opts.dark_theme, effective_r, base_card)) {
        return false;
    }

    const BgraImage transformed = TransformImage(base_card, opts.transform);
    const float zoom = std::clamp(opts.zoom, 0.05f, 5.0f);
    const int32_t dst_w = std::max(16, static_cast<int32_t>(std::round(static_cast<float>(transformed.width) * zoom)));
    const int32_t dst_h = std::max(16, static_cast<int32_t>(std::round(static_cast<float>(transformed.height) * zoom)));

    BgraImage scaled;
    if (!ScaleImageWic(transformed, dst_w, dst_h, scaled)) {
        scaled = transformed;
    }

    BuildRoundedRectFrame(
        scaled,
        opts,
        effective_r * zoom,
        false,
        out_frame,
        include_shadow_and_hud && opts.shadow_enabled,
        include_shadow_and_hud);
    return !out_frame.canvas.empty();
}

bool PinRenderer::RenderFileToContentBitmap(
    const FileCardInfo& info,
    float dpi_scale,
    bool dark_theme,
    float corner_radius,
    BgraImage& out_content) {
    out_content.ClearAll();
    if (!EnsureFactories()) return false;

    const float scale = std::max(0.5f, dpi_scale);
    const int32_t card_w = static_cast<int32_t>(std::round(360.0f * scale));
    const int32_t card_h = static_cast<int32_t>(std::round(86.0f * scale));

    out_content.Allocate(card_w, card_h);
    Microsoft::WRL::ComPtr<IWICBitmap> wic_bmp;
    if (FAILED(wic_factory_->CreateBitmap(
            static_cast<UINT>(card_w),
            static_cast<UINT>(card_h),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad,
            wic_bmp.GetAddressOf()))) {
        return false;
    }

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(d2d_factory_->CreateWicBitmapRenderTarget(wic_bmp.Get(), props, rt.GetAddressOf()))) {
        return false;
    }

    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const float fw = static_cast<float>(card_w);
    const float fh = static_cast<float>(card_h);
    const float r = std::clamp(corner_radius, 0.0f, std::min(fw, fh) * 0.5f);

    const D2D1_COLOR_F bg = dark_theme ? ToD2DColor(30, 31, 38, 246) : ToD2DColor(255, 255, 255, 250);
    const D2D1_COLOR_F icon_bg = dark_theme ? ToD2DColor(255, 255, 255, 18) : ToD2DColor(0, 0, 0, 12);
    const D2D1_COLOR_F fg_main = dark_theme ? ToD2DColor(246, 247, 250, 255) : ToD2DColor(24, 24, 28, 255);
    const D2D1_COLOR_F fg_sub = dark_theme ? ToD2DColor(172, 178, 192, 255) : ToD2DColor(96, 102, 114, 255);
    const D2D1_COLOR_F fg_meta = dark_theme ? ToD2DColor(126, 134, 150, 255) : ToD2DColor(134, 140, 152, 255);

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    if (SUCCEEDED(rt->CreateSolidColorBrush(bg, brush.GetAddressOf()))) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, fw, fh), r, r), brush.Get());

        const float pad = 16.0f * scale;
        const float box_sz = 50.0f * scale;
        const float box_y = (fh - box_sz) * 0.5f;
        brush->SetColor(icon_bg);
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(pad, box_y, pad + box_sz, box_y + box_sz), 10.0f * scale, 10.0f * scale),
            brush.Get());

        if (!info.icon.empty()) {
            Microsoft::WRL::ComPtr<IWICBitmap> icon_wic;
            Microsoft::WRL::ComPtr<ID2D1Bitmap> icon_bmp;
            if (CreateWicBitmapFromBgra(info.icon, icon_wic) &&
                SUCCEEDED(rt->CreateBitmapFromWicBitmap(icon_wic.Get(), nullptr, icon_bmp.GetAddressOf()))) {
                const float icon_sz = 34.0f * scale;
                const float ix = pad + (box_sz - icon_sz) * 0.5f;
                const float iy = box_y + (box_sz - icon_sz) * 0.5f;
                rt->DrawBitmap(
                    icon_bmp.Get(),
                    D2D1::RectF(ix, iy, ix + icon_sz, iy + icon_sz),
                    1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
        }

        const float tx = pad + box_sz + 14.0f * scale;
        const float tw = fw - tx - 16.0f * scale;

        Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_title;
        Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt_sub;
        if (SUCCEEDED(dwrite_factory_->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                14.0f * scale, L"zh-CN", fmt_title.GetAddressOf())) &&
            SUCCEEDED(dwrite_factory_->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                11.5f * scale, L"zh-CN", fmt_sub.GetAddressOf()))) {
            fmt_title->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            fmt_sub->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis_title;
            Microsoft::WRL::ComPtr<IDWriteInlineObject> ellipsis_sub;
            if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(fmt_title.Get(), ellipsis_title.GetAddressOf()))) {
                fmt_title->SetTrimming(&trim, ellipsis_title.Get());
            }
            if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(fmt_sub.Get(), ellipsis_sub.GetAddressOf()))) {
                fmt_sub->SetTrimming(&trim, ellipsis_sub.Get());
            }

            brush->SetColor(fg_main);
            rt->DrawText(
                info.display_name.c_str(),
                static_cast<UINT32>(info.display_name.size()),
                fmt_title.Get(),
                D2D1::RectF(tx, 15.0f * scale, tx + tw, 37.0f * scale),
                brush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);

            brush->SetColor(fg_sub);
            rt->DrawText(
                info.directory_line.c_str(),
                static_cast<UINT32>(info.directory_line.size()),
                fmt_sub.Get(),
                D2D1::RectF(tx, 39.0f * scale, tx + tw, 57.0f * scale),
                brush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);

            brush->SetColor(fg_meta);
            rt->DrawText(
                info.meta_line.c_str(),
                static_cast<UINT32>(info.meta_line.size()),
                fmt_sub.Get(),
                D2D1::RectF(tx, 58.0f * scale, tx + tw, 76.0f * scale),
                brush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }

    if (FAILED(rt->EndDraw())) {
        return false;
    }
    return ReadWicBitmapToBgra(wic_bmp.Get(), out_content);
}

bool PinRenderer::RenderFileCard(
    const FileCardInfo& file_info,
    const PinRenderOptions& opts,
    PinRenderOutput& out_frame,
    bool include_shadow_and_hud) {
    out_frame = PinRenderOutput{};
    const float scale = std::max(0.5f, opts.dpi_scale);
    const float effective_r = opts.rounded_corners ? (opts.corner_radius_logical * scale) : 0.0f;

    BgraImage base_card;
    if (!RenderFileToContentBitmap(file_info, scale, opts.dark_theme, effective_r, base_card)) {
        return false;
    }

    const BgraImage transformed = TransformImage(base_card, opts.transform);
    const float zoom = std::clamp(opts.zoom, 0.05f, 5.0f);
    const int32_t dst_w = std::max(16, static_cast<int32_t>(std::round(static_cast<float>(transformed.width) * zoom)));
    const int32_t dst_h = std::max(16, static_cast<int32_t>(std::round(static_cast<float>(transformed.height) * zoom)));

    BgraImage scaled;
    if (!ScaleImageWic(transformed, dst_w, dst_h, scaled)) {
        scaled = transformed;
    }

    BuildRoundedRectFrame(
        scaled,
        opts,
        effective_r * zoom,
        false,
        out_frame,
        include_shadow_and_hud && opts.shadow_enabled,
        include_shadow_and_hud);
    return !out_frame.canvas.empty();
}

bool PinRenderer::RenderAnnotationToolbar(
    int32_t width,
    int32_t height,
    float dpi_scale,
    AnnotationTool active_tool,
    ColorRgba active_color,
    float stroke_width,
    bool can_undo,
    bool can_redo,
    int32_t hover_index,
    BgraImage& out_canvas) {
    out_canvas.ClearAll();
    if (width <= 0 || height <= 0 || !EnsureFactories()) return false;

    const float s = std::max(0.5f, dpi_scale);
    out_canvas.Allocate(width, height);

    Microsoft::WRL::ComPtr<IWICBitmap> wic_bmp;
    if (FAILED(wic_factory_->CreateBitmap(
            static_cast<UINT>(width),
            static_cast<UINT>(height),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapCacheOnLoad,
            wic_bmp.GetAddressOf()))) {
        return false;
    }

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(d2d_factory_->CreateWicBitmapRenderTarget(wic_bmp.Get(), props, rt.GetAddressOf()))) {
        return false;
    }

    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));

    const float fw = static_cast<float>(width);
    const float fh = static_cast<float>(height);
    const float r = 8.0f * s;

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(rt->CreateSolidColorBrush(ToD2DColor(30, 32, 40, 246), brush.GetAddressOf()))) {
        rt->EndDraw();
        return false;
    }

    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, fw - 0.5f, fh - 0.5f), r, r), brush.Get());
    brush->SetColor(ToD2DColor(255, 255, 255, 42));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, fw - 0.5f, fh - 0.5f), r, r), brush.Get(), 1.0f);

    Microsoft::WRL::ComPtr<IDWriteTextFormat> fmt;
    dwrite_factory_->CreateTextFormat(
        L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        12.5f * s, L"zh-CN", fmt.GetAddressOf());
    if (fmt) {
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    struct ToolBtn {
        const wchar_t* label;
        AnnotationTool tool;
    };
    static constexpr ToolBtn kTools[10] = {
        {L"□", AnnotationTool::Rect},
        {L"○", AnnotationTool::Ellipse},
        {L"↗", AnnotationTool::Arrow},
        {L"╱", AnnotationTool::Line},
        {L"✎", AnnotationTool::Pen},
        {L"▬", AnnotationTool::Highlighter},
        {L"①", AnnotationTool::Number},
        {L"▦", AnnotationTool::Mosaic},
        {L"≈", AnnotationTool::Blur},
        {L"⌫", AnnotationTool::Eraser},
    };
    static constexpr ColorRgba kColors[5] = {
        {239, 68, 68, 255},
        {245, 158, 11, 255},
        {16, 185, 129, 255},
        {59, 130, 246, 255},
        {255, 255, 255, 255},
    };

    const float btn_w = 28.0f * s;
    const float btn_h = 28.0f * s;
    const float gap = 2.0f * s;
    const float y = (fh - btn_h) * 0.5f;
    float x = 6.0f * s;
    int32_t idx = 0;

    auto draw_bg = [&](float bx, float bw, bool active, bool hovered) {
        if (active) {
            brush->SetColor(ToD2DColor(59, 130, 246, 220));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, y, bx + bw, y + btn_h), 5.0f * s, 5.0f * s), brush.Get());
        } else if (hovered) {
            brush->SetColor(ToD2DColor(255, 255, 255, 32));
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, y, bx + bw, y + btn_h), 5.0f * s, 5.0f * s), brush.Get());
        }
    };

    for (const auto& t : kTools) {
        const bool active = (active_tool == t.tool);
        const bool hovered = (hover_index == idx);
        draw_bg(x, btn_w, active, hovered);
        if (fmt) {
            brush->SetColor(active ? ToD2DColor(255, 255, 255, 255) : ToD2DColor(228, 232, 240, 255));
            rt->DrawText(t.label, static_cast<UINT32>(std::wcslen(t.label)), fmt.Get(),
                         D2D1::RectF(x, y, x + btn_w, y + btn_h), brush.Get());
        }
        x += btn_w + gap;
        ++idx;
    }

    // Divider
    brush->SetColor(ToD2DColor(255, 255, 255, 42));
    rt->DrawLine(D2D1::Point2F(x + 2.0f * s, y + 5.0f * s), D2D1::Point2F(x + 2.0f * s, y + btn_h - 5.0f * s), brush.Get(), 1.0f);
    x += 7.0f * s;

    // 5 color swatches (indices 10..14)
    const float c_sz = 20.0f * s;
    for (const auto& c : kColors) {
        const bool active = (active_color == c);
        const bool hovered = (hover_index == idx);
        const float cx = x + c_sz * 0.5f;
        const float cy = y + btn_h * 0.5f;
        if (active || hovered) {
            brush->SetColor(active ? ToD2DColor(255, 255, 255, 255) : ToD2DColor(255, 255, 255, 110));
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.5f * s, 8.5f * s), brush.Get(), active ? 1.8f * s : 1.0f * s);
        }
        brush->SetColor(ToD2DColor(c.r, c.g, c.b, 255));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.0f * s, 6.0f * s), brush.Get());
        x += c_sz + gap;
        ++idx;
    }

    // Stroke width toggle (index 15)
    draw_bg(x, 24.0f * s, false, hover_index == idx);
    const float dot_r = stroke_width <= 2.5f ? 2.5f * s : (stroke_width <= 5.0f ? 4.0f * s : 5.8f * s);
    brush->SetColor(ToD2DColor(235, 238, 245, 255));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 12.0f * s, y + btn_h * 0.5f), dot_r, dot_r), brush.Get());
    x += 24.0f * s + gap;
    ++idx;

    // Divider
    brush->SetColor(ToD2DColor(255, 255, 255, 42));
    rt->DrawLine(D2D1::Point2F(x + 2.0f * s, y + 5.0f * s), D2D1::Point2F(x + 2.0f * s, y + btn_h - 5.0f * s), brush.Get(), 1.0f);
    x += 7.0f * s;

    // Undo (16), Redo (17), Cancel (18), Apply (19)
    struct ActionBtn {
        const wchar_t* label;
        bool enabled;
        bool accent;
    };
    const ActionBtn actions[4] = {
        {L"↩", can_undo, false},
        {L"↪", can_redo, false},
        {L"✕", true, false},
        {L"✓", true, true},
    };
    for (const auto& a : actions) {
        draw_bg(x, btn_w, a.accent, hover_index == idx);
        if (fmt) {
            if (a.accent) {
                brush->SetColor(ToD2DColor(255, 255, 255, 255));
            } else if (a.enabled) {
                brush->SetColor(ToD2DColor(228, 232, 240, 255));
            } else {
                brush->SetColor(ToD2DColor(120, 126, 138, 160));
            }
            rt->DrawText(a.label, static_cast<UINT32>(std::wcslen(a.label)), fmt.Get(),
                         D2D1::RectF(x, y, x + btn_w, y + btn_h), brush.Get());
        }
        x += btn_w + gap;
        ++idx;
    }

    if (FAILED(rt->EndDraw())) {
        return false;
    }
    return ReadWicBitmapToBgra(wic_bmp.Get(), out_canvas);
}

} // namespace snappin::pin_detail
