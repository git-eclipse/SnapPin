#include "snappin/common.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cstring>

namespace snappin {

namespace {

class OpenClipboardGuard {
public:
    explicit OpenClipboardGuard(HWND owner) noexcept {
        open_ = OpenClipboard(owner) != FALSE;
    }
    ~OpenClipboardGuard() noexcept {
        if (open_) {
            CloseClipboard();
        }
    }
    bool is_open() const noexcept { return open_; }

private:
    bool open_ = false;
};

HGLOBAL AllocGlobalCopy(const void* data, size_t size) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!h) return nullptr;
    GlobalLockGuard lock(h);
    if (!lock) {
        GlobalFree(h);
        return nullptr;
    }
    std::memcpy(lock.get(), data, size);
    return h;
}

// Build bottom-up 32bpp BITMAPV5HEADER DIB with straight alpha for maximum app compatibility.
HGLOBAL BuildDibV5FromImage(const BgraImage& img) {
    const size_t pixel_bytes = static_cast<size_t>(img.width) * static_cast<size_t>(img.height) * 4u;
    const size_t total_bytes = sizeof(BITMAPV5HEADER) + pixel_bytes;

    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, total_bytes);
    if (!h) return nullptr;

    GlobalLockGuard lock(h);
    if (!lock) {
        GlobalFree(h);
        return nullptr;
    }

    auto* hdr = static_cast<BITMAPV5HEADER*>(lock.get());
    hdr->bV5Size = sizeof(BITMAPV5HEADER);
    hdr->bV5Width = img.width;
    hdr->bV5Height = img.height; // positive = bottom-up
    hdr->bV5Planes = 1;
    hdr->bV5BitCount = 32;
    hdr->bV5Compression = BI_BITFIELDS;
    hdr->bV5SizeImage = static_cast<DWORD>(pixel_bytes);
    hdr->bV5RedMask = 0x00FF0000u;
    hdr->bV5GreenMask = 0x0000FF00u;
    hdr->bV5BlueMask = 0x000000FFu;
    hdr->bV5AlphaMask = 0xFF000000u;
    hdr->bV5CSType = LCS_WINDOWS_COLOR_SPACE;
    hdr->bV5Intent = LCS_GM_IMAGES;

    uint8_t* dst = reinterpret_cast<uint8_t*>(hdr + 1);
    const size_t row_bytes = static_cast<size_t>(img.width) * 4u;
    for (int32_t y = 0; y < img.height; ++y) {
        const uint8_t* srow = img.ConstRowPtr(img.height - 1 - y);
        uint8_t* drow = dst + static_cast<size_t>(y) * row_bytes;
        for (int32_t x = 0; x < img.width; ++x) {
            const uint8_t b = srow[x * 4 + 0];
            const uint8_t g = srow[x * 4 + 1];
            const uint8_t r = srow[x * 4 + 2];
            const uint8_t a = srow[x * 4 + 3];
            if (a == 255) {
                drow[x * 4 + 0] = b;
                drow[x * 4 + 1] = g;
                drow[x * 4 + 2] = r;
                drow[x * 4 + 3] = 255;
            } else if (a == 0) {
                drow[x * 4 + 0] = 0;
                drow[x * 4 + 1] = 0;
                drow[x * 4 + 2] = 0;
                drow[x * 4 + 3] = 0;
            } else {
                const auto unpm = [a](uint8_t c) -> uint8_t {
                    return static_cast<uint8_t>(std::min(255u, (static_cast<uint32_t>(c) * 255u + a / 2u) / a));
                };
                drow[x * 4 + 0] = unpm(b);
                drow[x * 4 + 1] = unpm(g);
                drow[x * 4 + 2] = unpm(r);
                drow[x * 4 + 3] = a;
            }
        }
    }
    return h;
}

