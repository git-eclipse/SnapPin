#include "snappin/ocr_api.h"

#include <windows.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "snappin/common.h"

namespace snappin {
namespace {

using winrt::Windows::Globalization::Language;
using winrt::Windows::Graphics::Imaging::BitmapAlphaMode;
using winrt::Windows::Graphics::Imaging::BitmapPixelFormat;
using winrt::Windows::Graphics::Imaging::SoftwareBitmap;
using winrt::Windows::Media::Ocr::OcrEngine;
using winrt::Windows::Media::Ocr::OcrWord;
using winrt::Windows::Storage::Streams::DataWriter;

// RAII guard for MTA WinRT/COM initialization strictly on a worker thread.
class MtaApartmentGuard {
public:
    MtaApartmentGuard() noexcept {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized_ = true;
        } catch (const winrt::hresult_error& e) {
            hr_ = e.code();
        } catch (...) {
            hr_ = E_FAIL;
        }
    }

    ~MtaApartmentGuard() noexcept {
        if (initialized_) {
            winrt::uninit_apartment();
        }
    }

    MtaApartmentGuard(const MtaApartmentGuard&) = delete;
    MtaApartmentGuard& operator=(const MtaApartmentGuard&) = delete;

    bool ok() const noexcept { return initialized_; }
    winrt::hresult hr() const noexcept { return hr_; }

private:
    bool initialized_ = false;
    winrt::hresult hr_{S_OK};
};

// Executes fn strictly on a freshly spawned MTA worker thread so WinRT .get()
// never fails with hresult_illegal_method_call when called from an STA UI thread.
template <typename Fn>
auto RunOnDedicatedMtaThread(Fn&& fn) -> decltype(fn()) {
    using ResultT = decltype(fn());
    ResultT result{};
    std::thread worker([&result, fn = std::forward<Fn>(fn)]() mutable {
        MtaApartmentGuard mta;
        (void)mta;
        result = fn();
    });
    worker.join();
    return result;
}

std::wstring ToLowerCopy(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return out;
}

std::wstring FormatHResultMessage(const wchar_t* prefix, const winrt::hresult_error& e) {
    std::wstring msg(prefix);
    msg += L": ";
    msg += e.message().c_str();
    return msg;
}

bool IsCjkChar(wchar_t c) noexcept {
    const uint32_t u = static_cast<uint32_t>(c);
    return (u >= 0x4E00 && u <= 0x9FFF) ||  // CJK Unified Ideographs
           (u >= 0x3400 && u <= 0x4DBF) ||  // CJK Unified Ideographs Extension A
           (u >= 0x3000 && u <= 0x303F) ||  // CJK Symbols and Punctuation
           (u >= 0x3040 && u <= 0x309F) ||  // Hiragana
           (u >= 0x30A0 && u <= 0x30FF) ||  // Katakana
           (u >= 0xAC00 && u <= 0xD7AF) ||  // Hangul Syllables
           (u >= 0xFF00 && u <= 0xFFEF) ||  // Halfwidth and Fullwidth Forms
           (u >= 0xF900 && u <= 0xFAFF);    // CJK Compatibility Ideographs
}

bool IsCjkPunctuation(wchar_t c) noexcept {
    switch (c) {
    case L'，': case L'。': case L'！': case L'？': case L'；': case L'：':
    case L'、': case L'（': case L'）': case L'《': case L'》': case L'【':
    case L'】': case L'“': case L'”': case L'‘': case L'’': case L'—':
    case L'…': case L'·':
        return true;
    default:
        return false;
    }
}

bool IsOpeningAsciiPunct(wchar_t c) noexcept {
    return c == L'(' || c == L'[' || c == L'{' || c == L'<' || c == L'"' || c == L'\'';
}

bool IsClosingAsciiPunct(wchar_t c) noexcept {
    return c == L')' || c == L']' || c == L'}' || c == L',' || c == L'.' ||
           c == L';' || c == L':' || c == L'!' || c == L'?';
}

std::wstring TrimWhitespace(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) {
        --end;
    }
    return s.substr(start, end - start);
}

