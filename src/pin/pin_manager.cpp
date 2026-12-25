#include "snappin/pin_api.h"

#include <algorithm>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "pin_renderer.h"
#include "pin_window.h"
#include "snappin/common.h"

namespace snappin {

namespace {

constexpr size_t kMaxHistoryEntries = 20;
constexpr size_t kMaxHistoryPixelBytes = 64ULL * 1024ULL * 1024ULL; // 64 MB cap

uint64_t CurrentUnixMs() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    return (uli.QuadPart > kEpochDiff100ns) ? ((uli.QuadPart - kEpochDiff100ns) / 10000ULL) : 0ULL;
}

size_t EstimatePayloadBytes(const PinPayload& payload) noexcept {
    return payload.image.pixels.size() + payload.text.size() * sizeof(wchar_t);
}

} // namespace

struct PinWindowManager::Impl {
    mutable std::mutex mu;
    PinAnnotateCallback annotate_cb;
    PinOcrCallback ocr_cb;
    pin_detail::PinRenderer renderer;

    std::unordered_map<uint64_t, std::unique_ptr<pin_detail::PinWindow>> pins;
    std::vector<uint64_t> pin_order; // Creation order for stable enumeration
    std::deque<PinHistoryEntry> history;
    size_t history_bytes = 0;
    uint64_t next_id = 1;
    int32_t cascade_counter = 0;

    void PushHistoryLocked(uint64_t id, PinPayload payload) {
        const size_t entry_bytes = EstimatePayloadBytes(payload);
        PinHistoryEntry entry;
        entry.id = id;
        entry.payload = std::move(payload);
        entry.closed_timestamp_ms = CurrentUnixMs();

        history.push_back(std::move(entry));
        history_bytes += entry_bytes;

        while (history.size() > kMaxHistoryEntries ||
               (history.size() > 1 && history_bytes > kMaxHistoryPixelBytes)) {
            history_bytes -= EstimatePayloadBytes(history.front().payload);
            history.pop_front();
        }
    }
};

PinWindowManager::PinWindowManager() : impl_(std::make_unique<Impl>()) {}

PinWindowManager::~PinWindowManager() {
    CloseAll();
    impl_->history.clear();
    impl_->history_bytes = 0;
    impl_->renderer.ReleaseResources();
}

void PinWindowManager::SetAnnotateCallback(PinAnnotateCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->annotate_cb = std::move(cb);
}

void PinWindowManager::SetOcrCallback(PinOcrCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->ocr_cb = std::move(cb);
}

uint64_t PinWindowManager::CreatePin(const PinPayload& payload) {
    if (payload.kind == PinKind::Image && payload.image.empty()) {
        return 0;
    }
    if (payload.kind == PinKind::File && payload.files.empty()) {
        return 0;
    }

    uint64_t id = 0;
    int32_t cascade = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        id = impl_->next_id++;
        cascade = impl_->cascade_counter++;
    }

    pin_detail::PinHostCallbacks host_cbs;
    host_cbs.has_annotate_cb = [impl = impl_.get()]() -> bool {
        std::lock_guard<std::mutex> lock(impl->mu);
        return static_cast<bool>(impl->annotate_cb);
    };
    host_cbs.invoke_annotate_cb = [impl = impl_.get()](uint64_t pin_id, const BgraImage& img) {
        if (img.empty()) return;
        PinAnnotateCallback cb;
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            cb = impl->annotate_cb;
        }
        if (cb) {
            cb(pin_id, img);
        }
    };
    host_cbs.invoke_ocr_cb = [impl = impl_.get()](uint64_t pin_id, const BgraImage& img) {
        if (img.empty()) return;
        PinOcrCallback cb;
        {
            std::lock_guard<std::mutex> lock(impl->mu);
            cb = impl->ocr_cb;
        }
        if (cb) {
            cb(pin_id, img);
        }
    };

    auto win = std::make_unique<pin_detail::PinWindow>(id, payload, this, &impl_->renderer, std::move(host_cbs));
    if (!win->Create(cascade)) {
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        impl_->pins.emplace(id, std::move(win));
        impl_->pin_order.push_back(id);
    }
    return id;
}

bool PinWindowManager::UpdatePinImage(uint64_t pin_id, const BgraImage& new_image) {
    if (new_image.empty()) return false;
    pin_detail::PinWindow* win = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto it = impl_->pins.find(pin_id);
        if (it == impl_->pins.end()) return false;
        win = it->second.get();
    }
    return win->UpdateImage(new_image);
}

