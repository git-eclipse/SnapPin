#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>

#include "snappin/types.h"

namespace snappin {

struct ScrollFrameResult {
    bool accepted = false;
    bool is_rollback = false; // User scrolled back up; auto-cropped if enabled.
    int32_t delta_y = 0;      // Positive when content scrolled downward (new strip appended).
    float confidence = 0.0f;  // Normalized cross-correlation score in [-1, 1].
    int32_t total_height = 0;
};

struct ScrollStitchOptions {
    int32_t ignore_top_px = 0;          // Exclude sticky header.
    int32_t ignore_bottom_px = 0;       // Exclude sticky footer.
    int32_t strip_width_margin_px = 16; // Exclude vertical scrollbar.
    float min_confidence = 0.72f;
    int32_t max_total_height = 32768;
    bool enable_rollback_crop = true;
};

class ScrollStitcher {
public:
    ScrollStitcher();
    ~ScrollStitcher();

    ScrollStitcher(const ScrollStitcher&) = delete;
    ScrollStitcher& operator=(const ScrollStitcher&) = delete;

    void Reset(const ScrollStitchOptions& options = {});
    ScrollFrameResult AddFrame(const BgraImage& frame);
    bool GetStitchedImage(BgraImage& out_img) const;
    bool GetPreviewThumbnail(int32_t max_width, int32_t max_height, BgraImage& out_thumb) const;

    int32_t TotalWidth() const;
    int32_t TotalHeight() const;
    size_t FrameCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

using ScrollCompleteCallback = std::function<void(const BgraImage& stitched, bool cancelled)>;

class ScrollCaptureController {
public:
    ScrollCaptureController();
    ~ScrollCaptureController();

    ScrollCaptureController(const ScrollCaptureController&) = delete;
    ScrollCaptureController& operator=(const ScrollCaptureController&) = delete;

    void SetCallback(ScrollCompleteCallback cb);
    bool Start(HWND owner_hwnd, const RectI& region, const ScrollStitchOptions& options = {});
    void StopAndFinish();
    void Cancel();
    bool IsActive() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace snappin
