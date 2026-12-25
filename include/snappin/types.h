#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace snappin {

// Physical pixel rectangle in virtual screen coordinates (right/bottom exclusive).
struct RectI {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;

    constexpr int32_t width() const noexcept { return right - left; }
    constexpr int32_t height() const noexcept { return bottom - top; }
    constexpr bool empty() const noexcept { return right <= left || bottom <= top; }

    constexpr bool contains(int32_t x, int32_t y) const noexcept {
        return x >= left && x < right && y >= top && y < bottom;
    }

    constexpr RectI normalized() const noexcept {
        return RectI{
            std::min(left, right),
            std::min(top, bottom),
            std::max(left, right),
            std::max(top, bottom)
        };
    }

    constexpr RectI intersected(const RectI& other) const noexcept {
        const RectI r{
            std::max(left, other.left),
            std::max(top, other.top),
            std::min(right, other.right),
            std::min(bottom, other.bottom)
        };
        return r.empty() ? RectI{} : r;
    }

    constexpr bool operator==(const RectI& other) const noexcept {
        return left == other.left && top == other.top &&
               right == other.right && bottom == other.bottom;
    }
    constexpr bool operator!=(const RectI& other) const noexcept {
        return !(*this == other);
    }
};

struct PointI {
    int32_t x = 0;
    int32_t y = 0;

    constexpr bool operator==(const PointI& other) const noexcept {
        return x == other.x && y == other.y;
    }
};

struct PointF {
    float x = 0.0f;
    float y = 0.0f;

    constexpr bool operator==(const PointF& other) const noexcept {
        return x == other.x && y == other.y;
    }
};

struct ColorRgba {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    uint8_t a = 255;

    static constexpr ColorRgba Transparent() noexcept { return {0, 0, 0, 0}; }
    static constexpr ColorRgba Black() noexcept { return {0, 0, 0, 255}; }
    static constexpr ColorRgba White() noexcept { return {255, 255, 255, 255}; }
    static constexpr ColorRgba Red() noexcept { return {239, 68, 68, 255}; }

    constexpr uint32_t ToArgb() const noexcept {
        return (static_cast<uint32_t>(a) << 24) |
               (static_cast<uint32_t>(r) << 16) |
               (static_cast<uint32_t>(g) << 8) |
               static_cast<uint32_t>(b);
    }

    constexpr bool operator==(const ColorRgba& other) const noexcept {
        return r == other.r && g == other.g && b == other.b && a == other.a;
    }
};

// 32bpp premultiplied BGRA bitmap matching Direct2D / WIC GUID_WICPixelFormat32bppPBGRA.
// Memory layout per pixel: [B, G, R, A] where B, G, R are premultiplied by A/255.
struct BgraImage {
    int32_t width = 0;
    int32_t height = 0;
    int32_t stride = 0; // bytes per row (>= width * 4)
    std::vector<uint8_t> pixels;

    bool empty() const noexcept {
        return width <= 0 || height <= 0 || stride < width * 4 ||
               pixels.size() < static_cast<size_t>(stride) * static_cast<size_t>(height);
    }

    void Allocate(int32_t w, int32_t h, int32_t custom_stride = 0) {
        if (w <= 0 || h <= 0) {
            ClearAll();
            return;
        }
        width = w;
        height = h;
        stride = (custom_stride >= w * 4) ? custom_stride : (w * 4);
        pixels.assign(static_cast<size_t>(stride) * static_cast<size_t>(height), 0);
    }

    void ClearAll() noexcept {
        width = 0;
        height = 0;
        stride = 0;
        pixels.clear();
    }

    void Fill(uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
        if (empty()) return;
        for (int32_t y = 0; y < height; ++y) {
            uint8_t* row = RowPtr(y);
            for (int32_t x = 0; x < width; ++x) {
                row[x * 4 + 0] = b;
                row[x * 4 + 1] = g;
                row[x * 4 + 2] = r;
                row[x * 4 + 3] = a;
            }
        }
    }

    uint8_t* RowPtr(int32_t y) noexcept {
        return pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(stride);
    }

    const uint8_t* ConstRowPtr(int32_t y) const noexcept {
        return pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(stride);
    }

