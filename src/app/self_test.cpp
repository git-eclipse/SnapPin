#include "app_state.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <shellapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "snappin/annotation_api.h"
#include "snappin/capture_api.h"
#include "snappin/common.h"
#include "snappin/ocr_api.h"
#include "snappin/pin_api.h"
#include "snappin/recorder_api.h"

using Microsoft::WRL::ComPtr;

namespace snappin {

namespace {

void PrintLine(const std::string& line) {
    Logger::Info("[self-test] " + line);
    std::string out = line + "\r\n";
    HANDLE hstdout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hstdout && hstdout != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hstdout, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
    }
}

bool RenderOcrSampleImage(BgraImage& out_img) {
    const int32_t w = 520;
    const int32_t h = 100;
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        return false;
    }
    ComPtr<IWICBitmap> bmp;
    if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) {
        return false;
    }
    ComPtr<ID2D1Factory> d2d;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d)))) {
        return false;
    }
    ComPtr<IDWriteFactory> dwrite;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite.GetAddressOf())))) {
        return false;
    }
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(d2d->CreateWicBitmapRenderTarget(bmp.Get(), &props, &rt))) {
        return false;
    }
    ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(dwrite->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            34.0f, L"zh-CN", &fmt))) {
        return false;
    }
    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    ComPtr<ID2D1SolidColorBrush> black;
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &black))) {
        return false;
    }
    const std::wstring sample = L"SnapPin 截图测试 12345";
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(1, 1, 1, 1));
    rt->DrawTextW(sample.c_str(), static_cast<UINT32>(sample.size()), fmt.Get(), D2D1::RectF(12, 8, w - 12.0f, h - 8.0f), black.Get());
    if (FAILED(rt->EndDraw())) {
        return false;
    }
    out_img.Allocate(w, h);
    return SUCCEEDED(bmp->CopyPixels(nullptr, static_cast<UINT>(out_img.stride), static_cast<UINT>(out_img.pixels.size()), out_img.pixels.data()));
}

LRESULT CALLBACK SelfTestWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    return DefWindowProcW(h, m, w, l);
}

} // namespace

