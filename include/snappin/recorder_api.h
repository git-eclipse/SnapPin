#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "snappin/types.h"

namespace snappin {

enum class RecordFormat {
    Gif = 0,
    Mp4
};

struct RecordOptions {
    RectI region; // Physical virtual screen coordinates.
    int32_t fps = 15; // Typical: 10 / 15 / 24
    RecordFormat format = RecordFormat::Gif;
    bool capture_cursor = true;
    bool show_key_click_indicator = true;
    int32_t max_duration_sec = 300;
    std::wstring output_path;
    int32_t mp4_bitrate = 4000000;
};

// Native GIF89a encoder: frame dedup + delay merge, 256-color quantization,
// dirty-rect subframes, and LZW compression (zero FFmpeg/external dependencies).
class GifEncoder {
public:
    GifEncoder();
    ~GifEncoder();

    GifEncoder(const GifEncoder&) = delete;
    GifEncoder& operator=(const GifEncoder&) = delete;

    bool Open(
        const std::wstring& path,
        int32_t width,
        int32_t height,
        uint16_t loop_count = 0,
        std::wstring* err = nullptr);

    bool AddFrame(
        const BgraImage& frame,
        uint32_t delay_ms,
        std::wstring* err = nullptr);

    bool Close(std::wstring* err = nullptr);

    bool IsOpen() const;
    uint32_t FrameCount() const;
    uint32_t MergedDuplicateCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Native Media Foundation H.264 MP4 encoder via IMFSinkWriter.
// CRITICAL: Media Foundation H.264 REQUIRES even width and height >= 16.
class Mp4Encoder {
public:
    Mp4Encoder();
    ~Mp4Encoder();

    Mp4Encoder(const Mp4Encoder&) = delete;
    Mp4Encoder& operator=(const Mp4Encoder&) = delete;

    static int32_t AlignDimension(int32_t dim) noexcept {
        if (dim < 16) return 16;
        return (dim + 1) & ~1;
    }

    bool Open(
        const std::wstring& path,
        int32_t width,
        int32_t height,
        int32_t fps = 15,
        int32_t bitrate = 4000000,
        std::wstring* err = nullptr);

    bool AddFrame(
        const BgraImage& frame,
        uint64_t timestamp_100ns,
        uint64_t duration_100ns,
        std::wstring* err = nullptr);

    bool Close(std::wstring* err = nullptr);

    bool IsOpen() const;
    int32_t EncodedWidth() const;
    int32_t EncodedHeight() const;
    uint32_t FrameCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

enum class RecorderState {
    Idle = 0,
    Recording,
    Paused,
    Finalizing
};

class RegionRecorder {
public:
    RegionRecorder();
    ~RegionRecorder();

    RegionRecorder(const RegionRecorder&) = delete;
    RegionRecorder& operator=(const RegionRecorder&) = delete;

    bool Start(const RecordOptions& options, std::wstring* err = nullptr);
    void Pause();
    void Resume();
    bool Stop(std::wstring& out_saved_path, std::wstring* err = nullptr);

    RecorderState State() const;
    uint32_t ElapsedMs() const;
    uint32_t CapturedFrames() const;
    std::wstring OutputPath() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

using RecordFinishedCallback = std::function<void(const std::wstring& output_path, RecordFormat format)>;

// Displays a 4-edge outer border frame around the recording area leaving the interior
// completely click-through, plus floating control pill and post-record mini preview/export bar.
class RecorderOverlayController {
public:
    RecorderOverlayController();
    ~RecorderOverlayController();

    RecorderOverlayController(const RecorderOverlayController&) = delete;
    RecorderOverlayController& operator=(const RecorderOverlayController&) = delete;

    void SetFinishedCallback(RecordFinishedCallback cb);
    bool StartInteractive(HWND owner_hwnd, const RecordOptions& defaults);
    bool StartRegion(HWND owner_hwnd, const RecordOptions& options);
    void Stop();
    void Cancel();
    bool IsActive() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace snappin