bool NeedsSpaceBetween(const std::wstring& prev, const std::wstring& curr) noexcept {
    if (prev.empty() || curr.empty()) {
        return false;
    }
    const wchar_t last = prev.back();
    const wchar_t first = curr.front();

    if (std::iswspace(last) || std::iswspace(first)) {
        return false;
    }
    if (IsCjkPunctuation(last) || IsCjkPunctuation(first)) {
        return false;
    }
    const bool last_cjk = IsCjkChar(last);
    const bool first_cjk = IsCjkChar(first);
    if (last_cjk && first_cjk) {
        return false;
    }
    if (!last_cjk && IsClosingAsciiPunct(first)) {
        return false;
    }
    if (!first_cjk && IsOpeningAsciiPunct(last)) {
        return false;
    }
    return true;
}

std::wstring JoinWordsSmart(const std::vector<OcrWordBox>& words) {
    std::wstring line;
    for (const auto& w : words) {
        const std::wstring trimmed = TrimWhitespace(w.text);
        if (trimmed.empty()) {
            continue;
        }
        if (NeedsSpaceBetween(line, trimmed)) {
            line.push_back(L' ');
        }
        line += trimmed;
    }
    return line;
}

OcrEngine CreateEngineOnMta(const std::wstring& preferred_lang, std::wstring& out_lang_tag) {
    out_lang_tag.clear();

    const auto try_tag = [&](const std::wstring& tag) -> OcrEngine {
        if (tag.empty()) {
            return nullptr;
        }
        try {
            Language lang(tag);
            if (OcrEngine::IsLanguageSupported(lang)) {
                OcrEngine engine = OcrEngine::TryCreateFromLanguage(lang);
                if (engine) {
                    out_lang_tag = engine.RecognizerLanguage().LanguageTag().c_str();
                    return engine;
                }
            }
        } catch (const winrt::hresult_error&) {
            // Fall through to next candidate.
        }
        return nullptr;
    };

    // 1. Exact preferred language (default: zh-Hans-CN).
    if (OcrEngine engine = try_tag(preferred_lang)) {
        return engine;
    }

    // 2. Prefix/family match in available recognizer languages (e.g. zh-CN -> zh-Hans-CN).
    try {
        const auto langs = OcrEngine::AvailableRecognizerLanguages();
        const std::wstring pref_lower = ToLowerCopy(preferred_lang);
        const std::wstring pref_prefix =
            pref_lower.size() >= 2 ? pref_lower.substr(0, 2) : pref_lower;

        if (!pref_prefix.empty()) {
            for (const auto& lang : langs) {
                const std::wstring tag = lang.LanguageTag().c_str();
                const std::wstring tag_lower = ToLowerCopy(tag);
                if (tag_lower == pref_lower ||
                    tag_lower.rfind(pref_prefix, 0) == 0) {
                    OcrEngine engine = OcrEngine::TryCreateFromLanguage(lang);
                    if (engine) {
                        out_lang_tag = engine.RecognizerLanguage().LanguageTag().c_str();
                        return engine;
                    }
                }
            }
        }
    } catch (const winrt::hresult_error&) {
        // Fall through.
    }

    // 3. System user profile languages.
    try {
        OcrEngine engine = OcrEngine::TryCreateFromUserProfileLanguages();
        if (engine) {
            out_lang_tag = engine.RecognizerLanguage().LanguageTag().c_str();
            return engine;
        }
    } catch (const winrt::hresult_error&) {
        // Fall through.
    }

    // 4. First available recognizer language.
    try {
        const auto langs = OcrEngine::AvailableRecognizerLanguages();
        for (const auto& lang : langs) {
            OcrEngine engine = OcrEngine::TryCreateFromLanguage(lang);
            if (engine) {
                out_lang_tag = engine.RecognizerLanguage().LanguageTag().c_str();
                return engine;
            }
        }
    } catch (const winrt::hresult_error&) {
        // Fall through.
    }

    return nullptr;
}