bool PinWindowManager::ClosePin(uint64_t pin_id) {
    std::unique_ptr<pin_detail::PinWindow> closing;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto it = impl_->pins.find(pin_id);
        if (it == impl_->pins.end()) return false;
        closing = std::move(it->second);
        impl_->pins.erase(it);
        impl_->pin_order.erase(
            std::remove(impl_->pin_order.begin(), impl_->pin_order.end(), pin_id),
            impl_->pin_order.end());
        impl_->PushHistoryLocked(pin_id, closing->OriginalPayload());
    }

    // Destroy HWND and release all per-window pixel/icon buffers outside lock.
    closing->DestroyHwnd();
    closing.reset();

    if (ActiveCount() == 0) {
        impl_->renderer.ReleaseResources();
    }
    return true;
}

void PinWindowManager::CloseAll() {
    std::vector<std::unique_ptr<pin_detail::PinWindow>> closing_list;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        for (uint64_t id : impl_->pin_order) {
            auto it = impl_->pins.find(id);
            if (it != impl_->pins.end()) {
                impl_->PushHistoryLocked(id, it->second->OriginalPayload());
                closing_list.push_back(std::move(it->second));
            }
        }
        impl_->pins.clear();
        impl_->pin_order.clear();
    }

    for (auto& win : closing_list) {
        if (win) {
            win->DestroyHwnd();
        }
    }
    closing_list.clear();
    impl_->renderer.ReleaseResources();
}

bool PinWindowManager::RestoreLastClosed() {
    PinHistoryEntry entry;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        if (impl_->history.empty()) return false;
        entry = std::move(impl_->history.back());
        impl_->history_bytes -= EstimatePayloadBytes(entry.payload);
        impl_->history.pop_back();
    }

    const uint64_t new_id = CreatePin(entry.payload);
    return new_id != 0;
}

bool PinWindowManager::SetClickThrough(uint64_t pin_id, bool enabled) {
    pin_detail::PinWindow* win = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto it = impl_->pins.find(pin_id);
        if (it == impl_->pins.end()) return false;
        win = it->second.get();
    }
    win->SetClickThrough(enabled);
    return true;
}

void PinWindowManager::DisableClickThroughAll() {
    std::vector<pin_detail::PinWindow*> list;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        list.reserve(impl_->pins.size());
        for (uint64_t id : impl_->pin_order) {
            auto it = impl_->pins.find(id);
            if (it != impl_->pins.end()) list.push_back(it->second.get());
        }
    }
    for (auto* win : list) {
        if (win->click_through()) {
            win->SetClickThrough(false);
        }
    }
}

void PinWindowManager::ToggleAllVisible() {
    std::vector<pin_detail::PinWindow*> list;
    bool any_visible = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        list.reserve(impl_->pins.size());
        for (uint64_t id : impl_->pin_order) {
            auto it = impl_->pins.find(id);
            if (it != impl_->pins.end()) {
                list.push_back(it->second.get());
                if (it->second->visible()) any_visible = true;
            }
        }
    }
    const bool show = !any_visible;
    for (auto* win : list) {
        win->SetVisible(show);
    }
}

void PinWindowManager::HideOthers(uint64_t keep_pin_id) {
    std::vector<pin_detail::PinWindow*> list;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        list.reserve(impl_->pins.size());
        for (uint64_t id : impl_->pin_order) {
            auto it = impl_->pins.find(id);
            if (it != impl_->pins.end()) list.push_back(it->second.get());
        }
    }
    for (auto* win : list) {
        win->SetVisible(win->id() == keep_pin_id);
    }
}

void PinWindowManager::ShowAll() {
    std::vector<pin_detail::PinWindow*> list;
    {
        std::lock_guard<std::mutex> lock(impl_->mu);
        list.reserve(impl_->pins.size());
        for (uint64_t id : impl_->pin_order) {
            auto it = impl_->pins.find(id);
            if (it != impl_->pins.end()) list.push_back(it->second.get());
        }
    }
    for (auto* win : list) {
        win->SetVisible(true);
    }
}

size_t PinWindowManager::ActiveCount() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->pins.size();
}

size_t PinWindowManager::HistoryCount() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->history.size();
}

std::vector<PinWindowInfo> PinWindowManager::EnumeratePins() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    std::vector<PinWindowInfo> out;
    out.reserve(impl_->pin_order.size());
    for (uint64_t id : impl_->pin_order) {
        auto it = impl_->pins.find(id);
        if (it != impl_->pins.end()) {
            out.push_back(it->second->GetInfo());
        }
    }
    return out;
}

std::vector<PinHistoryEntry> PinWindowManager::GetClosedHistory() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return std::vector<PinHistoryEntry>(impl_->history.begin(), impl_->history.end());
}

} // namespace snappin
