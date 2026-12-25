#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "snappin/common.h"
#include "snappin/recorder_api.h"

using Microsoft::WRL::ComPtr;
using snappin::BgraImage;
using snappin::ComInitGuard;
using snappin::GifEncoder;
using snappin::Mp4Encoder;

namespace {

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            return false;                                                          \
        }                                                                          \
    } while (0)

BgraImage MakeAnimatedFrame(int32_t w, int32_t h, int frame_idx) {
    BgraImage img;
    img.Allocate(w, h);

    // Smooth gradient background so 256-color quantization is genuinely exercised.
    for (int32_t y = 0; y < h; ++y) {
        uint8_t* row = img.RowPtr(y);
        const uint8_t g = static_cast<uint8_t>((y * 180) / std::max(1, h - 1));
        for (int32_t x = 0; x < w; ++x) {
            const uint8_t r = static_cast<uint8_t>((x * 200) / std::max(1, w - 1));
            const uint8_t b = static_cast<uint8_t>(60 + ((x + y) * 140) / std::max(1, w + h - 2));
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }

    // Moving bright circle.
    const int cx = 36 + (frame_idx * 10) % std::max(1, w - 72);
    const int cy = 36 + static_cast<int>(std::sin(frame_idx * 0.5) * (h * 0.22)) + h / 3;
    const int radius = 22;
    const int r2 = radius * radius;
    for (int y = std::max(0, cy - radius); y < std::min(h, cy + radius + 1); ++y) {
        uint8_t* row = img.RowPtr(y);
        const int dy = y - cy;
        for (int x = std::max(0, cx - radius); x < std::min(w, cx + radius + 1); ++x) {
            const int dx = x - cx;
            if (dx * dx + dy * dy <= r2) {
                row[x * 4 + 0] = 68;
                row[x * 4 + 1] = static_cast<uint8_t>(80 + (frame_idx * 11) % 160);
                row[x * 4 + 2] = 245;
                row[x * 4 + 3] = 255;
            }
        }
    }

    // Moving crisp rectangle to test dirty-rect subframes cleanly.
    const int rx0 = 20 + frame_idx * 7;
    const int ry0 = h - 46;
    for (int y = std::max(0, ry0); y < std::min(h, ry0 + 26); ++y) {
        uint8_t* row = img.RowPtr(y);
        for (int x = std::max(0, rx0); x < std::min(w, rx0 + 40); ++x) {
            row[x * 4 + 0] = 250;
            row[x * 4 + 1] = 240;
            row[x * 4 + 2] = 30;
            row[x * 4 + 3] = 255;
        }
    }
    return img;
}

std::vector<uint8_t> ReadAllBytes(const std::wstring& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    ifs.seekg(0, std::ios::end);
    const std::streamoff sz = ifs.tellg();
    if (sz <= 0) return {};
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(buf.data()), sz);
    return buf;
}

bool ContainsBytes(const std::vector<uint8_t>& hay, const char* needle) {
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || hay.size() < nlen) return false;
    auto it = std::search(hay.begin(), hay.end(), needle, needle + nlen);
    return it != hay.end();
}

bool DecodeWicFramePixels(
    IWICImagingFactory* factory,
    IWICBitmapDecoder* decoder,
    UINT index,
    UINT& out_w,
    UINT& out_h,
    std::vector<uint8_t>& out_bgra) {
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(index, &frame))) return false;
    if (FAILED(frame->GetSize(&out_w, &out_h))) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return false;
    }

    out_bgra.resize(static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 4);
    const HRESULT hr = conv->CopyPixels(
        nullptr,
        out_w * 4,
        static_cast<UINT>(out_bgra.size()),
        out_bgra.data());
    return SUCCEEDED(hr);
}

