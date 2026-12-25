#include "snappin/common.h"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace snappin;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                 \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "[FAIL] Line " << __LINE__ << ": " << (msg) << "\n";            \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

struct TempDirGuard {
    fs::path path;
    explicit TempDirGuard(const std::wstring& name) {
        wchar_t tmp[MAX_PATH * 2]{};
        const DWORD len = GetTempPathW(static_cast<DWORD>(std::size(tmp)), tmp);
        path = fs::path(std::wstring(tmp, len)) / name;
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// Premultiplies straight RGBA into a BgraImage pixel at (x, y).
void SetPixelStraight(BgraImage& img, int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint8_t* p = img.RowPtr(y) + static_cast<size_t>(x) * 4u;
    p[0] = static_cast<uint8_t>((static_cast<uint32_t>(b) * a + 127u) / 255u);
    p[1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * a + 127u) / 255u);
    p[2] = static_cast<uint8_t>((static_cast<uint32_t>(r) * a + 127u) / 255u);
    p[3] = a;
}

BgraImage MakeAlphaTestImage() {
    BgraImage img;
    img.Allocate(32, 24);
    for (int32_t y = 0; y < img.height; ++y) {
        for (int32_t x = 0; x < img.width; ++x) {
            if (x < 8) {
                // Fully transparent
                SetPixelStraight(img, x, y, 200, 100, 50, 0);
            } else if (x < 16) {
                // Semi-transparent (alpha = 128)
                SetPixelStraight(img, x, y, 240, 80, 40, 128);
            } else if (x < 24) {
                // Opaque red-ish
                SetPixelStraight(img, x, y, 220, 30, 60, 255);
            } else {
                // Opaque blue-ish gradient
                SetPixelStraight(img, x, y, static_cast<uint8_t>(x * 7), static_cast<uint8_t>(y * 10), 250, 255);
            }
        }
    }
    return img;
}

bool PixelsClose(const BgraImage& a, const BgraImage& b, int tol, std::string& reason) {
    if (a.width != b.width || a.height != b.height) {
        reason = "dimension mismatch";
        return false;
    }
    for (int32_t y = 0; y < a.height; ++y) {
        const uint8_t* ra = a.ConstRowPtr(y);
        const uint8_t* rb = b.ConstRowPtr(y);
        for (int32_t x = 0; x < a.width; ++x) {
            for (int c = 0; c < 4; ++c) {
                const int diff = std::abs(static_cast<int>(ra[x * 4 + c]) - static_cast<int>(rb[x * 4 + c]));
                if (diff > tol) {
                    reason = "pixel mismatch at (" + std::to_string(x) + "," + std::to_string(y) +
                             ") ch=" + std::to_string(c) + " got=" + std::to_string(rb[x * 4 + c]) +
                             " exp=" + std::to_string(ra[x * 4 + c]);
                    return false;
                }
            }
        }
    }
    return true;
}

void TestConfigStore(const TempDirGuard& tmp) {
    AppConfig cfg = AppConfig::MakeDefault();
    cfg.save_dir = L"D:\\截图工具\\输出目录\\quote\"and\\slash\t制表\n换行";
    cfg.image_format = L"webp";
    cfg.jpg_quality = 87;
    cfg.auto_copy_on_save = false;
    cfg.show_notifications = false;
    cfg.capture_cursor = true;
    cfg.capture_window_elements = false;
    cfg.copy_transparent_png_format = true;
    cfg.default_delay_sec = 5;
    cfg.default_corner_radius = 18.5f;
    cfg.record_fps = 24;
    cfg.record_format = L"mp4";
    cfg.record_cursor = false;
    cfg.record_show_clicks = false;
    cfg.autostart = true;
    cfg.close_to_tray = false;
    cfg.language = L"zh-CN-测试";

    cfg.hk_capture = {MOD_CONTROL | MOD_SHIFT, 'Q', true};
    cfg.hk_ocr = {MOD_ALT, 'X', false};
    cfg.beautify.enabled = true;
    cfg.beautify.rounded_corners = true;
    cfg.beautify.corner_radius = 20.0f;
    cfg.beautify.padding = 32;
    cfg.beautify.transparent_background = true;
    cfg.beautify.use_gradient = false;
    cfg.beautify.bg_color_start = {11, 22, 33, 244};
    cfg.beautify.bg_color_end = {55, 66, 77, 188};
    cfg.beautify.gradient_angle_deg = 45.0f;
    cfg.beautify.shadow_enabled = true;
    cfg.beautify.shadow_blur = 22.5f;
    cfg.beautify.shadow_offset_x = -3.0f;
    cfg.beautify.shadow_offset_y = 9.0f;
    cfg.beautify.shadow_color = {1, 2, 3, 120};

    // 1. In-memory JSON round-trip
    const std::string json = ConfigStore::SerializeToJson(cfg);
    CHECK(!json.empty(), "SerializeToJson returned empty");

    AppConfig parsed;
    std::wstring err;
    CHECK(ConfigStore::DeserializeFromJson(json, parsed, &err), "DeserializeFromJson failed");
    CHECK(parsed.save_dir == cfg.save_dir, "save_dir special chars/Chinese mismatch");
    CHECK(parsed.image_format == cfg.image_format, "image_format mismatch");
    CHECK(parsed.jpg_quality == 87, "jpg_quality mismatch");
    CHECK(parsed.auto_copy_on_save == false, "auto_copy_on_save mismatch");
    CHECK(parsed.capture_cursor == true, "capture_cursor mismatch");
    CHECK(parsed.default_delay_sec == 5, "default_delay_sec mismatch");
    CHECK(std::fabs(parsed.default_corner_radius - 18.5f) < 0.01f, "default_corner_radius mismatch");
    CHECK(parsed.record_fps == 24, "record_fps mismatch");
    CHECK(parsed.record_format == L"mp4", "record_format mismatch");
    CHECK(parsed.autostart == true, "autostart mismatch");
    CHECK(parsed.language == L"zh-CN-测试", "language mismatch");
    CHECK(parsed.hk_capture.modifiers == (MOD_CONTROL | MOD_SHIFT) && parsed.hk_capture.vk == 'Q' && parsed.hk_capture.enabled,
          "hk_capture mismatch");
    CHECK(parsed.hk_ocr.modifiers == MOD_ALT && parsed.hk_ocr.vk == 'X' && !parsed.hk_ocr.enabled,
          "hk_ocr mismatch");
    CHECK(parsed.beautify.enabled && parsed.beautify.rounded_corners && parsed.beautify.transparent_background,
          "beautify flags mismatch");
    CHECK(parsed.beautify.padding == 32 && std::fabs(parsed.beautify.corner_radius - 20.0f) < 0.01f,
          "beautify dims mismatch");
    CHECK(parsed.beautify.bg_color_start == cfg.beautify.bg_color_start, "bg_color_start mismatch");
    CHECK(parsed.beautify.bg_color_end == cfg.beautify.bg_color_end, "bg_color_end mismatch");
    CHECK(parsed.beautify.shadow_color == cfg.beautify.shadow_color, "shadow_color mismatch");
    CHECK(std::fabs(parsed.beautify.shadow_offset_x - (-3.0f)) < 0.01f, "negative shadow_offset_x mismatch");

    // 2. File Save/Load with Chinese directory path
    const fs::path zh_cfg = tmp.path / L"中文配置目录" / L"设置文件.json";
    CHECK(ConfigStore::Save(cfg, zh_cfg.wstring(), &err), "ConfigStore::Save to Chinese path failed");
    CHECK(fs::exists(zh_cfg), "Saved config file does not exist");

    AppConfig loaded;
    CHECK(ConfigStore::Load(loaded, zh_cfg.wstring(), &err), "ConfigStore::Load from Chinese path failed");
    CHECK(loaded.save_dir == cfg.save_dir, "File round-trip save_dir mismatch");
    CHECK(loaded.language == cfg.language, "File round-trip language mismatch");

    // 3. UTF-8 BOM handling
    const fs::path bom_cfg = tmp.path / L"bom_config.json";
    {
        std::ofstream ofs(bom_cfg, std::ios::binary | std::ios::trunc);
        const char bom[3] = {'\xEF', '\xBB', '\xBF'};
        ofs.write(bom, 3);
        ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
    }
    AppConfig bom_loaded;
    CHECK(ConfigStore::Load(bom_loaded, bom_cfg.wstring(), &err), "ConfigStore::Load with BOM failed");
    CHECK(bom_loaded.jpg_quality == 87, "BOM loaded jpg_quality mismatch");

    // 4. Non-existent file loads defaults
    AppConfig def_loaded;
    CHECK(ConfigStore::Load(def_loaded, (tmp.path / L"does_not_exist.json").wstring(), &err),
          "ConfigStore::Load missing file should return true with defaults");
    CHECK(def_loaded.image_format == L"png", "Missing file should default image_format to png");

    // 5. Invalid JSON fails cleanly
    AppConfig bad_loaded;
    CHECK(!ConfigStore::DeserializeFromJson("{not valid json", bad_loaded, &err),
          "DeserializeFromJson should reject invalid JSON");

    // 6. Unicode \uXXXX escape and surrogate pair parsing
    AppConfig esc_loaded;
    const std::string esc_json = R"({"save_dir":"C:\\\u6d4b\u8bd5\\a\"b","language":"\uD83D\uDE80"})";
    CHECK(ConfigStore::DeserializeFromJson(esc_json, esc_loaded, &err), "Unicode escape JSON parse failed");
    CHECK(esc_loaded.save_dir == L"C:\\测试\\a\"b", "Unicode \\uXXXX decode mismatch");
    CHECK(esc_loaded.language == L"\U0001F680", "Surrogate pair decode mismatch");
}

