#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#include "snappin/common.h"
#include "snappin/ocr_api.h"

using Microsoft::WRL::ComPtr;

namespace {

bool RenderTextToBgra(const std::wstring& text, int32_t width, int32_t height, snappin::BgraImage& out) {
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr)) {
        std::printf("FAIL: CoCreateInstance(WIC) hr=0x%08lX\n", hr);
        return false;
    }

    ComPtr<IWICBitmap> wic_bitmap;
    hr = wic->CreateBitmap(
        static_cast<UINT>(width),
        static_cast<UINT>(height),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapCacheOnLoad,
        &wic_bitmap);
    if (FAILED(hr)) {
        std::printf("FAIL: CreateBitmap hr=0x%08lX\n", hr);
        return false;
    }

    ComPtr<ID2D1Factory> d2d_factory;
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d_factory));
    if (FAILED(hr)) {
        std::printf("FAIL: D2D1CreateFactory hr=0x%08lX\n", hr);
        return false;
    }

    D2D1_RENDER_TARGET_PROPERTIES rt_props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    ComPtr<ID2D1RenderTarget> rt;
    hr = d2d_factory->CreateWicBitmapRenderTarget(wic_bitmap.Get(), &rt_props, &rt);
    if (FAILED(hr)) {
        std::printf("FAIL: CreateWicBitmapRenderTarget hr=0x%08lX\n", hr);
        return false;
    }

    ComPtr<IDWriteFactory> dwrite;
    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwrite.GetAddressOf()));
    if (FAILED(hr)) {
        std::printf("FAIL: DWriteCreateFactory hr=0x%08lX\n", hr);
        return false;
    }

    ComPtr<IDWriteTextFormat> fmt;
    hr = dwrite->CreateTextFormat(
        L"Microsoft YaHei UI",
        nullptr,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        38.0f,
        L"zh-CN",
        &fmt);
    if (FAILED(hr)) {
        std::printf("FAIL: CreateTextFormat hr=0x%08lX\n", hr);
        return false;
    }
    fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    ComPtr<ID2D1SolidColorBrush> black;
    hr = rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::Black), &black);
    if (FAILED(hr)) {
        std::printf("FAIL: CreateSolidColorBrush hr=0x%08lX\n", hr);
        return false;
    }

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(D2D1::ColorF::White));
    const D2D1_RECT_F layout_rect = D2D1::RectF(
        24.0f, 24.0f, static_cast<float>(width - 24), static_cast<float>(height - 24));
    rt->DrawText(
        text.c_str(),
        static_cast<UINT32>(text.size()),
        fmt.Get(),
        layout_rect,
        black.Get());
    hr = rt->EndDraw();
    if (FAILED(hr)) {
        std::printf("FAIL: EndDraw hr=0x%08lX\n", hr);
        return false;
    }

    out.Allocate(width, height);
    WICRect copy_rect{0, 0, width, height};
    hr = wic_bitmap->CopyPixels(
        &copy_rect,
        static_cast<UINT>(out.stride),
        static_cast<UINT>(out.pixels.size()),
        out.pixels.data());
    if (FAILED(hr)) {
        std::printf("FAIL: CopyPixels hr=0x%08lX\n", hr);
        return false;
    }
    return true;
}