// Bilinear downscale helper when an image exceeds OcrEngine::MaxImageDimension().
BgraImage DownscaleBgra(const BgraImage& src, int32_t dst_w, int32_t dst_h) {
    BgraImage dst;
    dst.Allocate(dst_w, dst_h);
    const float sx = static_cast<float>(src.width) / static_cast<float>(dst_w);
    const float sy = static_cast<float>(src.height) / static_cast<float>(dst_h);

    for (int32_t y = 0; y < dst_h; ++y) {
        const float fy = (static_cast<float>(y) + 0.5f) * sy - 0.5f;
        const int32_t y0 = std::clamp(static_cast<int32_t>(std::floor(fy)), 0, src.height - 1);
        const int32_t y1 = std::min(y0 + 1, src.height - 1);
        const float wy = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);

        const uint8_t* row0 = src.ConstRowPtr(y0);
        const uint8_t* row1 = src.ConstRowPtr(y1);
        uint8_t* drow = dst.RowPtr(y);

        for (int32_t x = 0; x < dst_w; ++x) {
            const float fx = (static_cast<float>(x) + 0.5f) * sx - 0.5f;
            const int32_t x0 = std::clamp(static_cast<int32_t>(std::floor(fx)), 0, src.width - 1);
            const int32_t x1 = std::min(x0 + 1, src.width - 1);
            const float wx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);

            for (int32_t c = 0; c < 4; ++c) {
                const float p00 = static_cast<float>(row0[x0 * 4 + c]);
                const float p10 = static_cast<float>(row0[x1 * 4 + c]);
                const float p01 = static_cast<float>(row1[x0 * 4 + c]);
                const float p11 = static_cast<float>(row1[x1 * 4 + c]);
                const float top = p00 + (p10 - p00) * wx;
                const float bot = p01 + (p11 - p01) * wx;
                const float val = top + (bot - top) * wy;
                drow[x * 4 + c] = static_cast<uint8_t>(std::clamp(std::lround(val), 0L, 255L));
            }
        }
    }
    return dst;
}

SoftwareBitmap CreateSoftwareBitmapFromBgra(const BgraImage& img) {
    const bool has_alpha = img.HasTransparency();
    const BitmapAlphaMode alpha_mode =
        has_alpha ? BitmapAlphaMode::Premultiplied : BitmapAlphaMode::Ignore;

    const size_t row_bytes = static_cast<size_t>(img.width) * 4;
    std::vector<uint8_t> packed(row_bytes * static_cast<size_t>(img.height));

    for (int32_t y = 0; y < img.height; ++y) {
        const uint8_t* src_row = img.ConstRowPtr(y);
        uint8_t* dst_row = packed.data() + static_cast<size_t>(y) * row_bytes;
        if (!has_alpha) {
            std::memcpy(dst_row, src_row, row_bytes);
        } else {
            // Ensure valid premultiplied values (B, G, R <= A).
            for (int32_t x = 0; x < img.width; ++x) {
                const uint8_t a = src_row[x * 4 + 3];
                dst_row[x * 4 + 0] = std::min(src_row[x * 4 + 0], a);
                dst_row[x * 4 + 1] = std::min(src_row[x * 4 + 1], a);
                dst_row[x * 4 + 2] = std::min(src_row[x * 4 + 2], a);
                dst_row[x * 4 + 3] = a;
            }
        }
    }

    DataWriter writer;
    writer.WriteBytes(winrt::array_view<const uint8_t>(
        packed.data(), packed.data() + packed.size()));
    const auto buffer = writer.DetachBuffer();

    return SoftwareBitmap::CreateCopyFromBuffer(
        buffer,
        BitmapPixelFormat::Bgra8,
        img.width,
        img.height,
        alpha_mode);
}