void TestWicIo(const TempDirGuard& tmp) {
    const BgraImage src = MakeAlphaTestImage();
    CHECK(src.HasTransparency(), "Source image should report transparency");

    // 1. In-memory PNG encode/decode alpha round-trip
    std::vector<uint8_t> png_bytes;
    std::wstring err;
    CHECK(WicIo::EncodeToBytes(src, WicIo::ImageFormat::Png, png_bytes, 92, &err), "PNG EncodeToBytes failed");
    CHECK(!png_bytes.empty(), "Encoded PNG bytes empty");

    BgraImage mem_decoded;
    CHECK(WicIo::DecodeFromBytes(png_bytes.data(), png_bytes.size(), mem_decoded, &err), "PNG DecodeFromBytes failed");
    CHECK(mem_decoded.HasTransparency(), "Decoded PNG lost transparency");
    std::string reason;
    CHECK(PixelsClose(src, mem_decoded, 2, reason), "PNG memory round-trip mismatch: " + reason);

    // Verify exact alpha values across the 4 stripes
    CHECK(mem_decoded.ConstRowPtr(10)[2 * 4 + 3] == 0, "PNG transparent stripe alpha != 0");
    CHECK(mem_decoded.ConstRowPtr(10)[10 * 4 + 3] == 128, "PNG semi-transparent stripe alpha != 128");
    CHECK(mem_decoded.ConstRowPtr(10)[20 * 4 + 3] == 255, "PNG opaque stripe alpha != 255");

    // 2. File PNG save/load with Chinese path
    const fs::path png_path = tmp.path / L"截图测试" / L"透明圆角.png";
    CHECK(WicIo::SaveImage(src, png_path.wstring(), WicIo::ImageFormat::Auto, 92, &err), "PNG SaveImage failed");
    BgraImage file_decoded;
    CHECK(WicIo::LoadImage(png_path.wstring(), file_decoded, &err), "PNG LoadImage failed");
    CHECK(PixelsClose(src, file_decoded, 2, reason), "PNG file round-trip mismatch: " + reason);

    // 3. JPEG & BMP save/load sanity
    const fs::path jpg_path = tmp.path / L"test.jpg";
    CHECK(WicIo::SaveImage(src, jpg_path.wstring(), WicIo::ImageFormat::Jpeg, 90, &err), "JPEG SaveImage failed");
    BgraImage jpg_decoded;
    CHECK(WicIo::LoadImage(jpg_path.wstring(), jpg_decoded, &err), "JPEG LoadImage failed");
    CHECK(jpg_decoded.width == src.width && jpg_decoded.height == src.height, "JPEG dimension mismatch");

    const fs::path bmp_path = tmp.path / L"test.bmp";
    CHECK(WicIo::SaveImage(src, bmp_path.wstring(), WicIo::ImageFormat::Bmp, 100, &err), "BMP SaveImage failed");
    BgraImage bmp_decoded;
    CHECK(WicIo::LoadImage(bmp_path.wstring(), bmp_decoded, &err), "BMP LoadImage failed");
    CHECK(bmp_decoded.width == src.width && bmp_decoded.height == src.height, "BMP dimension mismatch");
}

