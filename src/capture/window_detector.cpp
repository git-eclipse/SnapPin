#include "snappin/capture_api.h"
#include "snappin/common.h"

#include <windows.h>
#include <dwmapi.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>
#include <vector>

namespace snappin {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int32_t kMinCandidateSize = 8;
constexpr int32_t kMaxUiaDepth = 10;
constexpr int32_t kMaxSiblingsPerLevel = 80;
constexpr ULONGLONG kUiaThrottleMs = 45;
constexpr ULONGLONG kUiaBudgetMs = 18;
constexpr int32_t kUiaMoveThresholdPx = 4;

bool IsOwnOverlayClass(const std::wstring& cls) {
    return cls == L"SnapPinCaptureOverlay" ||
           cls == L"SnapPinDelayHud" ||
           cls == L"SnapPinToolbarTooltip";
}

RectI QueryWindowFrameBounds(HWND hwnd) {
    RECT rc{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        return RectI{rc.left, rc.top, rc.right, rc.bottom};
    }
    if (GetWindowRect(hwnd, &rc)) {
        return RectI{rc.left, rc.top, rc.right, rc.bottom};
    }
    return {};
}

std::wstring ReadWindowTextSafe(HWND hwnd) {
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, buf.data(), len + 1);
    buf.resize(copied > 0 ? static_cast<size_t>(copied) : 0);
    return buf;
}

std::wstring ReadClassNameSafe(HWND hwnd) {
    wchar_t buf[256]{};
    const int len = GetClassNameW(hwnd, buf, static_cast<int>(std::size(buf)));
    return len > 0 ? std::wstring(buf, static_cast<size_t>(len)) : std::wstring{};
}

std::wstring ReadUiaName(IUIAutomationElement* elem) {
    if (!elem) return {};
    BSTR bstr = nullptr;
    if (SUCCEEDED(elem->get_CurrentName(&bstr)) && bstr != nullptr) {
        std::wstring result(bstr, SysStringLen(bstr));
        SysFreeString(bstr);
        return result;
    }
    return {};
}

std::wstring ReadUiaClass(IUIAutomationElement* elem) {
    if (!elem) return {};
    BSTR bstr = nullptr;
    if (SUCCEEDED(elem->get_CurrentClassName(&bstr)) && bstr != nullptr) {
        std::wstring result(bstr, SysStringLen(bstr));
        SysFreeString(bstr);
        return result;
    }
    return {};
}

bool ReadUiaBounds(IUIAutomationElement* elem, RectI& out_rect) {
    out_rect = {};
    if (!elem) return false;
    RECT rc{};
    if (FAILED(elem->get_CurrentBoundingRectangle(&rc))) {
        return false;
    }
    out_rect = RectI{rc.left, rc.top, rc.right, rc.bottom};
    return !out_rect.empty();
}

int64_t AreaOf(const RectI& r) {
    if (r.empty()) return 0;
    return static_cast<int64_t>(r.width()) * static_cast<int64_t>(r.height());
}

bool SameRect(const RectI& a, const RectI& b) {
    return std::abs(a.left - b.left) <= 1 &&
           std::abs(a.top - b.top) <= 1 &&
           std::abs(a.right - b.right) <= 1 &&
           std::abs(a.bottom - b.bottom) <= 1;
}

struct EnumWindowsContext {
    std::vector<WindowCandidate>* list = nullptr;
    RectI virtual_bounds;
    DWORD own_pid = 0;
};