    bool HasTransparency() const noexcept {
        if (empty()) return false;
        for (int32_t y = 0; y < height; ++y) {
            const uint8_t* row = ConstRowPtr(y);
            for (int32_t x = 0; x < width; ++x) {
                if (row[x * 4 + 3] < 255) {
                    return true;
                }
            }
        }
        return false;
    }

    BgraImage Crop(const RectI& rect) const {
        BgraImage out;
        if (empty()) return out;
        const RectI bounds{0, 0, width, height};
        const RectI r = rect.normalized().intersected(bounds);
        if (r.empty()) return out;
        out.Allocate(r.width(), r.height());
        const size_t copy_bytes = static_cast<size_t>(r.width()) * 4;
        for (int32_t y = 0; y < r.height(); ++y) {
            std::memcpy(out.RowPtr(y), ConstRowPtr(r.top + y) + static_cast<size_t>(r.left) * 4, copy_bytes);
        }
        return out;
    }

    BgraImage Clone() const {
        return *this;
    }
};

struct MonitorInfo {
    int32_t index = 0;
    std::wstring device_name;
    RectI bounds;
    RectI work_area;
    uint32_t dpi_x = 96;
    uint32_t dpi_y = 96;
    bool is_primary = false;

    float scale() const noexcept {
        return dpi_x > 0 ? static_cast<float>(dpi_x) / 96.0f : 1.0f;
    }
};

// modifiers matches Win32 MOD_ALT (1), MOD_CONTROL (2), MOD_SHIFT (4), MOD_WIN (8).
struct HotKeyConfig {
    uint32_t modifiers = 0;
    uint32_t vk = 0;
    bool enabled = true;
};

struct BeautifyOptions {
    bool enabled = false;
    bool rounded_corners = false;
    float corner_radius = 12.0f;
    int32_t padding = 24;
    bool transparent_background = false;
    bool use_gradient = true;
    ColorRgba bg_color_start{102, 126, 234, 255};
    ColorRgba bg_color_end{118, 75, 162, 255};
    float gradient_angle_deg = 135.0f;
    bool shadow_enabled = true;
    float shadow_blur = 16.0f;
    float shadow_offset_x = 0.0f;
    float shadow_offset_y = 8.0f;
    ColorRgba shadow_color{0, 0, 0, 110};
};

struct AppConfig {
    // Hotkeys (defaults use Win32 MOD_* constants: ALT=1, CTRL=2, SHIFT=4)
    HotKeyConfig hk_capture{0x0001, 'A', true};             // Alt+A
    HotKeyConfig hk_pin_clipboard{0x0002, '2', true};       // Ctrl+2
    HotKeyConfig hk_ocr{0x0001 | 0x0002, 'O', true};        // Ctrl+Alt+O
    HotKeyConfig hk_scroll{0x0001 | 0x0002, 'S', true};     // Ctrl+Alt+S
    HotKeyConfig hk_record{0x0001 | 0x0002, 'G', true};     // Ctrl+Alt+G
    HotKeyConfig hk_toggle_pins{0x0001 | 0x0004, 'P', true}; // Alt+Shift+P
    HotKeyConfig hk_quick_save{0x0001 | 0x0004, 'S', true};  // Alt+Shift+S

    // Saving
    std::wstring save_dir;
    std::wstring image_format = L"png";
    int32_t jpg_quality = 92;
    bool auto_copy_on_save = true;
    bool show_notifications = true;

    // Capture behavior
    bool capture_cursor = false;
    bool capture_window_elements = true;
    bool copy_transparent_png_format = true;
    int32_t default_delay_sec = 0;
    float default_corner_radius = 12.0f;

    // Recorder
    int32_t record_fps = 15;
    std::wstring record_format = L"gif";
    bool record_cursor = true;
    bool record_show_clicks = true;

    // App behavior
    bool autostart = false;
    bool close_to_tray = true;
    std::wstring language = L"zh-CN";

    BeautifyOptions beautify;

    static AppConfig MakeDefault() {
        return AppConfig{};
    }
};

enum class CaptureAction {
    Cancel = 0,
    Copy,
    Save,
    Pin,
    Ocr,
    ScrollCapture,
    Record,
    QuickSave
};

struct CaptureResult {
    CaptureAction action = CaptureAction::Cancel;
    RectI region;
    BgraImage image;
    bool has_alpha = false;
    std::wstring saved_path;
    std::wstring ocr_text;
};

} // namespace snappin
