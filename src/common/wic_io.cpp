#include "snappin/common.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>

using Microsoft::WRL::ComPtr;

namespace snappin {

namespace {

void SetErr(std::wstring* err, const std::wstring& msg) {
    if (err) *err = msg;
}

GUID ContainerGuidForFormat(WicIo::ImageFormat fmt) {
    switch (fmt) {
    case WicIo::ImageFormat::Png:  return GUID_ContainerFormatPng;
    case WicIo::ImageFormat::Jpeg: return GUID_ContainerFormatJpeg;
    case WicIo::ImageFormat::Bmp:  return GUID_ContainerFormatBmp;
    case WicIo::ImageFormat::WebP: return GUID_ContainerFormatWebp;
    case WicIo::ImageFormat::Auto:
    default:
        return GUID_ContainerFormatPng;
    }
}

bool CreateWicFactory(ComPtr<IWICImagingFactory>& factory, std::wstring* err) {
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        SetErr(err, L"初始化图像组件失败。");
        return false;
    }
    return true;
}

// Convert premultiplied BGRA (32bppPBGRA) to straight BGRA (32bppBGRA) for lossless PNG fidelity.
void PremultipliedToStraightBgra(const BgraImage& src, std::vector<uint8_t>& out_buf) {
    const size_t row_bytes = static_cast<size_t>(src.width) * 4;
    out_buf.resize(row_bytes * static_cast<size_t>(src.height));
    for (int32_t y = 0; y < src.height; ++y) {
        const uint8_t* srow = src.ConstRowPtr(y);
        uint8_t* drow = out_buf.data() + static_cast<size_t>(y) * row_bytes;
        for (int32_t x = 0; x < src.width; ++x) {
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
}

// Convert premultiplied BGRA to 24bpp BGR composited over white (for JPEG).
void PremultipliedToBgr24WhiteBg(const BgraImage& src, std::vector<uint8_t>& out_buf, int32_t& out_stride) {
    out_stride = ((src.width * 3) + 3) & ~3;
    out_buf.assign(static_cast<size_t>(out_stride) * static_cast<size_t>(src.height), 255);
    for (int32_t y = 0; y < src.height; ++y) {
        const uint8_t* srow = src.ConstRowPtr(y);
        uint8_t* drow = out_buf.data() + static_cast<size_t>(y) * static_cast<size_t>(out_stride);
        for (int32_t x = 0; x < src.width; ++x) {
            const uint32_t b = srow[x * 4 + 0];
            const uint32_t g = srow[x * 4 + 1];
            const uint32_t r = srow[x * 4 + 2];
            const uint32_t a = srow[x * 4 + 3];
            const uint32_t inv_a = 255u - a;
            drow[x * 3 + 0] = static_cast<uint8_t>(std::min(255u, b + inv_a));
            drow[x * 3 + 1] = static_cast<uint8_t>(std::min(255u, g + inv_a));
            drow[x * 3 + 2] = static_cast<uint8_t>(std::min(255u, r + inv_a));
        }
    }
}

bool EncodeToStream(
    IWICImagingFactory* factory,
    IStream* stream,
    const BgraImage& img,
    WicIo::ImageFormat fmt,
    int quality,
    std::wstring* err) {
    if (img.empty()) {
        SetErr(err, L"无法编码空图像。");
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    HRESULT hr = factory->CreateEncoder(ContainerGuidForFormat(fmt), nullptr, &encoder);
    if (FAILED(hr)) {
        SetErr(err, L"所需的图像编码器不可用。");
        return false;
    }

    hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        SetErr(err, L"初始化图像编码流失败。");
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(&frame, &props);
    if (FAILED(hr)) {
        SetErr(err, L"创建图像编码帧失败。");
        return false;
    }

    if (fmt == WicIo::ImageFormat::Jpeg && props) {
        PROPBAG2 option{};
        option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT var{};
        VariantInit(&var);
        var.vt = VT_R4;
        var.fltVal = std::clamp(quality, 1, 100) / 100.0f;
        props->Write(1, &option, &var);
        VariantClear(&var);
    }

    hr = frame->Initialize(props.Get());
    if (FAILED(hr)) {
        SetErr(err, L"初始化图像编码帧失败。");
        return false;
    }

    hr = frame->SetSize(static_cast<UINT>(img.width), static_cast<UINT>(img.height));
    if (FAILED(hr)) {
        SetErr(err, L"设置图像尺寸失败。");
        return false;
    }

    WICPixelFormatGUID target_pf =
        (fmt == WicIo::ImageFormat::Jpeg) ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&target_pf);
    if (FAILED(hr)) {
        SetErr(err, L"设置图像像素格式失败。");
        return false;
    }

    if (fmt == WicIo::ImageFormat::Jpeg) {
        std::vector<uint8_t> bgr24;
        int32_t stride24 = 0;
        PremultipliedToBgr24WhiteBg(img, bgr24, stride24);
        ComPtr<IWICBitmap> src_bmp;
        hr = factory->CreateBitmapFromMemory(
            static_cast<UINT>(img.width),
            static_cast<UINT>(img.height),
            GUID_WICPixelFormat24bppBGR,
            static_cast<UINT>(stride24),
            static_cast<UINT>(bgr24.size()),
            bgr24.data(),
            &src_bmp);
        if (SUCCEEDED(hr)) {
            if (IsEqualGUID(target_pf, GUID_WICPixelFormat24bppBGR)) {
                hr = frame->WriteSource(src_bmp.Get(), nullptr);
            } else {
                ComPtr<IWICFormatConverter> conv;
                hr = factory->CreateFormatConverter(&conv);
                if (SUCCEEDED(hr)) {
                    hr = conv->Initialize(
                        src_bmp.Get(), target_pf, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
                }
                if (SUCCEEDED(hr)) {
                    hr = frame->WriteSource(conv.Get(), nullptr);
                }
            }
        }
    } else {
        std::vector<uint8_t> straight_bgra;
        PremultipliedToStraightBgra(img, straight_bgra);
        const UINT straight_stride = static_cast<UINT>(img.width) * 4u;
        ComPtr<IWICBitmap> src_bmp;
        hr = factory->CreateBitmapFromMemory(
            static_cast<UINT>(img.width),
            static_cast<UINT>(img.height),
            GUID_WICPixelFormat32bppBGRA,
            straight_stride,
            static_cast<UINT>(straight_bgra.size()),
            straight_bgra.data(),
            &src_bmp);
        if (SUCCEEDED(hr)) {
            if (IsEqualGUID(target_pf, GUID_WICPixelFormat32bppBGRA)) {
                hr = frame->WriteSource(src_bmp.Get(), nullptr);
            } else {
                ComPtr<IWICFormatConverter> conv;
                hr = factory->CreateFormatConverter(&conv);
                if (SUCCEEDED(hr)) {
                    hr = conv->Initialize(
                        src_bmp.Get(), target_pf, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
                }
                if (SUCCEEDED(hr)) {
                    hr = frame->WriteSource(conv.Get(), nullptr);
                }
            }
        }
    }

    if (FAILED(hr)) {
        SetErr(err, L"写入图像像素数据失败。");
        return false;
    }

    hr = frame->Commit();
    if (SUCCEEDED(hr)) {
        hr = encoder->Commit();
    }
    if (FAILED(hr)) {
        SetErr(err, L"提交图像编码输出失败。");
        return false;
    }
    return true;
}

bool DecodeFromDecoder(
    IWICImagingFactory* factory,
    IWICBitmapDecoder* decoder,
    BgraImage& out_img,
    std::wstring* err) {
    ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr)) {
        SetErr(err, L"读取图像帧失败。");
        return false;
    }

    UINT w = 0;
    UINT h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr) || w == 0 || h == 0) {
        SetErr(err, L"解码后的图像尺寸无效。");
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(&converter);
    if (FAILED(hr)) {
        SetErr(err, L"创建图像格式转换器失败。");
        return false;
    }

    hr = converter->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        SetErr(err, L"转换图像像素格式失败。");
        return false;
    }

    out_img.Allocate(static_cast<int32_t>(w), static_cast<int32_t>(h));
    hr = converter->CopyPixels(
        nullptr,
        static_cast<UINT>(out_img.stride),
        static_cast<UINT>(out_img.pixels.size()),
        out_img.pixels.data());
    if (FAILED(hr)) {
        out_img.ClearAll();
        SetErr(err, L"复制解码后的像素数据失败。");
        return false;
    }
    return true;
}

} // namespace