OcrResult RecognizeOnCurrentMtaThread(
    const BgraImage& image,
    const std::wstring& preferred_lang) {
    OcrResult res;

    if (image.empty()) {
        res.error = L"输入图像为空。";
        return res;
    }

    try {
        std::wstring lang_tag;
        OcrEngine engine = CreateEngineOnMta(preferred_lang, lang_tag);
        if (!engine) {
            res.error = L"未检测到可用的 Windows OCR 语言包。";
            return res;
        }
        res.language_tag = lang_tag;

        const uint32_t max_dim = OcrEngine::MaxImageDimension();
        const BgraImage* work_img = &image;
        BgraImage scaled_img;
        float scale_x = 1.0f;
        float scale_y = 1.0f;

        if (max_dim > 0 &&
            (static_cast<uint32_t>(image.width) > max_dim ||
             static_cast<uint32_t>(image.height) > max_dim)) {
            const double ratio = std::min(
                static_cast<double>(max_dim) / static_cast<double>(image.width),
                static_cast<double>(max_dim) / static_cast<double>(image.height));
            const int32_t new_w = std::max<int32_t>(1, static_cast<int32_t>(std::floor(image.width * ratio)));
            const int32_t new_h = std::max<int32_t>(1, static_cast<int32_t>(std::floor(image.height * ratio)));
            scaled_img = DownscaleBgra(image, new_w, new_h);
            work_img = &scaled_img;
            scale_x = static_cast<float>(image.width) / static_cast<float>(new_w);
            scale_y = static_cast<float>(image.height) / static_cast<float>(new_h);
        }

        SoftwareBitmap bitmap = CreateSoftwareBitmapFromBgra(*work_img);
        const auto ocr_result = engine.RecognizeAsync(bitmap).get();

        const float img_w = static_cast<float>(image.width);
        const float img_h = static_cast<float>(image.height);

        std::wstring full_text;
        for (const auto& line : ocr_result.Lines()) {
            OcrLine out_line;
            float min_x = img_w;
            float min_y = img_h;
            float max_x = 0.0f;
            float max_y = 0.0f;
            bool has_box = false;

            for (const OcrWord& word : line.Words()) {
                const auto rect = word.BoundingRect();
                const float wx = std::clamp(rect.X * scale_x, 0.0f, img_w);
                const float wy = std::clamp(rect.Y * scale_y, 0.0f, img_h);
                const float wr = std::clamp((rect.X + rect.Width) * scale_x, wx, img_w);
                const float wb = std::clamp((rect.Y + rect.Height) * scale_y, wy, img_h);

                OcrWordBox wbox;
                wbox.text = word.Text().c_str();
                wbox.x = wx;
                wbox.y = wy;
                wbox.width = wr - wx;
                wbox.height = wb - wy;

                if (!has_box) {
                    min_x = wx;
                    min_y = wy;
                    max_x = wr;
                    max_y = wb;
                    has_box = true;
                } else {
                    min_x = std::min(min_x, wx);
                    min_y = std::min(min_y, wy);
                    max_x = std::max(max_x, wr);
                    max_y = std::max(max_y, wb);
                }

                out_line.words.push_back(std::move(wbox));
            }

            if (has_box) {
                out_line.x = min_x;
                out_line.y = min_y;
                out_line.width = max_x - min_x;
                out_line.height = max_y - min_y;
            }

            out_line.text = JoinWordsSmart(out_line.words);
            if (out_line.text.empty()) {
                out_line.text = TrimWhitespace(line.Text().c_str());
            }

            if (!out_line.text.empty()) {
                if (!full_text.empty()) {
                    full_text.push_back(L'\n');
                }
                full_text += out_line.text;
            }
            res.lines.push_back(std::move(out_line));
        }

        if (full_text.empty()) {
            full_text = TrimWhitespace(ocr_result.Text().c_str());
        }
        res.full_text = std::move(full_text);
        res.success = true;
    } catch (const winrt::hresult_error& e) {
        res.success = false;
        res.error = FormatHResultMessage(L"文字识别失败", e);
    } catch (const std::exception& e) {
        res.success = false;
        res.error = std::wstring(L"文字识别失败: ") + PathUtil::Utf8ToWide(e.what());
    } catch (...) {
        res.success = false;
        res.error = L"文字识别发生未知错误。";
    }

    return res;
}

} // namespace