bool DecodeDibToImage(const void* dib_data, size_t dib_size, BgraImage& out_img) {
    if (!dib_data || dib_size < sizeof(BITMAPINFOHEADER)) return false;

    const auto* bih = static_cast<const BITMAPINFOHEADER*>(dib_data);
    if (bih->biWidth <= 0 || bih->biHeight == 0) return false;

    const int32_t w = bih->biWidth;
    const bool top_down = bih->biHeight < 0;
    const int32_t h = top_down ? -bih->biHeight : bih->biHeight;
    if (w <= 0 || h <= 0) return false;

    const uint32_t header_size = bih->biSize;
    size_t mask_bytes = 0;
    uint32_t r_mask = 0x00FF0000u;
    uint32_t g_mask = 0x0000FF00u;
    uint32_t b_mask = 0x000000FFu;
    uint32_t a_mask = 0xFF000000u;

    if (bih->biCompression == BI_BITFIELDS) {
        if (header_size >= sizeof(BITMAPV4HEADER)) {
            const auto* v4 = static_cast<const BITMAPV4HEADER*>(dib_data);
            r_mask = v4->bV4RedMask;
            g_mask = v4->bV4GreenMask;
            b_mask = v4->bV4BlueMask;
            a_mask = v4->bV4AlphaMask;
        } else if (dib_size >= header_size + 12) {
            const auto* masks = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(dib_data) + header_size);
            r_mask = masks[0];
            g_mask = masks[1];
            b_mask = masks[2];
            a_mask = 0;
            mask_bytes = 12;
        }
    }

    const size_t palette_bytes = static_cast<size_t>(bih->biClrUsed) * sizeof(RGBQUAD);
    const size_t offset = header_size + mask_bytes + palette_bytes;
    if (offset >= dib_size) return false;

    const uint8_t* src_bits = static_cast<const uint8_t*>(dib_data) + offset;
    const size_t available = dib_size - offset;

    if (bih->biBitCount == 32 && (bih->biCompression == BI_RGB || bih->biCompression == BI_BITFIELDS)) {
        const size_t row_bytes = static_cast<size_t>(w) * 4u;
        if (available < row_bytes * static_cast<size_t>(h)) return false;

        out_img.Allocate(w, h);
        const bool standard_bgra = (r_mask == 0x00FF0000u && g_mask == 0x0000FF00u && b_mask == 0x000000FFu);
        if (!standard_bgra) return false;

        const bool has_alpha_channel = (a_mask == 0xFF000000u);
        bool any_nonzero_alpha = false;
        if (has_alpha_channel) {
            for (size_t i = 3; i < row_bytes * static_cast<size_t>(h); i += 4) {
                if (src_bits[i] != 0) {
                    any_nonzero_alpha = true;
                    break;
                }
            }
        }

        for (int32_t y = 0; y < h; ++y) {
            const int32_t sy = top_down ? y : (h - 1 - y);
            const uint8_t* srow = src_bits + static_cast<size_t>(sy) * row_bytes;
            uint8_t* drow = out_img.RowPtr(y);
            for (int32_t x = 0; x < w; ++x) {
                const uint8_t b = srow[x * 4 + 0];
                const uint8_t g = srow[x * 4 + 1];
                const uint8_t r = srow[x * 4 + 2];
                const uint8_t a = any_nonzero_alpha ? srow[x * 4 + 3] : 255u;
                drow[x * 4 + 0] = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127u) / 255u);
                drow[x * 4 + 1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127u) / 255u);
                drow[x * 4 + 2] = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127u) / 255u);
                drow[x * 4 + 3] = a;
            }
        }
        return true;
    }

    if (bih->biBitCount == 24 && bih->biCompression == BI_RGB) {
        const size_t src_stride = ((static_cast<size_t>(w) * 3u) + 3u) & ~size_t(3);
        if (available < src_stride * static_cast<size_t>(h)) return false;

        out_img.Allocate(w, h);
        for (int32_t y = 0; y < h; ++y) {
            const int32_t sy = top_down ? y : (h - 1 - y);
            const uint8_t* srow = src_bits + static_cast<size_t>(sy) * src_stride;
            uint8_t* drow = out_img.RowPtr(y);
            for (int32_t x = 0; x < w; ++x) {
                drow[x * 4 + 0] = srow[x * 3 + 0];
                drow[x * 4 + 1] = srow[x * 3 + 1];
                drow[x * 4 + 2] = srow[x * 3 + 2];
                drow[x * 4 + 3] = 255;
            }
        }
        return true;
    }

    return false;
}

} // namespace

