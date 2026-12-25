#include "snappin/recorder_api.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

#include "snappin/common.h"

namespace snappin {

namespace {

using Microsoft::WRL::ComPtr;

class MfSessionGuard {
public:
    MfSessionGuard() noexcept = default;
    ~MfSessionGuard() noexcept { Shutdown(); }

    MfSessionGuard(const MfSessionGuard&) = delete;
    MfSessionGuard& operator=(const MfSessionGuard&) = delete;

    bool Startup() noexcept {
        if (started_) return true;
        const HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (SUCCEEDED(hr)) {
            started_ = true;
            return true;
        }
        return false;
    }

    void Shutdown() noexcept {
        if (started_) {
            MFShutdown();
            started_ = false;
        }
    }

private:
    bool started_ = false;
};

std::wstring FormatHr(const wchar_t* prefix, HRESULT hr) {
    wchar_t buf[128]{};
    swprintf_s(buf, L"%s (HRESULT=0x%08X)", prefix, static_cast<unsigned int>(hr));
    return buf;
}

} // namespace

struct Mp4Encoder::Impl {
    ComInitGuard com_guard{COINIT_MULTITHREADED};
    MfSessionGuard mf_guard;
    ComPtr<IMFSinkWriter> writer;
    DWORD stream_index = 0;
    int32_t encoded_width = 0;
    int32_t encoded_height = 0;
    int32_t fps = 15;
    uint32_t frame_count = 0;
    bool open = false;
    bool has_last_ts = false;
    uint64_t last_ts_100ns = 0;
};

Mp4Encoder::Mp4Encoder() : impl_(std::make_unique<Impl>()) {}

Mp4Encoder::~Mp4Encoder() {
    if (impl_ && impl_->open) {
        Close(nullptr);
    }
}

bool Mp4Encoder::Open(
    const std::wstring& path,
    int32_t width,
    int32_t height,
    int32_t fps,
    int32_t bitrate,
    std::wstring* err) {
    if (impl_->open) {
        Close(nullptr);
    }
    if (path.empty() || width <= 0 || height <= 0) {
        if (err) *err = L"Invalid MP4 output path or dimensions.";
        return false;
    }
    if (!impl_->com_guard.initialized()) {
        if (err) *err = FormatHr(L"COM initialization failed", impl_->com_guard.hr());
        return false;
    }
    if (!impl_->mf_guard.Startup()) {
        if (err) *err = L"MFStartup failed.";
        return false;
    }

    // CRITICAL: Media Foundation H.264 encoder requires even width and height >= 16.
    const int32_t enc_w = AlignDimension(width);
    const int32_t enc_h = AlignDimension(height);
    const int32_t safe_fps = std::clamp(fps, 1, 120);
    const int32_t safe_bitrate = std::max(100000, bitrate);

    ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 2);
    if (FAILED(hr)) {
        impl_->mf_guard.Shutdown();
        if (err) *err = FormatHr(L"MFCreateAttributes failed", hr);
        return false;
    }
    attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);

    ComPtr<IMFSinkWriter> writer;
    hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs.Get(), &writer);
    if (FAILED(hr)) {
        impl_->mf_guard.Shutdown();
        if (err) *err = FormatHr(L"MFCreateSinkWriterFromURL failed", hr);
        return false;
    }

    ComPtr<IMFMediaType> out_type;
    hr = MFCreateMediaType(&out_type);
    if (SUCCEEDED(hr)) hr = out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    if (SUCCEEDED(hr)) hr = out_type->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(safe_bitrate));
    if (SUCCEEDED(hr)) hr = out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(enc_w), static_cast<UINT32>(enc_h));
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(safe_fps), 1);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(out_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    DWORD stream_idx = 0;
    if (SUCCEEDED(hr)) {
        hr = writer->AddStream(out_type.Get(), &stream_idx);
    }
    if (FAILED(hr)) {
        impl_->mf_guard.Shutdown();
        if (err) *err = FormatHr(L"Failed configuring H.264 output stream", hr);
        return false;
    }

    ComPtr<IMFMediaType> in_type;
    hr = MFCreateMediaType(&in_type);
    if (SUCCEEDED(hr)) hr = in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (SUCCEEDED(hr)) hr = in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    // Positive default stride explicitly marks RGB32 input buffers as top-down (row 0 = top).
    if (SUCCEEDED(hr)) hr = in_type->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(enc_w * 4));
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(in_type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(enc_w), static_cast<UINT32>(enc_h));
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(in_type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(safe_fps), 1);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(in_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    if (SUCCEEDED(hr)) {
        hr = writer->SetInputMediaType(stream_idx, in_type.Get(), nullptr);
    }
    if (FAILED(hr)) {
        impl_->mf_guard.Shutdown();
        if (err) *err = FormatHr(L"SetInputMediaType (RGB32->H264) failed", hr);
        return false;
    }

    hr = writer->BeginWriting();
    if (FAILED(hr)) {
        impl_->mf_guard.Shutdown();
        if (err) *err = FormatHr(L"BeginWriting failed", hr);
        return false;
    }

    impl_->writer = std::move(writer);
    impl_->stream_index = stream_idx;
    impl_->encoded_width = enc_w;
    impl_->encoded_height = enc_h;
    impl_->fps = safe_fps;
    impl_->frame_count = 0;
    impl_->has_last_ts = false;
    impl_->last_ts_100ns = 0;
    impl_->open = true;
    return true;
}