WicIo::ImageFormat WicIo::DetectFormatFromPath(const std::wstring& path) {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    if (ext == L".jpg" || ext == L".jpeg") return ImageFormat::Jpeg;
    if (ext == L".bmp") return ImageFormat::Bmp;
    if (ext == L".webp") return ImageFormat::WebP;
    return ImageFormat::Png;
}

bool WicIo::SaveImage(
    const BgraImage& img,
    const std::wstring& path,
    ImageFormat fmt,
    int quality,
    std::wstring* err) {
    if (path.empty()) {
        SetErr(err, L"输出路径为空。");
        return false;
    }
    const std::filesystem::path p(path);
    if (p.has_parent_path()) {
        PathUtil::EnsureDirectoryExists(p.parent_path().wstring());
    }

    const ImageFormat actual_fmt = (fmt == ImageFormat::Auto) ? DetectFormatFromPath(path) : fmt;

    ComInitGuard com(COINIT_APARTMENTTHREADED);
    ComPtr<IWICImagingFactory> factory;
    if (!CreateWicFactory(factory, err)) return false;

    ComPtr<IWICStream> stream;
    HRESULT hr = factory->CreateStream(&stream);
    if (FAILED(hr)) {
        SetErr(err, L"创建图像文件流失败。");
        return false;
    }
    hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        SetErr(err, L"无法打开输出文件进行写入。");
        return false;
    }

    return EncodeToStream(factory.Get(), stream.Get(), img, actual_fmt, quality, err);
}