BOOL CALLBACK EnumTopWindowsProc(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EnumWindowsContext*>(lparam);
    if (!ctx || !ctx->list) return FALSE;

    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return TRUE;
    }

    const std::wstring cls = ReadClassNameSafe(hwnd);
    if (IsOwnOverlayClass(cls)) {
        return TRUE;
    }

    // Skip invisible layered click-through helpers unless they are real windows.
    const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_LAYERED) != 0) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags)) {
            if ((flags & LWA_ALPHA) != 0 && alpha == 0) {
                return TRUE;
            }
        }
    }

    RectI bounds = QueryWindowFrameBounds(hwnd).intersected(ctx->virtual_bounds);
    if (bounds.empty() || bounds.width() < kMinCandidateSize || bounds.height() < kMinCandidateSize) {
        return TRUE;
    }

    // Filter out tiny invisible message windows or pure background shells without interfering with taskbar.
    if (cls == L"Windows.UI.Core.CoreWindow") {
        // CoreWindow is valid only if it has a non-empty host; DWMWA_CLOAKED already filters suspended ones.
        const RectI full = ctx->virtual_bounds;
        if (bounds == full && ReadWindowTextSafe(hwnd).empty()) {
            return TRUE;
        }
    }

    // Skip our own app's zero-alpha helper windows if any.
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx->own_pid && (ex_style & WS_EX_TOOLWINDOW) != 0 && cls.find(L"SnapPin") == 0) {
        if (cls != L"SnapPin_PinWindow") {
            return TRUE;
        }
    }

    WindowCandidate cand;
    cand.bounds = bounds;
    cand.hwnd = hwnd;
    cand.title = ReadWindowTextSafe(hwnd);
    cand.class_name = cls;
    cand.is_ui_element = false;
    ctx->list->push_back(std::move(cand));
    return TRUE;
}

} // namespace

struct WindowDetector::Impl {
    std::vector<WindowCandidate> windows;
    RectI virtual_bounds;
    bool uia_enabled = true;

    ComPtr<IUIAutomation> uia;
    ComPtr<IUIAutomationTreeWalker> walker;
    DWORD uia_thread_id = 0;
    bool owns_com = false;
    bool uia_init_failed = false;

    // Navigation stack ordered from deepest element (index 0) to top-level window (back).
    std::vector<WindowCandidate> stack;
    size_t stack_index = 0;
    HWND last_hwnd = nullptr;
    int32_t last_x = INT32_MIN;
    int32_t last_y = INT32_MIN;
    ULONGLONG last_query_tick = 0;

    ~Impl() {
        walker.Reset();
        uia.Reset();
        if (owns_com && uia_thread_id == GetCurrentThreadId()) {
            CoUninitialize();
            owns_com = false;
        }
    }

    bool EnsureUia() {
        if (!uia_enabled) return false;
        if (uia_init_failed) return false;
        if (uia && walker) {
            return uia_thread_id == GetCurrentThreadId();
        }

        const DWORD tid = GetCurrentThreadId();
        HRESULT hr = CoCreateInstance(
            CLSID_CUIAutomation,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&uia));

