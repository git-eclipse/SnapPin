#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "snappin/types.h"

namespace snappin {

enum class PinKind {
    Image = 0,
    Text,
    File
};

struct PinPayload {
    PinKind kind = PinKind::Image;
    BgraImage image;
    std::wstring text;
    std::vector<std::wstring> files;
    RectI initial_screen_rect; // Optional; placed near cursor if empty.
    float initial_opacity = 1.0f;
    bool initial_rounded = false;
    float corner_radius = 0.0f;
    std::wstring title;
};

struct PinHistoryEntry {
    uint64_t id = 0;
    PinPayload payload;
    uint64_t closed_timestamp_ms = 0;
};

struct PinWindowInfo {
    uint64_t id = 0;
    PinKind kind = PinKind::Image;
    HWND hwnd = nullptr;
    RectI bounds;
    float opacity = 1.0f;
    float zoom = 1.0f;
    bool click_through = false;
    bool visible = true;
};

using PinAnnotateCallback = std::function<void(uint64_t pin_id, const BgraImage& current_image)>;
using PinOcrCallback = std::function<void(uint64_t pin_id, const BgraImage& current_image)>;

class PinWindowManager {
public:
    PinWindowManager();
    ~PinWindowManager();

    PinWindowManager(const PinWindowManager&) = delete;
    PinWindowManager& operator=(const PinWindowManager&) = delete;

    // Triggered when user presses Space on a pin (annotate-in-place) or chooses OCR.
    void SetAnnotateCallback(PinAnnotateCallback cb);
    void SetOcrCallback(PinOcrCallback cb);

    uint64_t CreatePin(const PinPayload& payload);
    bool UpdatePinImage(uint64_t pin_id, const BgraImage& new_image);
    bool ClosePin(uint64_t pin_id);
    void CloseAll();
    bool RestoreLastClosed();

    bool SetClickThrough(uint64_t pin_id, bool enabled);
    void DisableClickThroughAll(); // Recovery shortcut

    void ToggleAllVisible();
    void HideOthers(uint64_t keep_pin_id);
    void ShowAll();

    size_t ActiveCount() const;
    size_t HistoryCount() const;
    std::vector<PinWindowInfo> EnumeratePins() const;
    std::vector<PinHistoryEntry> GetClosedHistory() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace snappin