bool WicIo::EncodeToBytes(
    const BgraImage& img,
    ImageFormat fmt,
    std::vector<uint8_t>& out_bytes,
    int quality,
    std::wstring* err) {
    out_bytes.clear();
    const ImageFormat actual_fmt = (fmt == ImageFormat::Auto) ? ImageFormat::Png : fmt;

    ComInitGuard com(COINIT_APARTMENTTHREADED);
    ComPtr<IWICImagingFactory> factory;
    if (!CreateWicFactory(factory, err)) return false;

    ComPtr<IStream> stream;
    HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr)) {
        SetErr(err, L"创建内存图像流失败。");
        return false;
    }

    if (!EncodeToStream(factory.Get(), stream.Get(), img, actual_fmt, quality, err)) {
        return false;
    }

    HGLOBAL hmem = nullptr;
    hr = GetHGlobalFromStream(stream.Get(), &hmem);
    if (FAILED(hr) || !hmem) {
        SetErr(err, L"读取编码后的内存流失败。");
        return false;
    }

    STATSTG stat{};
    hr = stream->Stat(&stat, STATFLAG_NONAME);
    const size_t byte_count = SUCCEEDED(hr) ? static_cast<size_t>(stat.cbSize.QuadPart) : GlobalSize(hmem);
    GlobalLockGuard lock(hmem);
    if (!lock || byte_count == 0) {
        SetErr(err, L"编码输出为空。");
        return false;
    }
    const auto* ptr = static_cast<const uint8_t*>(lock.get());
    out_bytes.assign(ptr, ptr + byte_count);
    return true;
}

bool WicIo::LoadImage(const std::wstring& path, BgraImage& out_img, std::wstring* err) {
    out_img.ClearAll();
    if (path.empty()) {
        SetErr(err, L"输入路径为空。");
        return false;
    }

    ComInitGuard com(COINIT_APARTMENTTHREADED);
    ComPtr<IWICImagingFactory> factory;
    if (!CreateWicFactory(factory, err)) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = factory->CreateDecoderFromFilename(
        path.c_str(),
        nullptr,
        GENERIC_READ,
        WICDecodeMetadataCacheOnLoad,
        &decoder);
    if (FAILED(hr)) {
        SetErr(err, L"无法打开或解码图像文件。");
        return false;
    }

    return DecodeFromDecoder(factory.Get(), decoder.Get(), out_img, err);
}

bool WicIo::DecodeFromBytes(const uint8_t* data, size_t size, BgraImage& out_img, std::wstring* err) {
    out_img.ClearAll();
    if (!data || size == 0) {
        SetErr(err, L"输入图像数据为空。");
        return false;
    }

    ComInitGuard com(COINIT_APARTMENTTHREADED);
    ComPtr<IWICImagingFactory> factory;
    if (!CreateWicFactory(factory, err)) return false;

    ComPtr<IWICStream> stream;
    HRESULT hr = factory->CreateStream(&stream);
    if (FAILED(hr)) {
        SetErr(err, L"创建内存解码流失败。");
        return false;
    }

    hr = stream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(size));
    if (FAILED(hr)) {
        SetErr(err, L"初始化内存解码流失败。");
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(
        stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr)) {
        SetErr(err, L"无法从内存数据解码图像。");
        return false;
    }

    return DecodeFromDecoder(factory.Get(), decoder.Get(), out_img, err);
}

} // namespace snappin