        if (hr == CO_E_NOTINITIALIZED) {
            const HRESULT init_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (init_hr == S_OK || init_hr == S_FALSE) {
                owns_com = true;
                uia_thread_id = tid;
            }
            hr = CoCreateInstance(
                CLSID_CUIAutomation,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&uia));
        }

        if (FAILED(hr) || !uia) {
            uia_init_failed = true;
            return false;
        }

        hr = uia->get_ControlViewWalker(&walker);
        if (FAILED(hr) || !walker) {
            uia.Reset();
            uia_init_failed = true;
            return false;
        }

        uia_thread_id = tid;
        return true;
    }

    const WindowCandidate* FindTopWindowAt(int32_t x, int32_t y) const {
        for (const auto& win : windows) {
            if (win.bounds.contains(x, y)) {
                return &win;
            }
        }
        return nullptr;
    }

    void BuildUiaStackForWindow(
        const WindowCandidate& top_win,
        int32_t x,
        int32_t y,
        std::vector<WindowCandidate>& out_stack) {
        out_stack.clear();

        if (!EnsureUia() || !top_win.hwnd || !IsWindow(top_win.hwnd)) {
            out_stack.push_back(top_win);
            return;
        }

        // Skip UIA drill-down on raw desktop shell windows to stay snappy.
        if (top_win.class_name == L"Progman" || top_win.class_name == L"WorkerW") {
            out_stack.push_back(top_win);
            return;
        }

        // Query ElementFromHandle instead of ElementFromPoint so our topmost capture overlay
        // never blocks detection of the underlying target window's UI elements.
        ComPtr<IUIAutomationElement> root;
        if (FAILED(uia->ElementFromHandle(top_win.hwnd, &root)) || !root) {
            out_stack.push_back(top_win);
            return;
        }

        const ULONGLONG start_tick = GetTickCount64();
        std::vector<WindowCandidate> top_down;

        WindowCandidate root_cand = top_win;
        top_down.push_back(std::move(root_cand));

        ComPtr<IUIAutomationElement> current = root;
        for (int32_t depth = 0; depth < kMaxUiaDepth; ++depth) {
            if (GetTickCount64() - start_tick > kUiaBudgetMs) {
                break;
            }

            ComPtr<IUIAutomationElement> child;
            if (FAILED(walker->GetFirstChildElement(current.Get(), &child)) || !child) {
                break;
            }

            ComPtr<IUIAutomationElement> best_child;
            RectI best_rect;
            int64_t best_area = INT64_MAX;
            int32_t sibling_count = 0;

            while (child && sibling_count < kMaxSiblingsPerLevel) {
                if (GetTickCount64() - start_tick > kUiaBudgetMs) {
                    break;
                }
                ++sibling_count;

                RectI rc;
                if (ReadUiaBounds(child.Get(), rc)) {
                    const RectI clipped = rc.intersected(top_win.bounds);
                    if (!clipped.empty() &&
                        clipped.width() >= kMinCandidateSize &&
                        clipped.height() >= kMinCandidateSize &&
                        clipped.contains(x, y)) {
                        BOOL offscreen = FALSE;
                        child->get_CurrentIsOffscreen(&offscreen);
                        if (!offscreen) {
                            const int64_t area = AreaOf(clipped);
                            // Prefer the smallest matching element (or later sibling on ties for Z-order).
                            if (area <= best_area) {
                                best_area = area;
                                best_rect = clipped;
                                best_child = child;
                            }
                        }
                    }
                }

                ComPtr<IUIAutomationElement> next;
                if (FAILED(walker->GetNextSiblingElement(child.Get(), &next))) {
                    break;
                }
                child = std::move(next);
            }

            if (!best_child) {
                break;
            }

            if (!SameRect(top_down.back().bounds, best_rect)) {
                WindowCandidate uia_cand;
                uia_cand.bounds = best_rect;
                uia_cand.hwnd = top_win.hwnd;
                uia_cand.title = ReadUiaName(best_child.Get());
                uia_cand.class_name = ReadUiaClass(best_child.Get());
                uia_cand.is_ui_element = true;
                top_down.push_back(std::move(uia_cand));
            }

            current = std::move(best_child);
        }

        // Reverse to deepest-first ordering: stack[0] = smallest UI element, stack.back() = top-level window.
        out_stack.reserve(top_down.size());
        for (auto it = top_down.rbegin(); it != top_down.rend(); ++it) {
            out_stack.push_back(std::move(*it));
        }
    }
};

WindowDetector::WindowDetector() : impl_(std::make_unique<Impl>()) {
    RefreshWindows();
}

WindowDetector::~WindowDetector() = default;
WindowDetector::WindowDetector(WindowDetector&&) noexcept = default;
WindowDetector& WindowDetector::operator=(WindowDetector&&) noexcept = default;

