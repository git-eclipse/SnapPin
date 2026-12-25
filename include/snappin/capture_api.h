#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "snappin/types.h"

namespace snappin {

struct WindowCandidate {
    RectI bounds;
    HWND hwnd = nullptr;
    std::wstring title;
    std::wstring class_name;
    bool is_ui_element = false;
};

class ScreenCapture {
public:
    // Captures the entire multi-monitor virtual desktop into 32bpp PBGRA.
    static bool CaptureVirtualScreen(
        BgraImage& out_img,
        RectI& out_bounds,
        bool include_cursor = false,
        std::wstring* err = nullptr);

    // Captures a specific rectangle in physical virtual screen coordinates.
    static bool CaptureRegion(
        const RectI& region,
        BgraImage& out_img,
        bool include_cursor = false,
        std::wstring* err = nullptr);
};

// Detects top-level windows via DWMWA_EXTENDED_FRAME_BOUNDS and throttled UIAutomation
// elements with parent/child hierarchy navigation (e.g., mouse wheel or Tab/Shift+Tab).
class WindowDetector {
public:
    WindowDetector();
    ~WindowDetector();

    WindowDetector(const WindowDetector&) = delete;
    WindowDetector& operator=(const WindowDetector&) = delete;
    WindowDetector(WindowDetector&&) noexcept;
    WindowDetector& operator=(WindowDetector&&) noexcept;

    void RefreshWindows();
    void SetUiAutomationEnabled(bool enabled);
    bool HitTest(int32_t x, int32_t y, WindowCandidate& out_candidate);
    bool StepParent(WindowCandidate& out_candidate);
    bool StepChild(int32_t x, int32_t y, WindowCandidate& out_candidate);
    std::vector<WindowCandidate> Windows() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct CaptureOverlayOptions {
    bool include_cursor = false;
    bool enable_ui_elements = true;
    bool rounded_corner_mode = false;
    float corner_radius = 12.0f;
    bool freeform_mode = false;
    int32_t delay_seconds = 0;
    std::wstring default_save_dir;
    std::wstring default_format = L"png";
    int32_t jpg_quality = 92;
    BeautifyOptions beautify_defaults;
};

using CaptureCompleteCallback = std::function<void(const CaptureResult&)>;

class CaptureOverlayController {
public:
    CaptureOverlayController();
    ~CaptureOverlayController();

    CaptureOverlayController(const CaptureOverlayController&) = delete;
    CaptureOverlayController& operator=(const CaptureOverlayController&) = delete;

    void SetCallback(CaptureCompleteCallback cb);
    bool Start(HWND owner_hwnd, const CaptureOverlayOptions& options);
    void Cancel();
    bool IsActive() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace snappin
