#include "snappin/recorder_api.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "snappin/common.h"

namespace snappin {

namespace {

struct ClickRipple {
    int32_t x = 0;
    int32_t y = 0;
    std::chrono::steady_clock::time_point start_time;
    uint8_t r = 239;
    uint8_t g = 68;
    uint8_t b = 68;
};

void BlendPixel(uint8_t* p, uint8_t r, uint8_t g, uint8_t b, float alpha) noexcept {
    if (alpha <= 0.0f) return;
    if (alpha > 1.0f) alpha = 1.0f;
    const float inv = 1.0f - alpha;
    p[0] = static_cast<uint8_t>(std::clamp(p[0] * inv + b * alpha, 0.0f, 255.0f));
    p[1] = static_cast<uint8_t>(std::clamp(p[1] * inv + g * alpha, 0.0f, 255.0f));
    p[2] = static_cast<uint8_t>(std::clamp(p[2] * inv + r * alpha, 0.0f, 255.0f));
    p[3] = 255;
}

void DrawRipple(BgraImage& img, const ClickRipple& ripple, std::chrono::steady_clock::time_point now) noexcept {
    const float elapsed_ms = std::chrono::duration<float, std::milli>(now - ripple.start_time).count();
    constexpr float kDurationMs = 360.0f;
    if (elapsed_ms < 0.0f || elapsed_ms >= kDurationMs) return;

    const float t = elapsed_ms / kDurationMs;
    const float radius = 6.0f + t * 24.0f;
    const float thickness = 2.6f;
    const float alpha = (1.0f - t) * 0.85f;

    const int32_t min_x = std::max(0, static_cast<int32_t>(std::floor(ripple.x - radius - thickness - 1.0f)));
    const int32_t max_x = std::min(img.width - 1, static_cast<int32_t>(std::ceil(ripple.x + radius + thickness + 1.0f)));
    const int32_t min_y = std::max(0, static_cast<int32_t>(std::floor(ripple.y - radius - thickness - 1.0f)));
    const int32_t max_y = std::min(img.height - 1, static_cast<int32_t>(std::ceil(ripple.y + radius + thickness + 1.0f)));

    for (int32_t y = min_y; y <= max_y; ++y) {
        uint8_t* row = img.RowPtr(y);
        const float dy = static_cast<float>(y - ripple.y);
        for (int32_t x = min_x; x <= max_x; ++x) {
            const float dx = static_cast<float>(x - ripple.x);
            const float dist = std::sqrt(dx * dx + dy * dy);
            const float ring_dist = std::fabs(dist - radius);
            if (ring_dist < thickness) {
                const float edge = 1.0f - (ring_dist / thickness);
                BlendPixel(row + static_cast<size_t>(x) * 4, ripple.r, ripple.g, ripple.b, alpha * edge);
            } else if (dist < radius && t < 0.45f) {
                const float fill_alpha = alpha * 0.16f * (1.0f - t / 0.45f);
                BlendPixel(row + static_cast<size_t>(x) * 4, ripple.r, ripple.g, ripple.b, fill_alpha);
            }
        }
    }
}

void DrawCursorToDc(HDC mem_dc, const RectI& region) noexcept {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0 || !ci.hCursor) {
        return;
    }

    int32_t hot_x = 0;
    int32_t hot_y = 0;
    ICONINFO ii{};
    if (GetIconInfo(ci.hCursor, &ii)) {
        hot_x = static_cast<int32_t>(ii.xHotspot);
        hot_y = static_cast<int32_t>(ii.yHotspot);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
    }

    const int32_t draw_x = ci.ptScreenPos.x - hot_x - region.left;
    const int32_t draw_y = ci.ptScreenPos.y - hot_y - region.top;
    DrawIconEx(mem_dc, draw_x, draw_y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
}

std::wstring BuildDefaultOutputPath(RecordFormat format) {
    const std::wstring dir = ConfigStore::GetDefaultSaveDir();
    PathUtil::EnsureDirectoryExists(dir);
    const std::wstring ext = (format == RecordFormat::Mp4) ? L"mp4" : L"gif";
    return dir + L"\\" + PathUtil::GenerateTimestampFileName(L"SnapPin_Record", ext);
}

} // namespace

struct RegionRecorder::Impl {
    RecordOptions options;
    std::wstring output_path;

    std::atomic<RecorderState> state{RecorderState::Idle};
    std::atomic<bool> stop_requested{false};
    std::atomic<uint32_t> elapsed_ms{0};
    std::atomic<uint32_t> captured_frames{0};

    std::mutex mu;
    std::condition_variable cv;
    std::thread worker;
    std::wstring thread_error;

    std::chrono::steady_clock::time_point pause_start;
    std::chrono::milliseconds total_paused{0};
    bool is_paused_timing = false;