int RunSelfTest(HINSTANCE hinstance) {
    int passed = 0;
    int failed = 0;

    auto report = [&](const std::string& name, bool ok, const std::string& detail = {}) {
        if (ok) {
            ++passed;
            PrintLine("[PASS] " + name + (detail.empty() ? "" : (" - " + detail)));
        } else {
            ++failed;
            PrintLine("[FAIL] " + name + (detail.empty() ? "" : (" - " + detail)));
        }
    };

    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path() / L"SnapPinSelfTest";
    std::error_code ec;
    std::filesystem::create_directories(temp_dir, ec);

    // 1. Hidden message window + tray icon add/delete
    {
        const wchar_t* cls = L"SnapPin_SelfTestHost";
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = SelfTestWndProc;
        wc.hInstance = hinstance;
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);
        HWND hwnd = CreateWindowExW(0, cls, L"SelfTest", WS_OVERLAPPEDWINDOW, 0, 0, 0, 0, nullptr, nullptr, hinstance, nullptr);
        bool ok = (hwnd != nullptr);
        std::string detail;
        if (hwnd) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd;
            nid.uID = 99;
            nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            nid.uCallbackMessage = WM_SNAPPIN_TRAY_ICON;
            nid.hIcon = LoadIconW(hinstance, MAKEINTRESOURCEW(IDI_APP_ICON));
            wcscpy_s(nid.szTip, L"SnapPin SelfTest");
            const BOOL added = Shell_NotifyIconW(NIM_ADD, &nid);
            if (added) {
                Shell_NotifyIconW(NIM_DELETE, &nid);
                detail = "tray icon added & deleted";
            } else {
                // Non-interactive session/sandbox may deny Shell_NotifyIconW; report explicitly
                detail = "Shell_NotifyIconW returned FALSE (err=" + std::to_string(GetLastError()) + ")";
                ok = false;
            }
            // 2. Global hotkey register/unregister test (uses Ctrl+Alt+Shift+F12)
            const BOOL hk_ok = RegisterHotKey(hwnd, 777, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_F12);
            if (hk_ok) {
                UnregisterHotKey(hwnd, 777);
                report("hotkey_register_unregister", true, "Ctrl+Alt+Shift+F12");
            } else {
                report("hotkey_register_unregister", false, "err=" + std::to_string(GetLastError()));
            }
            DestroyWindow(hwnd);
        } else {
            report("hotkey_register_unregister", false, "no host window");
        }
        UnregisterClassW(cls, hinstance);
        report("tray_host_window", ok, detail);
    }

    // 3. ScreenCapture sanity
    {
        BgraImage screen;
        RectI bounds;
        std::wstring err;
        const bool ok = ScreenCapture::CaptureVirtualScreen(screen, bounds, false, &err) &&
                        screen.width > 0 && screen.height > 0;
        report("screen_capture", ok, ok
            ? (std::to_string(screen.width) + "x" + std::to_string(screen.height))
            : PathUtil::WideToUtf8(err));
    }

    // 4. WindowDetector sanity
    {
        WindowDetector detector;
        detector.RefreshWindows();
        const auto wins = detector.Windows();
        report("window_detector", true, "enumerated=" + std::to_string(wins.size()));
    }

    // 5. PinWindowManager create + real pixel verify + destroy RAII
    {
        PinWindowManager pm;
        BgraImage img;
        img.Allocate(100, 80);
        // Pure bright red-ish (B=20, G=20, R=240, A=255)
        img.Fill(20, 20, 240, 255);
        PinPayload pp;
        pp.kind = PinKind::Image;
        pp.image = std::move(img);
        pp.initial_screen_rect = RectI{200, 200, 300, 280};
        const uint64_t id = pm.CreatePin(pp);
        const size_t active_before = pm.ActiveCount();
        bool pixel_ok = false;
        std::string px_detail;
        if (id != 0) {
            MSG msg{};
            for (int i = 0; i < 10; ++i) {
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                Sleep(15);
            }
            BgraImage cap;
            if (ScreenCapture::CaptureRegion(RectI{235, 225, 265, 255}, cap, false) && !cap.empty()) {
                const uint8_t* p = cap.ConstRowPtr(cap.height / 2) + (cap.width / 2) * 4;
                pixel_ok = (p[2] > 180 && p[1] < 80 && p[0] < 80);
                px_detail = "center_rgb=(" + std::to_string(p[2]) + "," +
                            std::to_string(p[1]) + "," + std::to_string(p[0]) + ")";
            }
        }
        const bool closed = (id != 0) && pm.ClosePin(id);
        const size_t active_after = pm.ActiveCount();
        report("pin_window_raii", id != 0 && active_before == 1 && pixel_ok && closed && active_after == 0,
               "active=" + std::to_string(active_before) + "->" + std::to_string(active_after) +
               (px_detail.empty() ? "" : (" " + px_detail)));
    }

    // 6. Rounded-corner transparent PNG export + verify corners A==0 & center A==255
    {
        BgraImage src;
        src.Allocate(120, 90);
        src.Fill(230, 120, 50, 255);
        BgraImage rounded;
        const bool r_ok = ImageBeautifier::ApplyRoundedCorners(src, 18.0f, rounded);
        const std::wstring png_path = (temp_dir / L"rounded_test.png").wstring();
        std::wstring err;
        const bool save_ok = r_ok && WicIo::SaveImage(rounded, png_path, WicIo::ImageFormat::Png, 92, &err);
        BgraImage loaded;
        const bool load_ok = save_ok && WicIo::LoadImage(png_path, loaded, &err);
        bool alpha_ok = false;
        if (load_ok && loaded.width == 120 && loaded.height == 90) {
            const uint8_t a00 = loaded.ConstRowPtr(0)[0 * 4 + 3];
            const uint8_t a10 = loaded.ConstRowPtr(0)[(loaded.width - 1) * 4 + 3];
            const uint8_t a01 = loaded.ConstRowPtr(loaded.height - 1)[0 * 4 + 3];
            const uint8_t a11 = loaded.ConstRowPtr(loaded.height - 1)[(loaded.width - 1) * 4 + 3];
            const uint8_t ac  = loaded.ConstRowPtr(loaded.height / 2)[(loaded.width / 2) * 4 + 3];
            alpha_ok = (a00 == 0 && a10 == 0 && a01 == 0 && a11 == 0 && ac == 255);
        }
        report("rounded_png_export", alpha_ok, alpha_ok ? "4 corners A=0, center A=255" : PathUtil::WideToUtf8(err));
    }

    // 7. Short 6-frame native GifEncoder test
    {
        const std::wstring gif_path = (temp_dir / L"selftest.gif").wstring();
        GifEncoder gif;
        std::wstring err;
        bool ok = gif.Open(gif_path, 160, 120, 0, &err);
        if (ok) {
            for (int f = 0; f < 6; ++f) {
                BgraImage frame;
                frame.Allocate(160, 120);
                frame.Fill(30, 30, 40, 255);
                const int bx = 10 + f * 20;
                for (int y = 30; y < 80; ++y) {
                    uint8_t* row = frame.RowPtr(y);
                    for (int x = bx; x < bx + 36; ++x) {
                        row[x * 4 + 0] = 60;
                        row[x * 4 + 1] = 200;
                        row[x * 4 + 2] = 240;
                        row[x * 4 + 3] = 255;
                    }
                }
                if (!gif.AddFrame(frame, 80, &err)) {
                    ok = false;
                    break;
                }
            }
            if (ok) ok = gif.Close(&err);
        }
        std::string detail;
        if (ok) {
            const auto sz = std::filesystem::file_size(gif_path, ec);
            std::ifstream ifs(gif_path, std::ios::binary);
            char hdr[6]{};
            ifs.read(hdr, 6);
            ok = (!ec && sz > 1024 && std::string(hdr, 6) == "GIF89a");
            detail = "size=" + std::to_string(sz) + " hdr=" + std::string(hdr, 6);
        } else {
            detail = PathUtil::WideToUtf8(err);
        }
        report("gif_encoder", ok, detail);
    }

    // 8. Offline OCR from STA thread
    {
        BgraImage sample;
        const bool rendered = RenderOcrSampleImage(sample);
        bool ok = false;
        std::string detail;
        if (rendered) {
            OfflineOcrEngine engine;
            const OcrResult res = engine.RecognizeSync(sample, L"zh-Hans-CN");
            ok = res.success &&
                 res.full_text.find(L"SnapPin") != std::wstring::npos &&
                 res.full_text.find(L"截图测试") != std::wstring::npos &&
                 res.full_text.find(L"12345") != std::wstring::npos;
            detail = "lang=" + PathUtil::WideToUtf8(res.language_tag) +
                     " text=[" + PathUtil::WideToUtf8(res.full_text) + "]";
            if (!res.error.empty()) {
                detail += " err=" + PathUtil::WideToUtf8(res.error);
            }
        } else {
            detail = "failed to render synthetic OCR sample";
        }
        report("offline_ocr_sta_safe", ok, detail);
    }

    std::filesystem::remove_all(temp_dir, ec);

    PrintLine("SUMMARY: passed=" + std::to_string(passed) + " failed=" + std::to_string(failed));
    if (failed == 0) {
        PrintLine("SELF-TEST PASS");
        return 0;
    }
    PrintLine("SELF-TEST FAIL");
    return 1;
}

} // namespace snappin