void WindowDetector::RefreshWindows() {
    impl_->windows.clear();
    impl_->stack.clear();
    impl_->stack_index = 0;
    impl_->last_hwnd = nullptr;
    impl_->last_x = INT32_MIN;
    impl_->last_y = INT32_MIN;
    impl_->last_query_tick = 0;

    impl_->virtual_bounds = MonitorManager::GetVirtualScreenBounds();
    EnumWindowsContext ctx;
    ctx.list = &impl_->windows;
    ctx.virtual_bounds = impl_->virtual_bounds;
    ctx.own_pid = GetCurrentProcessId();

    EnumWindows(EnumTopWindowsProc, reinterpret_cast<LPARAM>(&ctx));

    // Always append full virtual screen as outermost fallback if not already present.
    if (!impl_->virtual_bounds.empty()) {
        bool has_full = false;
        for (const auto& w : impl_->windows) {
            if (SameRect(w.bounds, impl_->virtual_bounds)) {
                has_full = true;
                break;
            }
        }
        if (!has_full) {
            WindowCandidate desktop;
            desktop.bounds = impl_->virtual_bounds;
            desktop.hwnd = GetDesktopWindow();
            desktop.title = L"Desktop";
            desktop.class_name = L"#Desktop";
            desktop.is_ui_element = false;
            impl_->windows.push_back(std::move(desktop));
        }
    }
}

void WindowDetector::SetUiAutomationEnabled(bool enabled) {
    impl_->uia_enabled = enabled;
}

bool WindowDetector::HitTest(int32_t x, int32_t y, WindowCandidate& out_candidate) {
    out_candidate = {};
    if (impl_->windows.empty()) {
        RefreshWindows();
    }

    const WindowCandidate* top_win = impl_->FindTopWindowAt(x, y);
    if (!top_win) {
        return false;
    }

    const ULONGLONG now = GetTickCount64();
    const bool same_spot =
        impl_->last_hwnd == top_win->hwnd &&
        std::abs(x - impl_->last_x) <= kUiaMoveThresholdPx &&
        std::abs(y - impl_->last_y) <= kUiaMoveThresholdPx &&
        !impl_->stack.empty();

    if (same_spot) {
        const size_t idx = std::min(impl_->stack_index, impl_->stack.size() - 1);
        out_candidate = impl_->stack[idx];
        return true;
    }

    const bool throttled =
        impl_->last_hwnd == top_win->hwnd &&
        (now - impl_->last_query_tick) < kUiaThrottleMs &&
        !impl_->stack.empty();

    if (throttled) {
        const size_t idx = std::min(impl_->stack_index, impl_->stack.size() - 1);
        out_candidate = impl_->stack[idx];
        return true;
    }

    impl_->last_hwnd = top_win->hwnd;
    impl_->last_x = x;
    impl_->last_y = y;
    impl_->last_query_tick = now;

    if (impl_->uia_enabled) {
        impl_->BuildUiaStackForWindow(*top_win, x, y, impl_->stack);
    } else {
        impl_->stack.clear();
        impl_->stack.push_back(*top_win);
    }

    if (impl_->stack.empty()) {
        return false;
    }

    // Ensure virtual screen desktop is always reachable as the final parent step.
    if (!impl_->virtual_bounds.empty() && !SameRect(impl_->stack.back().bounds, impl_->virtual_bounds)) {
        WindowCandidate desktop;
        desktop.bounds = impl_->virtual_bounds;
        desktop.hwnd = GetDesktopWindow();
        desktop.title = L"Desktop";
        desktop.class_name = L"#Desktop";
        desktop.is_ui_element = false;
        impl_->stack.push_back(std::move(desktop));
    }

    impl_->stack_index = 0;
    out_candidate = impl_->stack[0];
    return true;
}

bool WindowDetector::StepParent(WindowCandidate& out_candidate) {
    out_candidate = {};
    if (impl_->stack.empty()) {
        return false;
    }
    if (impl_->stack_index + 1 < impl_->stack.size()) {
        ++impl_->stack_index;
    }
    out_candidate = impl_->stack[impl_->stack_index];
    return true;
}

bool WindowDetector::StepChild(int32_t x, int32_t y, WindowCandidate& out_candidate) {
    out_candidate = {};
    if (impl_->stack.empty()) {
        return HitTest(x, y, out_candidate);
    }
    if (impl_->stack_index > 0) {
        --impl_->stack_index;
        out_candidate = impl_->stack[impl_->stack_index];
        return true;
    }
    out_candidate = impl_->stack[0];
    return true;
}

std::vector<WindowCandidate> WindowDetector::Windows() const {
    return impl_->windows;
}

} // namespace snappin
