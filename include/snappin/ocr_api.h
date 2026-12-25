#pragma once

#include <functional>
#include <string>
#include <vector>

#include "snappin/types.h"

namespace snappin {

struct OcrWordBox {
    std::wstring text;
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

struct OcrLine {
    std::wstring text;
    std::vector<OcrWordBox> words;
    float x = 0.0f;
    float y = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

struct OcrResult {
    bool success = false;
    std::wstring language_tag;
    std::wstring full_text;
    std::vector<OcrLine> lines;
    std::wstring error;
};

// CRITICAL: winrt::Windows::Media::Ocr MUST execute on a dedicated MTA worker thread
// (COINIT_MULTITHREADED). Never call WinRT async .get() directly on an STA UI thread.
class OfflineOcrEngine {
public:
    OfflineOcrEngine();
    ~OfflineOcrEngine();

    OfflineOcrEngine(const OfflineOcrEngine&) = delete;
    OfflineOcrEngine& operator=(const OfflineOcrEngine&) = delete;

    bool IsAvailable(std::wstring* out_lang_tag = nullptr) const;

    // Safe to call from STA UI threads: dispatches internally to an MTA worker thread.
    OcrResult RecognizeSync(
        const BgraImage& image,
        const std::wstring& preferred_lang = L"zh-Hans-CN") const;

    // Dispatches recognition to a background MTA thread and invokes callback upon completion.
    void RecognizeAsync(
        const BgraImage& image,
        std::function<void(OcrResult)> callback,
        const std::wstring& preferred_lang = L"zh-Hans-CN") const;

    static std::vector<std::wstring> GetAvailableLanguages();
};

struct QrResult {
    bool found = false;
    std::wstring text;
    std::wstring format;
    std::vector<PointF> corners;
    std::wstring error;
};

class QrDecoder {
public:
    static QrResult Decode(const BgraImage& image);
};

} // namespace snappin