uint32_t Clipboard::PngFormatId() {
    static const uint32_t fmt = RegisterClipboardFormatW(L"PNG");
    return fmt;
}

bool Clipboard::WriteImage(HWND owner, const BgraImage& img, bool include_png_format) {
    if (img.empty()) return false;

    std::vector<uint8_t> png_bytes;
    if (include_png_format) {
        WicIo::EncodeToBytes(img, WicIo::ImageFormat::Png, png_bytes);
    }

    OpenClipboardGuard clip(owner);
    if (!clip.is_open()) return false;
    if (!EmptyClipboard()) return false;

    bool ok = false;

    // 1. Write registered "PNG" format first (lossless alpha for Obsidian, Chrome, Word, etc.)
    if (!png_bytes.empty()) {
        const UINT png_fmt = PngFormatId();
        if (png_fmt != 0) {
            HGLOBAL hpng = AllocGlobalCopy(png_bytes.data(), png_bytes.size());
            if (hpng) {
                if (SetClipboardData(png_fmt, hpng)) {
                    ok = true;
                } else {
                    GlobalFree(hpng);
                }
            }
        }
    }

    // 2. Always also write CF_DIBV5 for Win32 / Paint / legacy apps.
    HGLOBAL hdib = BuildDibV5FromImage(img);
    if (hdib) {
        if (SetClipboardData(CF_DIBV5, hdib)) {
            ok = true;
        } else {
            GlobalFree(hdib);
        }
    }

    return ok;
}

bool Clipboard::ReadImage(HWND owner, BgraImage& out_img) {
    out_img.ClearAll();
    OpenClipboardGuard clip(owner);
    if (!clip.is_open()) return false;

    // Prefer registered "PNG" format for full alpha fidelity.
    const UINT png_fmt = PngFormatId();
    if (png_fmt != 0 && IsClipboardFormatAvailable(png_fmt)) {
        HANDLE h = GetClipboardData(png_fmt);
        if (h) {
            const size_t sz = GlobalSize(h);
            GlobalLockGuard lock(h);
            if (lock && sz > 0) {
                if (WicIo::DecodeFromBytes(static_cast<const uint8_t*>(lock.get()), sz, out_img)) {
                    return true;
                }
            }
        }
    }

    // Fallback to CF_DIBV5.
    if (IsClipboardFormatAvailable(CF_DIBV5)) {
        HANDLE h = GetClipboardData(CF_DIBV5);
        if (h) {
            const size_t sz = GlobalSize(h);
            GlobalLockGuard lock(h);
            if (lock && sz > 0 && DecodeDibToImage(lock.get(), sz, out_img)) {
                return true;
            }
        }
    }

    // Fallback to CF_DIB.
    if (IsClipboardFormatAvailable(CF_DIB)) {
        HANDLE h = GetClipboardData(CF_DIB);
        if (h) {
            const size_t sz = GlobalSize(h);
            GlobalLockGuard lock(h);
            if (lock && sz > 0 && DecodeDibToImage(lock.get(), sz, out_img)) {
                return true;
            }
        }
    }

    // Final fallback to CF_BITMAP.
    if (IsClipboardFormatAvailable(CF_BITMAP)) {
        auto hbm = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
        if (hbm) {
            BITMAP bm{};
            if (GetObjectW(hbm, sizeof(bm), &bm) == sizeof(bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
                out_img.Allocate(bm.bmWidth, bm.bmHeight);
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = bm.bmWidth;
                bmi.bmiHeader.biHeight = -bm.bmHeight; // top-down
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;

                DcGuard hdc(CreateCompatibleDC(nullptr));
                if (hdc && GetDIBits(hdc.get(), hbm, 0, bm.bmHeight, out_img.pixels.data(), &bmi, DIB_RGB_COLORS) > 0) {
                    for (int32_t y = 0; y < out_img.height; ++y) {
                        uint8_t* row = out_img.RowPtr(y);
                        for (int32_t x = 0; x < out_img.width; ++x) {
                            row[x * 4 + 3] = 255;
                        }
                    }
                    return true;
                }
                out_img.ClearAll();
            }
        }
    }

    return false;
}

bool Clipboard::WriteText(HWND owner, const std::wstring& text) {
    OpenClipboardGuard clip(owner);
    if (!clip.is_open()) return false;
    if (!EmptyClipboard()) return false;

    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = AllocGlobalCopy(text.c_str(), bytes);
    if (!h) return false;
    if (!SetClipboardData(CF_UNICODETEXT, h)) {
        GlobalFree(h);
        return false;
    }
    return true;
}

bool Clipboard::ReadText(HWND owner, std::wstring& out_text) {
    out_text.clear();
    OpenClipboardGuard clip(owner);
    if (!clip.is_open()) return false;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return false;

    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h) return false;
    GlobalLockGuard lock(h);
    if (!lock) return false;
    out_text = static_cast<const wchar_t*>(lock.get());
    return true;
}