    void RunLoop() {
        const RectI region = options.region.normalized();
        const int32_t w = region.width();
        const int32_t h = region.height();
        const int32_t fps = std::clamp(options.fps, 1, 60);
        const auto frame_interval = std::chrono::microseconds(1000000 / fps);
        const uint32_t default_delay_ms = static_cast<uint32_t>(std::max(1, 1000 / fps));
        const uint64_t frame_dur_100ns = 10000000ULL / static_cast<uint64_t>(fps);

        GifEncoder gif;
        Mp4Encoder mp4;
        std::wstring enc_err;

        bool opened = false;
        if (options.format == RecordFormat::Gif) {
            opened = gif.Open(output_path, w, h, 0, &enc_err);
        } else {
            opened = mp4.Open(output_path, w, h, fps, options.mp4_bitrate, &enc_err);
        }

        if (!opened) {
            std::lock_guard<std::mutex> lock(mu);
            thread_error = enc_err.empty() ? L"Failed to initialize encoder." : enc_err;
            state.store(RecorderState::Idle);
            return;
        }

        WindowDcGuard screen_dc(nullptr, GetDC(nullptr));
        DcGuard mem_dc(CreateCompatibleDC(screen_dc.get()));
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h; // Top-down DIB.
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* dib_bits = nullptr;
        BitmapGuard dib(CreateDIBSection(screen_dc.get(), &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0));
        if (!screen_dc || !mem_dc || !dib || !dib_bits) {
            std::lock_guard<std::mutex> lock(mu);
            thread_error = L"Failed to allocate GDI capture surface.";
            if (options.format == RecordFormat::Gif) gif.Close(nullptr);
            else mp4.Close(nullptr);
            state.store(RecorderState::Idle);
            return;
        }

        HGDIOBJ old_obj = SelectObject(mem_dc.get(), dib.get());

        BgraImage frame;
        frame.Allocate(w, h);
        const size_t row_bytes = static_cast<size_t>(w) * 4;
        const size_t frame_bytes = row_bytes * static_cast<size_t>(h);

        std::vector<ClickRipple> ripples;
        bool prev_lmb = false;
        bool prev_rmb = false;
        bool prev_mmb = false;

        const auto start_time = std::chrono::steady_clock::now();
        auto last_active_tick = start_time;
        auto next_tick = start_time;
        uint64_t active_elapsed_ms = 0;

        while (!stop_requested.load(std::memory_order_acquire)) {
            if (state.load(std::memory_order_acquire) == RecorderState::Paused) {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_for(lock, std::chrono::milliseconds(40), [this]() {
                    return stop_requested.load(std::memory_order_acquire) ||
                           state.load(std::memory_order_acquire) != RecorderState::Paused;
                });
                last_active_tick = std::chrono::steady_clock::now();
                next_tick = last_active_tick;
                continue;
            }

            const auto now = std::chrono::steady_clock::now();
            const uint32_t dt_ms = static_cast<uint32_t>(
                std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(now - last_active_tick).count()));
            last_active_tick = now;
            active_elapsed_ms += (captured_frames.load() == 0) ? 0 : dt_ms;
            elapsed_ms.store(static_cast<uint32_t>(active_elapsed_ms));

            if (options.max_duration_sec > 0 &&
                active_elapsed_ms >= static_cast<uint64_t>(options.max_duration_sec) * 1000ULL) {
                break;
            }

            // Capture region using GDI BitBlt.
            BitBlt(mem_dc.get(), 0, 0, w, h, screen_dc.get(), region.left, region.top, SRCCOPY | CAPTUREBLT);

            if (options.capture_cursor) {
                DrawCursorToDc(mem_dc.get(), region);
            }

            std::memcpy(frame.pixels.data(), dib_bits, frame_bytes);
            // Force opaque alpha channel on captured desktop pixels.
            for (int32_t y = 0; y < h; ++y) {
                uint8_t* row = frame.RowPtr(y);
                for (int32_t x = 0; x < w; ++x) {
                    row[x * 4 + 3] = 255;
                }
            }

            // Optional click ripple indicator.
            if (options.show_key_click_indicator) {
                const bool lmb = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                const bool rmb = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
                const bool mmb = (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
                POINT pt{};
                if (GetCursorPos(&pt) && region.contains(pt.x, pt.y)) {
                    const int32_t lx = pt.x - region.left;
                    const int32_t ly = pt.y - region.top;
                    if (lmb && !prev_lmb) ripples.push_back(ClickRipple{lx, ly, now, 239, 68, 68});
                    if (rmb && !prev_rmb) ripples.push_back(ClickRipple{lx, ly, now, 59, 130, 246});
                    if (mmb && !prev_mmb) ripples.push_back(ClickRipple{lx, ly, now, 245, 158, 11});
                }
                prev_lmb = lmb;
                prev_rmb = rmb;
                prev_mmb = mmb;

                for (auto it = ripples.begin(); it != ripples.end();) {
                    const float age_ms = std::chrono::duration<float, std::milli>(now - it->start_time).count();
                    if (age_ms >= 360.0f) {
                        it = ripples.erase(it);
                    } else {
                        DrawRipple(frame, *it, now);
                        ++it;
                    }
                }
            }

            bool write_ok = false;
            if (options.format == RecordFormat::Gif) {
                const uint32_t delay = (captured_frames.load() == 0) ? default_delay_ms : std::max<uint32_t>(10, dt_ms);
                write_ok = gif.AddFrame(frame, delay, &enc_err);
            } else {
                const uint64_t ts_100ns = active_elapsed_ms * 10000ULL;
                write_ok = mp4.AddFrame(frame, ts_100ns, frame_dur_100ns, &enc_err);
            }

            if (!write_ok) {
                std::lock_guard<std::mutex> lock(mu);
                thread_error = enc_err.empty() ? L"Failed encoding frame." : enc_err;
                break;
            }

            captured_frames.fetch_add(1, std::memory_order_release);

            next_tick += frame_interval;
            const auto after_capture = std::chrono::steady_clock::now();
            if (next_tick > after_capture) {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait_until(lock, next_tick, [this]() {
                    return stop_requested.load(std::memory_order_acquire) ||
                           state.load(std::memory_order_acquire) == RecorderState::Paused;
                });
            } else {
                next_tick = after_capture;
            }
        }

        SelectObject(mem_dc.get(), old_obj);

        state.store(RecorderState::Finalizing);
        bool close_ok = false;
        std::wstring close_err;
        if (options.format == RecordFormat::Gif) {
            close_ok = gif.Close(&close_err);
        } else {
            close_ok = mp4.Close(&close_err);
        }
        if (!close_ok) {
            std::lock_guard<std::mutex> lock(mu);
            if (thread_error.empty()) {
                thread_error = close_err.empty() ? L"Failed finalizing recording file." : close_err;
            }
        }
    }
};

RegionRecorder::RegionRecorder() : impl_(std::make_unique<Impl>()) {}

RegionRecorder::~RegionRecorder() {
    std::wstring dummy;
    if (impl_ && impl_->worker.joinable()) {
        Stop(dummy, nullptr);
    }
}

bool RegionRecorder::Start(const RecordOptions& options, std::wstring* err) {
    if (impl_->worker.joinable() || impl_->state.load() != RecorderState::Idle) {
        if (err) *err = L"Recorder is already active.";
        return false;
    }

    const RectI r = options.region.normalized();
    if (r.width() < 16 || r.height() < 16) {
        if (err) *err = L"Recording region must be at least 16x16 pixels.";
        return false;
    }

    impl_->options = options;
    impl_->options.region = r;
    impl_->options.fps = std::clamp(options.fps, 1, 60);
    impl_->output_path = options.output_path.empty() ? BuildDefaultOutputPath(options.format) : options.output_path;

    const std::filesystem::path out_p(impl_->output_path);
    if (out_p.has_parent_path()) {
        PathUtil::EnsureDirectoryExists(out_p.parent_path().wstring());
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        impl_->thread_error.clear();
    }
    impl_->stop_requested.store(false);
    impl_->elapsed_ms.store(0);
    impl_->captured_frames.store(0);
    impl_->total_paused = std::chrono::milliseconds(0);
    impl_->is_paused_timing = false;
    impl_->state.store(RecorderState::Recording);

    impl_->worker = std::thread([this]() { impl_->RunLoop(); });
    return true;
}

void RegionRecorder::Pause() {
    RecorderState expected = RecorderState::Recording;
    if (impl_->state.compare_exchange_strong(expected, RecorderState::Paused)) {
        impl_->cv.notify_all();
    }
}

void RegionRecorder::Resume() {
    RecorderState expected = RecorderState::Paused;
    if (impl_->state.compare_exchange_strong(expected, RecorderState::Recording)) {
        impl_->cv.notify_all();
    }
}

bool RegionRecorder::Stop(std::wstring& out_saved_path, std::wstring* err) {
    out_saved_path.clear();
    if (!impl_->worker.joinable()) {
        impl_->state.store(RecorderState::Idle);
        if (err) *err = L"Recorder is not running.";
        return false;
    }

    impl_->stop_requested.store(true, std::memory_order_release);
    impl_->cv.notify_all();
    impl_->worker.join();
    impl_->state.store(RecorderState::Idle);

    std::wstring thread_err;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        thread_err = impl_->thread_error;
    }

    if (!thread_err.empty()) {
        if (err) *err = thread_err;
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(impl_->output_path, ec) || ec) {
        if (err) *err = L"Recorded output file was not created.";
        return false;
    }

    out_saved_path = impl_->output_path;
    return true;
}

RecorderState RegionRecorder::State() const {
    return impl_->state.load(std::memory_order_acquire);
}

uint32_t RegionRecorder::ElapsedMs() const {
    return impl_->elapsed_ms.load(std::memory_order_acquire);
}

uint32_t RegionRecorder::CapturedFrames() const {
    return impl_->captured_frames.load(std::memory_order_acquire);
}

std::wstring RegionRecorder::OutputPath() const {
    return impl_->output_path;
}

} // namespace snappin