OfflineOcrEngine::OfflineOcrEngine() = default;
OfflineOcrEngine::~OfflineOcrEngine() = default;

bool OfflineOcrEngine::IsAvailable(std::wstring* out_lang_tag) const {
    struct AvailResult {
        bool available = false;
        std::wstring lang_tag;
    };

    const AvailResult r = RunOnDedicatedMtaThread([]() -> AvailResult {
        AvailResult out;
        try {
            OcrEngine engine = CreateEngineOnMta(L"zh-Hans-CN", out.lang_tag);
            out.available = static_cast<bool>(engine);
        } catch (...) {
            out.available = false;
            out.lang_tag.clear();
        }
        return out;
    });

    if (out_lang_tag != nullptr) {
        *out_lang_tag = r.lang_tag;
    }
    return r.available;
}

OcrResult OfflineOcrEngine::RecognizeSync(
    const BgraImage& image,
    const std::wstring& preferred_lang) const {
    if (image.empty()) {
        OcrResult res;
        res.error = L"输入图像为空。";
        return res;
    }

    try {
        return RunOnDedicatedMtaThread([&image, &preferred_lang]() {
            return RecognizeOnCurrentMtaThread(image, preferred_lang);
        });
    } catch (const std::exception& e) {
        OcrResult res;
        res.error = std::wstring(L"启动 OCR 工作线程失败: ") + PathUtil::Utf8ToWide(e.what());
        return res;
    } catch (...) {
        OcrResult res;
        res.error = L"启动 OCR 工作线程失败。";
        return res;
    }
}

void OfflineOcrEngine::RecognizeAsync(
    const BgraImage& image,
    std::function<void(OcrResult)> callback,
    const std::wstring& preferred_lang) const {
    if (!callback) {
        return;
    }
    if (image.empty()) {
        OcrResult res;
        res.error = L"输入图像为空。";
        callback(std::move(res));
        return;
    }

    try {
        BgraImage img_copy = image.Clone();
        std::wstring lang_copy = preferred_lang;
        std::thread([img_copy = std::move(img_copy),
                     lang_copy = std::move(lang_copy),
                     cb = std::move(callback)]() mutable {
            OcrResult res;
            {
                MtaApartmentGuard mta;
                if (!mta.ok()) {
                    res.error = L"OCR 线程初始化失败。";
                } else {
                    res = RecognizeOnCurrentMtaThread(img_copy, lang_copy);
                }
            }
            cb(std::move(res));
        }).detach();
    } catch (const std::exception& e) {
        OcrResult res;
        res.error = std::wstring(L"启动异步 OCR 失败: ") + PathUtil::Utf8ToWide(e.what());
        callback(std::move(res));
    } catch (...) {
        OcrResult res;
        res.error = L"启动异步 OCR 失败。";
        callback(std::move(res));
    }
}

std::vector<std::wstring> OfflineOcrEngine::GetAvailableLanguages() {
    try {
        return RunOnDedicatedMtaThread([]() -> std::vector<std::wstring> {
            std::vector<std::wstring> out;
            try {
                const auto langs = OcrEngine::AvailableRecognizerLanguages();
                for (const auto& lang : langs) {
                    out.emplace_back(lang.LanguageTag().c_str());
                }
            } catch (...) {
                out.clear();
            }
            return out;
        });
    } catch (...) {
        return {};
    }
}

} // namespace snappin