bool TestGifEncoder() {
    const std::filesystem::path gif_path = std::filesystem::temp_directory_path() / L"snappin_test_anim.gif";
    std::error_code ec;
    std::filesystem::remove(gif_path, ec);

    GifEncoder enc;
    std::wstring err;
    const int32_t w = 220;
    const int32_t h = 160;
    CHECK(enc.Open(gif_path.wstring(), w, h, 0, &err), "GifEncoder::Open failed");
    CHECK(enc.IsOpen(), "GifEncoder should report open");

    // 15 frames including 2 identical consecutive frames to verify deduplication & delay merging.
    for (int i = 0; i < 15; ++i) {
        const int anim_idx = (i == 5 || i == 6) ? 4 : i;
        BgraImage frame = MakeAnimatedFrame(w, h, anim_idx);
        CHECK(enc.AddFrame(frame, 67, &err), "GifEncoder::AddFrame failed");
    }
    CHECK(enc.Close(&err), "GifEncoder::Close failed");
    CHECK(!enc.IsOpen(), "GifEncoder should report closed");
    CHECK(enc.MergedDuplicateCount() >= 2, "Expected duplicate frames to be merged");

    CHECK(std::filesystem::exists(gif_path, ec), "GIF file does not exist");
    const auto bytes = ReadAllBytes(gif_path.wstring());
    CHECK(bytes.size() > 1024, "GIF file size must be > 1 KB");
    CHECK(bytes.size() >= 6 && std::memcmp(bytes.data(), "GIF89a", 6) == 0, "GIF must start with GIF89a");
    CHECK(ContainsBytes(bytes, "NETSCAPE2.0"), "GIF must contain NETSCAPE2.0 looping extension");

    // Decode with WIC and verify multiple frames and actual pixel motion across frames.
    ComInitGuard com(COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    CHECK(SUCCEEDED(hr), "Failed creating WIC factory");

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(
        gif_path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
    CHECK(SUCCEEDED(hr), "WIC failed to decode generated GIF");

    UINT frame_count = 0;
    hr = decoder->GetFrameCount(&frame_count);
    CHECK(SUCCEEDED(hr) && frame_count >= 2, "WIC decoded frame count must be >= 2");

    UINT w0 = 0, h0 = 0, w1 = 0, h1 = 0;
    std::vector<uint8_t> p0, p1;
    CHECK(DecodeWicFramePixels(factory.Get(), decoder.Get(), 0, w0, h0, p0), "Failed decoding GIF frame 0");
    CHECK(DecodeWicFramePixels(factory.Get(), decoder.Get(), frame_count - 1, w1, h1, p1), "Failed decoding last GIF frame");
    CHECK(w0 == static_cast<UINT>(w) && h0 == static_cast<UINT>(h), "Decoded GIF frame 0 dimensions mismatch");

    // For dirty-rect subframes, WIC returns the subframe pixels; verify non-empty diff or smaller subframe rect.
    bool pixels_changed = (w0 != w1 || h0 != h1);
    if (!pixels_changed && p0.size() == p1.size()) {
        size_t diff_bytes = 0;
        for (size_t i = 0; i < p0.size(); ++i) {
            if (p0[i] != p1[i]) ++diff_bytes;
        }
        pixels_changed = (diff_bytes > 100);
    }
    CHECK(pixels_changed, "Expected pixel differences across GIF frames");

    std::printf("GIF OK: size=%zu bytes, wic_frames=%u, merged_dups=%u\n",
                bytes.size(), frame_count, enc.MergedDuplicateCount());
    std::filesystem::remove(gif_path, ec);
    return true;
}

bool TestMp4Encoder() {
    CHECK(Mp4Encoder::AlignDimension(1) == 16, "AlignDimension(1) must be 16");
    CHECK(Mp4Encoder::AlignDimension(15) == 16, "AlignDimension(15) must be 16");
    CHECK(Mp4Encoder::AlignDimension(16) == 16, "AlignDimension(16) must be 16");
    CHECK(Mp4Encoder::AlignDimension(321) == 322, "AlignDimension(321) must be 322");
    CHECK(Mp4Encoder::AlignDimension(243) == 244, "AlignDimension(243) must be 244");

    const std::filesystem::path mp4_path = std::filesystem::temp_directory_path() / L"snappin_test_anim.mp4";
    std::error_code ec;
    std::filesystem::remove(mp4_path, ec);

    Mp4Encoder enc;
    std::wstring err;
    // Deliberately pass odd dimensions (321x243) to verify even alignment!
    const int32_t w = 321;
    const int32_t h = 243;
    const int32_t fps = 15;
    CHECK(enc.Open(mp4_path.wstring(), w, h, fps, 2000000, &err), "Mp4Encoder::Open failed");
    CHECK(enc.EncodedWidth() == 322 && enc.EncodedHeight() == 244, "Mp4Encoder must align 321x243 -> 322x244");

    const uint64_t dur = 10000000ULL / static_cast<uint64_t>(fps);
    for (int i = 0; i < 15; ++i) {
        BgraImage frame = MakeAnimatedFrame(w, h, i);
        CHECK(enc.AddFrame(frame, static_cast<uint64_t>(i) * dur, dur, &err), "Mp4Encoder::AddFrame failed");
    }
    CHECK(enc.FrameCount() == 15, "Mp4Encoder frame count should be 15");
    CHECK(enc.Close(&err), "Mp4Encoder::Close failed");

    CHECK(std::filesystem::exists(mp4_path, ec), "MP4 file does not exist");
    const auto bytes = ReadAllBytes(mp4_path.wstring());
    CHECK(bytes.size() > 1024, "MP4 file size must be > 1 KB");
    CHECK(bytes.size() >= 8 && std::memcmp(bytes.data() + 4, "ftyp", 4) == 0, "MP4 must contain ftyp box header");

    std::printf("MP4 OK: size=%zu bytes, aligned=%dx%d, frames=%u\n",
                bytes.size(), enc.EncodedWidth(), enc.EncodedHeight(), enc.FrameCount());
    std::filesystem::remove(mp4_path, ec);
    return true;
}

bool TestCountdownLifecycle() {
    ComInitGuard com(COINIT_APARTMENTTHREADED);
    snappin::RecorderOverlayController overlay;
    snappin::RecordOptions opts;
    opts.region = {100, 100, 320, 260};
    opts.fps = 15;
    opts.format = snappin::RecordFormat::Gif;

    CHECK(overlay.StartRegion(nullptr, opts), "StartRegion should enter 3s countdown");
    CHECK(overlay.IsActive(), "Overlay should be active during countdown");
    CHECK(FindWindowW(L"SnapPinRecorderCountdownWnd", nullptr) != nullptr,
          "Countdown overlay window should exist inside recording region");

    overlay.Cancel();
    CHECK(!overlay.IsActive(), "Overlay should be inactive after Cancel");
    CHECK(FindWindowW(L"SnapPinRecorderCountdownWnd", nullptr) == nullptr,
          "Countdown overlay window should be destroyed after Cancel");
    std::printf("COUNTDOWN OK: lifecycle verified\n");
    return true;
}

} // namespace

int main() {
    if (!TestGifEncoder()) return 1;
    if (!TestMp4Encoder()) return 1;
    if (!TestCountdownLifecycle()) return 1;
    std::printf("PASS\n");
    return 0;
}