void TestClipboard(const TempDirGuard& tmp) {
    HWND owner = CreateWindowExW(
        0, L"STATIC", L"SnapPinTestClip", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    CHECK(owner != nullptr, "Failed to create message-only HWND for clipboard test");

    const BgraImage src = MakeAlphaTestImage();
    std::string reason;

    // 1. PNG + CF_DIBV5 dual format
    CHECK(Clipboard::WriteImage(owner, src, true), "Clipboard::WriteImage (PNG+DIBV5) failed");
    CHECK(Clipboard::HasImage(), "Clipboard::HasImage returned false");
    const UINT png_fmt = Clipboard::PngFormatId();
    CHECK(png_fmt != 0, "Clipboard::PngFormatId returned 0");
    CHECK(IsClipboardFormatAvailable(png_fmt) != FALSE, "Registered PNG format missing on clipboard");
    CHECK(IsClipboardFormatAvailable(CF_DIBV5) != FALSE, "CF_DIBV5 format missing on clipboard");

    BgraImage read_png;
    CHECK(Clipboard::ReadImage(owner, read_png), "Clipboard::ReadImage (PNG+DIBV5) failed");
    CHECK(read_png.HasTransparency(), "Clipboard PNG read lost transparency");
    CHECK(PixelsClose(src, read_png, 2, reason), "Clipboard PNG round-trip mismatch: " + reason);

    // 2. CF_DIBV5 only path (verifies DIBV5 header & alpha round-trip directly)
    CHECK(Clipboard::WriteImage(owner, src, false), "Clipboard::WriteImage (DIBV5 only) failed");
    CHECK(IsClipboardFormatAvailable(png_fmt) == FALSE, "PNG format should be absent when include_png_format=false");
    CHECK(IsClipboardFormatAvailable(CF_DIBV5) != FALSE, "CF_DIBV5 missing in DIBV5-only write");

    BgraImage read_dibv5;
    CHECK(Clipboard::ReadImage(owner, read_dibv5), "Clipboard::ReadImage (DIBV5 only) failed");
    CHECK(read_dibv5.HasTransparency(), "Clipboard CF_DIBV5 read lost transparency");
    CHECK(PixelsClose(src, read_dibv5, 2, reason), "Clipboard CF_DIBV5 round-trip mismatch: " + reason);

    // 3. CF_UNICODETEXT round-trip
    const std::wstring sample_text = L"SnapPin 贴图 OCR 测试\r\n第二行 🚀 \"quoted\"";
    CHECK(Clipboard::WriteText(owner, sample_text), "Clipboard::WriteText failed");
    CHECK(Clipboard::HasText(), "Clipboard::HasText returned false");
    std::wstring read_text;
    CHECK(Clipboard::ReadText(owner, read_text), "Clipboard::ReadText failed");
    CHECK(read_text == sample_text, "Clipboard text round-trip mismatch");

    // 4. CF_HDROP round-trip
    const fs::path f1 = tmp.path / L"中文图片1.png";
    const fs::path f2 = tmp.path / L"second file.txt";
    {
        std::ofstream(f1, std::ios::binary) << "a";
        std::ofstream(f2, std::ios::binary) << "b";
    }
    const std::vector<std::wstring> files = {f1.wstring(), f2.wstring()};
    CHECK(Clipboard::WriteFiles(owner, files), "Clipboard::WriteFiles failed");
    CHECK(Clipboard::HasFiles(), "Clipboard::HasFiles returned false");
    std::vector<std::wstring> read_files;
    CHECK(Clipboard::ReadFiles(owner, read_files), "Clipboard::ReadFiles failed");
    CHECK(read_files.size() == 2 && read_files[0] == files[0] && read_files[1] == files[1],
          "Clipboard CF_HDROP round-trip mismatch");

    if (owner) {
        DestroyWindow(owner);
    }
}

void TestMonitorManager() {
    const auto monitors = MonitorManager::EnumerateMonitors();
    CHECK(!monitors.empty(), "EnumerateMonitors returned empty list");

    bool found_primary = false;
    for (const auto& m : monitors) {
        CHECK(!m.bounds.empty(), "Monitor bounds empty");
        CHECK(!m.work_area.empty(), "Monitor work_area empty");
        CHECK(m.dpi_x > 0 && m.dpi_y > 0, "Monitor DPI must be > 0");
        CHECK(m.scale() > 0.0f, "Monitor scale must be > 0");
        if (m.is_primary) found_primary = true;
    }
    CHECK(found_primary, "No primary monitor found");

    const RectI vbounds = MonitorManager::GetVirtualScreenBounds();
    CHECK(!vbounds.empty(), "Virtual screen bounds empty");

    const MonitorInfo prim = MonitorManager::PrimaryMonitor();
    CHECK(!prim.bounds.empty(), "PrimaryMonitor bounds empty");
    CHECK(vbounds.left <= prim.bounds.left && vbounds.top <= prim.bounds.top &&
          vbounds.right >= prim.bounds.right && vbounds.bottom >= prim.bounds.bottom,
          "Virtual screen bounds do not enclose primary monitor");

    const int32_t cx = (prim.bounds.left + prim.bounds.right) / 2;
    const int32_t cy = (prim.bounds.top + prim.bounds.bottom) / 2;
    const MonitorInfo at_pt = MonitorManager::MonitorFromPoint(cx, cy);
    CHECK(at_pt.bounds == prim.bounds, "MonitorFromPoint(primary center) mismatch");

    const MonitorInfo at_rc = MonitorManager::MonitorFromRect(prim.bounds);
    CHECK(at_rc.bounds == prim.bounds, "MonitorFromRect(primary) mismatch");

    CHECK(MonitorManager::GetDpiForPoint(cx, cy) > 0, "GetDpiForPoint returned 0");
    CHECK(MonitorManager::GetDpiForWindow(nullptr) > 0, "GetDpiForWindow(nullptr) returned 0");
    CHECK(std::fabs(MonitorManager::ScaleForDpi(144) - 1.5f) < 0.001f, "ScaleForDpi(144) != 1.5");
}

void TestPathUtilAndLogger(const TempDirGuard& tmp) {
    const std::wstring w = L"中文路径\\SnapPin 🚀";
    const std::string u8 = PathUtil::WideToUtf8(w);
    CHECK(!u8.empty(), "WideToUtf8 empty");
    CHECK(PathUtil::Utf8ToWide(u8) == w, "WideToUtf8/Utf8ToWide round-trip mismatch");

    const std::wstring ts_name = PathUtil::GenerateTimestampFileName(L"Snap", L".png");
    CHECK(ts_name.find(L"Snap_") == 0 && ts_name.find(L".png") != std::wstring::npos,
          "GenerateTimestampFileName format mismatch");

    const fs::path log_path = tmp.path / L"日志" / L"test.log";
    Logger::Init(log_path.wstring(), 1024 * 1024);
    Logger::Info("SnapPin test_common log entry");
    Logger::LogW(Logger::LogLevel::Warn, L"中文日志行");
    CHECK(Logger::CurrentLogPath() == log_path.wstring(), "CurrentLogPath mismatch");
    CHECK(fs::exists(log_path) && fs::file_size(log_path) > 0, "Logger failed to write log file");
}

} // namespace

int main() {
    ComInitGuard com(COINIT_APARTMENTTHREADED);
    TempDirGuard tmp(L"SnapPin_test_common");

    TestConfigStore(tmp);
    TestWicIo(tmp);
    TestClipboard(tmp);
    TestMonitorManager();
    TestPathUtilAndLogger(tmp);

    if (g_failures == 0) {
        std::cout << "[PASS] test_common: all checks passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] test_common: " << g_failures << " check(s) failed.\n";
    return 1;
}