bool Clipboard::WriteFiles(HWND owner, const std::vector<std::wstring>& paths) {
    if (paths.empty()) return false;

    size_t chars = 1; // trailing double-null
    for (const auto& p : paths) {
        chars += p.size() + 1;
    }
    const size_t total_bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);

    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, total_bytes);
    if (!h) return false;
    {
        GlobalLockGuard lock(h);
        if (!lock) {
            GlobalFree(h);
            return false;
        }
        auto* df = static_cast<DROPFILES*>(lock.get());
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* cur = reinterpret_cast<wchar_t*>(df + 1);
        for (const auto& p : paths) {
            std::memcpy(cur, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
            cur += p.size() + 1;
        }
        *cur = L'\0';
    }

    OpenClipboardGuard clip(owner);
    if (!clip.is_open()) {
        GlobalFree(h);
        return false;
    }
    if (!EmptyClipboard()) {
        GlobalFree(h);
        return false;
    }
    if (!SetClipboardData(CF_HDROP, h)) {
        GlobalFree(h);
        return false;
    }
    return true;
}

bool Clipboard::ReadFiles(HWND owner, std::vector<std::wstring>& out_paths) {
    out_paths.clear();
    OpenClipboardGuard clip(owner);
    if (!clip.is_open()) return false;
    if (!IsClipboardFormatAvailable(CF_HDROP)) return false;

    auto hdrop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
    if (!hdrop) return false;

    const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
    for (UINT i = 0; i < count; ++i) {
        const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
        if (len == 0) continue;
        std::wstring path(len + 1, L'\0');
        const UINT copied = DragQueryFileW(hdrop, i, path.data(), len + 1);
        path.resize(copied);
        if (!path.empty()) {
            out_paths.push_back(std::move(path));
        }
    }
    return !out_paths.empty();
}

bool Clipboard::HasImage() {
    const UINT png_fmt = PngFormatId();
    return (png_fmt != 0 && IsClipboardFormatAvailable(png_fmt)) ||
           IsClipboardFormatAvailable(CF_DIBV5) ||
           IsClipboardFormatAvailable(CF_DIB) ||
           IsClipboardFormatAvailable(CF_BITMAP);
}

bool Clipboard::HasText() {
    return IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE;
}

bool Clipboard::HasFiles() {
    return IsClipboardFormatAvailable(CF_HDROP) != FALSE;
}

} // namespace snappin