bool Mp4Encoder::AddFrame(
    const BgraImage& frame,
    uint64_t timestamp_100ns,
    uint64_t duration_100ns,
    std::wstring* err) {
    if (!impl_->open || !impl_->writer) {
        if (err) *err = L"MP4 encoder is not open.";
        return false;
    }
    if (frame.empty()) {
        if (err) *err = L"Cannot encode empty frame.";
        return false;
    }

    const LONG dst_stride = static_cast<LONG>(impl_->encoded_width * 4);
    const DWORD buf_size = static_cast<DWORD>(dst_stride) * static_cast<DWORD>(impl_->encoded_height);

    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = MFCreateMemoryBuffer(buf_size, &buffer);
    if (FAILED(hr)) {
        if (err) *err = FormatHr(L"MFCreateMemoryBuffer failed", hr);
        return false;
    }

    BYTE* dst_data = nullptr;
    hr = buffer->Lock(&dst_data, nullptr, nullptr);
    if (FAILED(hr)) {
        if (err) *err = FormatHr(L"IMFMediaBuffer::Lock failed", hr);
        return false;
    }

    const int32_t copy_w = std::min(frame.width, impl_->encoded_width);
    const int32_t copy_h = std::min(frame.height, impl_->encoded_height);
    const size_t copy_bytes = static_cast<size_t>(copy_w) * 4;

    for (int32_t y = 0; y < copy_h; ++y) {
        const uint8_t* src_row = frame.ConstRowPtr(y);
        BYTE* dst_row = dst_data + static_cast<size_t>(y) * static_cast<size_t>(dst_stride);
        std::memcpy(dst_row, src_row, copy_bytes);
        // Replicate rightmost pixel into any 1-pixel alignment padding column.
        if (copy_w < impl_->encoded_width && copy_w > 0) {
            const uint8_t* edge = src_row + static_cast<size_t>(copy_w - 1) * 4;
            for (int32_t x = copy_w; x < impl_->encoded_width; ++x) {
                std::memcpy(dst_row + static_cast<size_t>(x) * 4, edge, 4);
            }
        }
    }
    // Replicate bottom row into any 1-pixel alignment padding row.
    if (copy_h < impl_->encoded_height && copy_h > 0) {
        const BYTE* last_row = dst_data + static_cast<size_t>(copy_h - 1) * static_cast<size_t>(dst_stride);
        for (int32_t y = copy_h; y < impl_->encoded_height; ++y) {
            std::memcpy(dst_data + static_cast<size_t>(y) * static_cast<size_t>(dst_stride), last_row, static_cast<size_t>(dst_stride));
        }
    }

    buffer->Unlock();
    buffer->SetCurrentLength(buf_size);

    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());

    uint64_t ts = timestamp_100ns;
    const uint64_t dur = duration_100ns > 0 ? duration_100ns : (10000000ULL / static_cast<uint64_t>(impl_->fps));
    if (impl_->has_last_ts && ts <= impl_->last_ts_100ns) {
        ts = impl_->last_ts_100ns + dur;
    }

    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(static_cast<LONGLONG>(ts));
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(static_cast<LONGLONG>(dur));
    if (SUCCEEDED(hr)) hr = impl_->writer->WriteSample(impl_->stream_index, sample.Get());

    if (FAILED(hr)) {
        if (err) *err = FormatHr(L"WriteSample failed", hr);
        return false;
    }

    impl_->last_ts_100ns = ts;
    impl_->has_last_ts = true;
    ++impl_->frame_count;
    return true;
}

bool Mp4Encoder::Close(std::wstring* err) {
    if (!impl_->open) {
        return true;
    }
    bool ok = true;
    if (impl_->writer) {
        const HRESULT hr = impl_->writer->Finalize();
        if (FAILED(hr)) {
            if (err) *err = FormatHr(L"IMFSinkWriter::Finalize failed", hr);
            ok = false;
        }
        impl_->writer.Reset();
    }
    impl_->mf_guard.Shutdown();
    impl_->open = false;
    return ok;
}

bool Mp4Encoder::IsOpen() const {
    return impl_->open;
}

int32_t Mp4Encoder::EncodedWidth() const {
    return impl_->encoded_width;
}

int32_t Mp4Encoder::EncodedHeight() const {
    return impl_->encoded_height;
}

uint32_t Mp4Encoder::FrameCount() const {
    return impl_->frame_count;
}

} // namespace snappin