// Generates a valid Version 1-L, Mask 0 QR code matrix encoding a short byte-mode string (<= 17 bytes).
snappin::BgraImage GenerateVersion1QrImage(const std::string& payload, int module_px = 8, int quiet = 4) {
    constexpr int kDim = 21;
    std::vector<uint8_t> mat(kDim * kDim, 0);
    std::vector<uint8_t> func(kDim * kDim, 0);

    auto set_func = [&](int r, int c, uint8_t dark) {
        if (r >= 0 && c >= 0 && r < kDim && c < kDim) {
            mat[static_cast<size_t>(r) * kDim + static_cast<size_t>(c)] = dark;
            func[static_cast<size_t>(r) * kDim + static_cast<size_t>(c)] = 1;
        }
    };

    auto draw_finder = [&](int top, int left) {
        for (int dr = -1; dr <= 7; ++dr) {
            for (int dc = -1; dc <= 7; ++dc) {
                const int r = top + dr;
                const int c = left + dc;
                if (r < 0 || c < 0 || r >= kDim || c >= kDim) continue;
                bool dark = false;
                if (dr >= 0 && dr <= 6 && dc >= 0 && dc <= 6) {
                    const bool outer = (dr == 0 || dr == 6 || dc == 0 || dc == 6);
                    const bool inner = (dr >= 2 && dr <= 4 && dc >= 2 && dc <= 4);
                    dark = outer || inner;
                }
                set_func(r, c, dark ? 1 : 0);
            }
        }
    };

    draw_finder(0, 0);
    draw_finder(0, kDim - 7);
    draw_finder(kDim - 7, 0);

    for (int i = 8; i < kDim - 8; ++i) {
        set_func(6, i, (i % 2 == 0) ? 1 : 0);
        set_func(i, 6, (i % 2 == 0) ? 1 : 0);
    }
    set_func(13, 8, 1); // Dark module

    // Reserve format info bits and write Version 1-L, Mask 0 format string (0x77C4).
    const uint32_t fmt = 0x77C4;
    auto fmt_bit = [&](int idx) -> uint8_t { return static_cast<uint8_t>((fmt >> (14 - idx)) & 1U); };
    for (int i = 0; i <= 5; ++i) set_func(8, i, fmt_bit(i));
    set_func(8, 7, fmt_bit(6));
    set_func(8, 8, fmt_bit(7));
    set_func(7, 8, fmt_bit(8));
    for (int i = 0; i <= 5; ++i) set_func(5 - i, 8, fmt_bit(9 + i));

    for (int i = 0; i <= 6; ++i) set_func(kDim - 1 - i, 8, fmt_bit(i));
    for (int i = 0; i <= 7; ++i) set_func(8, kDim - 8 + i, fmt_bit(7 + i));

    // Build data bitstream: Byte mode (0100), 8-bit length, payload, terminator, padding.
    std::vector<uint8_t> bits;
    auto push_bits = [&](uint32_t val, int n) {
        for (int i = n - 1; i >= 0; --i) {
            bits.push_back(static_cast<uint8_t>((val >> i) & 1U));
        }
    };
    push_bits(0b0100, 4);
    push_bits(static_cast<uint32_t>(payload.size()), 8);
    for (unsigned char ch : payload) {
        push_bits(ch, 8);
    }
    for (int i = 0; i < 4 && bits.size() < 19 * 8; ++i) {
        bits.push_back(0);
    }
    while (bits.size() % 8 != 0) {
        bits.push_back(0);
    }

    std::vector<uint8_t> cw(19, 0);
    for (size_t i = 0; i < bits.size() && i < 19 * 8; ++i) {
        if (bits[i]) cw[i >> 3] |= static_cast<uint8_t>(1U << (7 - (i & 7)));
    }
    static constexpr uint8_t kPad[2] = {0xEC, 0x11};
    size_t byte_pos = bits.size() / 8;
    for (size_t p = 0; byte_pos < 19; ++byte_pos, ++p) {
        cw[byte_pos] = kPad[p & 1];
    }

    // Compute 7 Reed-Solomon EC bytes over GF(256), poly 0x11D.
    uint8_t exp_t[512] = {};
    uint8_t log_t[256] = {};
    int x = 1;
    for (int i = 0; i < 255; ++i) {
        exp_t[i] = static_cast<uint8_t>(x);
        log_t[x] = static_cast<uint8_t>(i);
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
    }
    for (int i = 255; i < 512; ++i) exp_t[i] = exp_t[i - 255];
    auto gf_mul = [&](uint8_t a, uint8_t b) -> uint8_t {
        if (a == 0 || b == 0) return 0;
        return exp_t[static_cast<int>(log_t[a]) + static_cast<int>(log_t[b])];
    };

    std::vector<uint8_t> gen = {1};
    for (int i = 0; i < 7; ++i) {
        std::vector<uint8_t> next(gen.size() + 1, 0);
        for (size_t j = 0; j < gen.size(); ++j) {
            next[j] ^= gen[j];
            next[j + 1] ^= gf_mul(gen[j], exp_t[i]);
        }
        gen = std::move(next);
    }

    std::vector<uint8_t> ec(7, 0);
    for (uint8_t byte : cw) {
        const uint8_t factor = static_cast<uint8_t>(byte ^ ec[0]);
        ec.erase(ec.begin());
        ec.push_back(0);
        for (size_t i = 0; i < 7; ++i) {
            ec[i] ^= gf_mul(gen[i + 1], factor);
        }
    }
    cw.insert(cw.end(), ec.begin(), ec.end());

    // Place data + EC bits in zigzag order with Mask 0 ((r + c) % 2 == 0).
    size_t bit_idx = 0;
    bool going_up = true;
    for (int col = kDim - 1; col > 0; col -= 2) {
        if (col == 6) col = 5;
        for (int step = 0; step < kDim; ++step) {
            const int row = going_up ? (kDim - 1 - step) : step;
            for (int off = 0; off < 2; ++off) {
                const int c = col - off;
                const size_t pos = static_cast<size_t>(row) * kDim + static_cast<size_t>(c);
                if (func[pos]) continue;
                uint8_t bit = 0;
                if (bit_idx < cw.size() * 8) {
                    bit = static_cast<uint8_t>((cw[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1U);
                    ++bit_idx;
                }
                if (((row + c) % 2) == 0) bit ^= 1U;
                mat[pos] = bit;
            }
        }
        going_up = !going_up;
    }

    const int total_modules = kDim + quiet * 2;
    const int size_px = total_modules * module_px;
    snappin::BgraImage img;
    img.Allocate(size_px, size_px);
    img.Fill(255, 255, 255, 255);

    for (int r = 0; r < kDim; ++r) {
        for (int c = 0; c < kDim; ++c) {
            if (mat[static_cast<size_t>(r) * kDim + static_cast<size_t>(c)] == 0) continue;
            const int x0 = (c + quiet) * module_px;
            const int y0 = (r + quiet) * module_px;
            for (int dy = 0; dy < module_px; ++dy) {
                uint8_t* row = img.RowPtr(y0 + dy);
                for (int dx = 0; dx < module_px; ++dx) {
                    const int px = (x0 + dx) * 4;
                    row[px + 0] = 0;
                    row[px + 1] = 0;
                    row[px + 2] = 0;
                    row[px + 3] = 255;
                }
            }
        }
    }
    return img;
}

} // namespace

int main() {
    // Deliberately initialize the calling thread as STA (UI thread mode)
    // to prove OfflineOcrEngine isolates all WinRT .get() calls on an MTA worker thread.
    snappin::ComInitGuard sta(COINIT_APARTMENTTHREADED);
    if (!sta.initialized()) {
        std::printf("FAIL: STA CoInitializeEx failed hr=0x%08lX\n", sta.hr());
        return 1;
    }

    // 1. Check available languages and engine availability.
    const auto langs = snappin::OfflineOcrEngine::GetAvailableLanguages();
    std::printf("Available OCR languages (%zu):", langs.size());
    for (const auto& l : langs) {
        std::printf(" %s", snappin::PathUtil::WideToUtf8(l).c_str());
    }
    std::printf("\n");

    snappin::OfflineOcrEngine engine;
    std::wstring selected_lang;
    if (!engine.IsAvailable(&selected_lang)) {
        std::printf("FAIL: OfflineOcrEngine::IsAvailable() returned false\n");
        return 1;
    }
    std::printf("Selected OCR language: %s\n", snappin::PathUtil::WideToUtf8(selected_lang).c_str());

    // 2. Render test text via DirectWrite onto white BgraImage.
    snappin::BgraImage img;
    const std::wstring sample = L"SnapPin 截图测试 12345";
    if (!RenderTextToBgra(sample, 760, 160, img)) {
        return 1;
    }

    // 3. Run RecognizeSync from STA thread.
    const snappin::OcrResult res = engine.RecognizeSync(img, L"zh-Hans-CN");
    const std::string utf8_text = snappin::PathUtil::WideToUtf8(res.full_text);
    const std::string utf8_err = snappin::PathUtil::WideToUtf8(res.error);
    std::printf("OCR success=%d lang=%s lines=%zu text=[%s] err=[%s]\n",
                res.success ? 1 : 0,
                snappin::PathUtil::WideToUtf8(res.language_tag).c_str(),
                res.lines.size(),
                utf8_text.c_str(),
                utf8_err.c_str());

    if (!res.success) {
        std::printf("FAIL: OCR RecognizeSync failed: %s\n", utf8_err.c_str());
        return 1;
    }
    if (res.full_text.find(L"SnapPin") == std::wstring::npos ||
        res.full_text.find(L"截图测试") == std::wstring::npos ||
        res.full_text.find(L"12345") == std::wstring::npos) {
        std::printf("FAIL: OCR text missing expected tokens. Got: [%s]\n", utf8_text.c_str());
        return 1;
    }

    if (res.lines.empty()) {
        std::printf("FAIL: OCR returned empty lines\n");
        return 1;
    }

    size_t total_words = 0;
    const float w_max = static_cast<float>(img.width);
    const float h_max = static_cast<float>(img.height);
    for (const auto& line : res.lines) {
        if (line.x < 0.0f || line.y < 0.0f ||
            line.x + line.width > w_max + 0.5f ||
            line.y + line.height > h_max + 0.5f) {
            std::printf("FAIL: OcrLine box out of bounds\n");
            return 1;
        }
        for (const auto& wb : line.words) {
            ++total_words;
            if (wb.x < 0.0f || wb.y < 0.0f || wb.width < 0.0f || wb.height < 0.0f ||
                wb.x + wb.width > w_max + 0.5f ||
                wb.y + wb.height > h_max + 0.5f) {
                std::printf("FAIL: OcrWordBox out of bounds\n");
                return 1;
            }
        }
    }
    if (total_words == 0) {
        std::printf("FAIL: OCR returned 0 word boxes\n");
        return 1;
    }
    std::printf("OCR bounding boxes verified: %zu line(s), %zu word(s)\n",
                res.lines.size(), total_words);

    // 4. Verify RecognizeAsync from STA thread.
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    snappin::OcrResult async_res;
    engine.RecognizeAsync(img, [&](snappin::OcrResult r) {
        std::lock_guard<std::mutex> lock(mu);
        async_res = std::move(r);
        done = true;
        cv.notify_one();
    });
    {
        std::unique_lock<std::mutex> lock(mu);
        if (!cv.wait_for(lock, std::chrono::seconds(15), [&]() { return done; })) {
            std::printf("FAIL: RecognizeAsync timed out\n");
            return 1;
        }
    }
    if (!async_res.success || async_res.full_text.find(L"SnapPin") == std::wstring::npos) {
        std::printf("FAIL: RecognizeAsync failed or missing text\n");
        return 1;
    }

    // 5. Verify empty image handling.
    snappin::BgraImage empty_img;
    const snappin::OcrResult empty_res = engine.RecognizeSync(empty_img);
    if (empty_res.success) {
        std::printf("FAIL: Empty image should not report success\n");
        return 1;
    }

    // 6. Verify QrDecoder on blank/non-QR image returns safely.
    snappin::BgraImage blank;
    blank.Allocate(256, 256);
    blank.Fill(255, 255, 255, 255);
    const snappin::QrResult blank_qr = snappin::QrDecoder::Decode(blank);
    if (blank_qr.found) {
        std::printf("FAIL: QrDecoder falsely detected QR on blank image\n");
        return 1;
    }
    const snappin::QrResult text_qr = snappin::QrDecoder::Decode(img);
    if (text_qr.found) {
        std::printf("FAIL: QrDecoder falsely detected QR on text image\n");
        return 1;
    }

    // 7. Verify QrDecoder on a valid synthetic Version 1 QR code.
    const snappin::BgraImage qr_img = GenerateVersion1QrImage("SnapPinQR123");
    const snappin::QrResult valid_qr = snappin::QrDecoder::Decode(qr_img);
    std::printf("QR synthetic test: found=%d text=[%s] format=[%s] err=[%s]\n",
                valid_qr.found ? 1 : 0,
                snappin::PathUtil::WideToUtf8(valid_qr.text).c_str(),
                snappin::PathUtil::WideToUtf8(valid_qr.format).c_str(),
                snappin::PathUtil::WideToUtf8(valid_qr.error).c_str());
    if (!valid_qr.found || valid_qr.text != L"SnapPinQR123") {
        std::printf("FAIL: QrDecoder failed to decode synthetic Version 1 QR\n");
        return 1;
    }

    std::printf("PASS\n");
    return 0;
}
