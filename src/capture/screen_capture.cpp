#include "snappin/capture_api.h"
#include "snappin/common.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace snappin {

namespace {

bool BitBltToBgra(
    HDC screen_dc,
    int32_t src_x,
    int32_t src_y,
    int32_t dst_x,
    int32_t dst_y,
    int32_t copy_w,
    int32_t copy_h,
    int32_t full_w,
    int32_t full_h,
    int32_t cursor_origin_x,
    int32_t cursor_origin_y,
    bool include_cursor,
    BgraImage& out_img,
    std::wstring* err) {
    out_img.ClearAll();
    if (full_w <= 0 || full_h <= 0) {
        if (err) *err = L"捕获区域尺寸无效";
        return false;
    }

    DcGuard mem_dc(CreateCompatibleDC(screen_dc));
    if (!mem_dc) {
        if (err) *err = L"CreateCompatibleDC 失败";
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = full_w;
    bmi.bmiHeader.biHeight = -full_h; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dib_bits = nullptr;
    BitmapGuard bitmap(CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0));
    if (!bitmap || !dib_bits) {
        if (err) *err = L"CreateDIBSection 失败";
        return false;
    }

    struct SelectGuard {
        HDC dc;
        HGDIOBJ old;
        SelectGuard(HDC d, HGDIOBJ obj) noexcept : dc(d), old(SelectObject(d, obj)) {}
        ~SelectGuard() noexcept {
            if (dc && old) {
                SelectObject(dc, old);
            }
        }
        SelectGuard(const SelectGuard&) = delete;
        SelectGuard& operator=(const SelectGuard&) = delete;
    } select_guard(mem_dc.get(), bitmap.get());

    const size_t total_bytes = static_cast<size_t>(full_w) * static_cast<size_t>(full_h) * 4;
    if (copy_w < full_w || copy_h < full_h) {
        std::memset(dib_bits, 0, total_bytes);
    }

    if (copy_w > 0 && copy_h > 0) {
        // CAPTUREBLT captures layered windows cleanly; fall back to SRCCOPY if blocked.
        BOOL blt_ok = BitBlt(
            mem_dc.get(),
            dst_x,
            dst_y,
            copy_w,
            copy_h,
            screen_dc,
            src_x,
            src_y,
            SRCCOPY | CAPTUREBLT);
        if (!blt_ok) {
            blt_ok = BitBlt(
                mem_dc.get(),
                dst_x,
                dst_y,
                copy_w,
                copy_h,
                screen_dc,
                src_x,
                src_y,
                SRCCOPY);
        }
        if (!blt_ok) {
            if (err) *err = L"BitBlt 屏幕捕获失败";
            return false;
        }
    }

    if (include_cursor) {
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) != 0 && ci.hCursor != nullptr) {
            ICONINFO ii{};
            if (GetIconInfo(ci.hCursor, &ii)) {
                BitmapGuard mask_guard(ii.hbmMask);
                BitmapGuard color_guard(ii.hbmColor);
                const int32_t draw_x = ci.ptScreenPos.x - static_cast<int32_t>(ii.xHotspot) - cursor_origin_x;
                const int32_t draw_y = ci.ptScreenPos.y - static_cast<int32_t>(ii.yHotspot) - cursor_origin_y;
                DrawIconEx(mem_dc.get(), draw_x, draw_y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
            }
        }
    }

    GdiFlush();

    out_img.Allocate(full_w, full_h);
    const auto* src_bytes = static_cast<const uint8_t*>(dib_bits);
    const size_t row_bytes = static_cast<size_t>(full_w) * 4;
    for (int32_t y = 0; y < full_h; ++y) {
        uint8_t* dst_row = out_img.RowPtr(y);
        std::memcpy(dst_row, src_bytes + static_cast<size_t>(y) * row_bytes, row_bytes);
        // GDI BitBlt leaves alpha channel undefined (often 0). Force opaque PBGRA alpha=255.
        for (int32_t x = 0; x < full_w; ++x) {
            dst_row[x * 4 + 3] = 255;
        }
    }

    return true;
}

} // namespace

bool ScreenCapture::CaptureVirtualScreen(
    BgraImage& out_img,
    RectI& out_bounds,
    bool include_cursor,
    std::wstring* err) {
    out_img.ClearAll();
    out_bounds = MonitorManager::GetVirtualScreenBounds();
    if (out_bounds.empty()) {
        if (err) *err = L"无法获取虚拟屏幕尺寸";
        return false;
    }

    WindowDcGuard screen_dc(nullptr, GetDC(nullptr));
    if (!screen_dc) {
        if (err) *err = L"GetDC(nullptr) 失败";
        return false;
    }

    const int32_t w = out_bounds.width();
    const int32_t h = out_bounds.height();
    if (!BitBltToBgra(
            screen_dc.get(),
            out_bounds.left,
            out_bounds.top,
            0,
            0,
            w,
            h,
            w,
            h,
            out_bounds.left,
            out_bounds.top,
            include_cursor,
            out_img,
            err)) {
        out_bounds = {};
        return false;
    }

    return true;
}

bool ScreenCapture::CaptureRegion(
    const RectI& region,
    BgraImage& out_img,
    bool include_cursor,
    std::wstring* err) {
    out_img.ClearAll();
    const RectI norm = region.normalized();
    if (norm.empty()) {
        if (err) *err = L"捕获区域为空";
        return false;
    }

    const RectI vbounds = MonitorManager::GetVirtualScreenBounds();
    const RectI clipped = norm.intersected(vbounds);
    if (clipped.empty()) {
        if (err) *err = L"捕获区域超出虚拟屏幕范围";
        return false;
    }

    WindowDcGuard screen_dc(nullptr, GetDC(nullptr));
    if (!screen_dc) {
        if (err) *err = L"GetDC(nullptr) 失败";
        return false;
    }

    return BitBltToBgra(
        screen_dc.get(),
        clipped.left,
        clipped.top,
        clipped.left - norm.left,
        clipped.top - norm.top,
        clipped.width(),
        clipped.height(),
        norm.width(),
        norm.height(),
        norm.left,
        norm.top,
        include_cursor,
        out_img,
        err);
}

} // namespace snappin
