#include "snappin/common.h"

#include <windows.h>
#include <shellscalingapi.h>

#include <algorithm>

namespace snappin {

namespace {

BOOL CALLBACK MonitorEnumProc(HMONITOR hmon, HDC, LPRECT, LPARAM lparam) {
    auto* list = reinterpret_cast<std::vector<MonitorInfo>*>(lparam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) {
        return TRUE;
    }

    MonitorInfo info;
    info.index = static_cast<int32_t>(list->size());
    info.device_name = mi.szDevice;
    info.bounds = RectI{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom};
    info.work_area = RectI{mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom};
    info.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;

    UINT dx = 96;
    UINT dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(hmon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0 && dy > 0) {
        info.dpi_x = dx;
        info.dpi_y = dy;
    } else {
        info.dpi_x = 96;
        info.dpi_y = 96;
    }

    list->push_back(std::move(info));
    return TRUE;
}

MonitorInfo QuerySingleMonitor(HMONITOR hmon) {
    MonitorInfo fallback;
    fallback.bounds = MonitorManager::GetVirtualScreenBounds();
    fallback.work_area = fallback.bounds;
    fallback.is_primary = true;
    if (!hmon) return fallback;

    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) {
        return fallback;
    }

    MonitorInfo info;
    info.device_name = mi.szDevice;
    info.bounds = RectI{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom};
    info.work_area = RectI{mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom};
    info.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;

    UINT dx = 96;
    UINT dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(hmon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0 && dy > 0) {
        info.dpi_x = dx;
        info.dpi_y = dy;
    }
    return info;
}

} // namespace

std::vector<MonitorInfo> MonitorManager::EnumerateMonitors() {
    std::vector<MonitorInfo> monitors;
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, reinterpret_cast<LPARAM>(&monitors));
    if (monitors.empty()) {
        monitors.push_back(PrimaryMonitor());
    }
    return monitors;
}

RectI MonitorManager::GetVirtualScreenBounds() {
    const int32_t x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int32_t y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int32_t w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int32_t h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w <= 0 || h <= 0) {
        return RectI{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    return RectI{x, y, x + w, y + h};
}

MonitorInfo MonitorManager::MonitorFromPoint(int32_t x, int32_t y) {
    POINT pt{x, y};
    HMONITOR hmon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    return QuerySingleMonitor(hmon);
}

MonitorInfo MonitorManager::MonitorFromRect(const RectI& rect) {
    RECT rc{rect.left, rect.top, rect.right, rect.bottom};
    HMONITOR hmon = ::MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    return QuerySingleMonitor(hmon);
}

MonitorInfo MonitorManager::PrimaryMonitor() {
    POINT pt{0, 0};
    HMONITOR hmon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    return QuerySingleMonitor(hmon);
}

uint32_t MonitorManager::GetDpiForPoint(int32_t x, int32_t y) {
    return MonitorFromPoint(x, y).dpi_x;
}

uint32_t MonitorManager::GetDpiForWindow(HWND hwnd) {
    if (hwnd != nullptr) {
        const UINT dpi = ::GetDpiForWindow(hwnd);
        if (dpi > 0) return dpi;
    }
    return PrimaryMonitor().dpi_x;
}

float MonitorManager::ScaleForDpi(uint32_t dpi) {
    return dpi > 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

} // namespace snappin
