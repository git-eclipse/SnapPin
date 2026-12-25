#pragma once

#include <windows.h>
#include <objbase.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "snappin/types.h"

namespace snappin {

// ---------------- RAII Guards ----------------

class HandleGuard {
public:
    HandleGuard() noexcept = default;
    explicit HandleGuard(HANDLE h) noexcept : handle_(h) {}
    ~HandleGuard() noexcept { reset(); }

    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;

    HandleGuard(HandleGuard&& other) noexcept : handle_(other.release()) {}
    HandleGuard& operator=(HandleGuard&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    HANDLE get() const noexcept { return handle_; }
    bool valid() const noexcept { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }
    explicit operator bool() const noexcept { return valid(); }

    HANDLE release() noexcept {
        HANDLE tmp = handle_;
        handle_ = nullptr;
        return tmp;
    }

    void reset(HANDLE h = nullptr) noexcept {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        handle_ = h;
    }

private:
    HANDLE handle_ = nullptr;
};

template <typename T>
class GdiObjGuard {
public:
    GdiObjGuard() noexcept = default;
    explicit GdiObjGuard(T obj) noexcept : obj_(obj) {}
    ~GdiObjGuard() noexcept { reset(); }

    GdiObjGuard(const GdiObjGuard&) = delete;
    GdiObjGuard& operator=(const GdiObjGuard&) = delete;

    GdiObjGuard(GdiObjGuard&& other) noexcept : obj_(other.release()) {}
    GdiObjGuard& operator=(GdiObjGuard&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    T get() const noexcept { return obj_; }
    bool valid() const noexcept { return obj_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    T release() noexcept {
        T tmp = obj_;
        obj_ = nullptr;
        return tmp;
    }

    void reset(T obj = nullptr) noexcept {
        if (obj_ != nullptr) {
            DeleteObject(obj_);
        }
        obj_ = obj;
    }

private:
    T obj_ = nullptr;
};

using BitmapGuard = GdiObjGuard<HBITMAP>;
using RegionGuard = GdiObjGuard<HRGN>;
using BrushGuard = GdiObjGuard<HBRUSH>;
using PenGuard = GdiObjGuard<HPEN>;
using FontGuard = GdiObjGuard<HFONT>;

class DcGuard {
public:
    DcGuard() noexcept = default;
    explicit DcGuard(HDC hdc) noexcept : hdc_(hdc) {}
    ~DcGuard() noexcept { reset(); }

    DcGuard(const DcGuard&) = delete;
    DcGuard& operator=(const DcGuard&) = delete;

    DcGuard(DcGuard&& other) noexcept : hdc_(other.release()) {}
    DcGuard& operator=(DcGuard&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    HDC get() const noexcept { return hdc_; }
    explicit operator bool() const noexcept { return hdc_ != nullptr; }

    HDC release() noexcept {
        HDC tmp = hdc_;
        hdc_ = nullptr;
        return tmp;
    }

    void reset(HDC hdc = nullptr) noexcept {
        if (hdc_ != nullptr) {
            DeleteDC(hdc_);
        }
        hdc_ = hdc;
    }

private:
    HDC hdc_ = nullptr;
};

class WindowDcGuard {
public:
    WindowDcGuard() noexcept = default;
    WindowDcGuard(HWND hwnd, HDC hdc) noexcept : hwnd_(hwnd), hdc_(hdc) {}
    ~WindowDcGuard() noexcept { reset(); }

    WindowDcGuard(const WindowDcGuard&) = delete;
    WindowDcGuard& operator=(const WindowDcGuard&) = delete;

    WindowDcGuard(WindowDcGuard&& other) noexcept : hwnd_(other.hwnd_), hdc_(other.hdc_) {
        other.hwnd_ = nullptr;
        other.hdc_ = nullptr;
    }
    WindowDcGuard& operator=(WindowDcGuard&& other) noexcept {
        if (this != &other) {
            reset();
            hwnd_ = other.hwnd_;
            hdc_ = other.hdc_;
            other.hwnd_ = nullptr;
            other.hdc_ = nullptr;
        }
        return *this;
    }

    HDC get() const noexcept { return hdc_; }
    explicit operator bool() const noexcept { return hdc_ != nullptr; }

    void reset() noexcept {
        if (hdc_ != nullptr) {
            ReleaseDC(hwnd_, hdc_);
            hdc_ = nullptr;
            hwnd_ = nullptr;
        }
    }

private:
    HWND hwnd_ = nullptr;
    HDC hdc_ = nullptr;
};

// COM apartment guard.
// CRITICAL: Use COINIT_APARTMENTTHREADED (STA) on UI thread; use COINIT_MULTITHREADED (MTA)
// on dedicated worker threads (such as OfflineOcrEngine). Never call WinRT .get() on STA.
class ComInitGuard {
public:
    explicit ComInitGuard(DWORD coinit_flags = COINIT_APARTMENTTHREADED) noexcept {
        hr_ = CoInitializeEx(nullptr, coinit_flags);
        should_uninit_ = (hr_ == S_OK || hr_ == S_FALSE);
    }
    ~ComInitGuard() noexcept {
        if (should_uninit_) {
            CoUninitialize();
        }
    }

    ComInitGuard(const ComInitGuard&) = delete;
    ComInitGuard& operator=(const ComInitGuard&) = delete;
    ComInitGuard(ComInitGuard&&) = delete;
    ComInitGuard& operator=(ComInitGuard&&) = delete;

    HRESULT hr() const noexcept { return hr_; }
    bool initialized() const noexcept { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

private:
    HRESULT hr_ = E_FAIL;
    bool should_uninit_ = false;
};

class GlobalLockGuard {
public:
    explicit GlobalLockGuard(HGLOBAL h) noexcept : handle_(h) {
        if (handle_ != nullptr) {
            ptr_ = GlobalLock(handle_);
        }
    }
    ~GlobalLockGuard() noexcept {
        if (ptr_ != nullptr && handle_ != nullptr) {
            GlobalUnlock(handle_);
        }
    }

    GlobalLockGuard(const GlobalLockGuard&) = delete;
    GlobalLockGuard& operator=(const GlobalLockGuard&) = delete;

    void* get() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    HGLOBAL handle_ = nullptr;
    void* ptr_ = nullptr;
};

// ---------------- Path & Encoding Helpers ----------------

class PathUtil {
public:
    static std::string WideToUtf8(const std::wstring& w);
    static std::wstring Utf8ToWide(const std::string& s);
    static bool EnsureDirectoryExists(const std::wstring& dir);
    static std::wstring GenerateTimestampFileName(const std::wstring& prefix, const std::wstring& ext);
};

// ---------------- WIC Image I/O ----------------

class WicIo {
public:
    enum class ImageFormat {
        Auto = 0,
        Png,
        Jpeg,
        Bmp,
        WebP
    };

    static ImageFormat DetectFormatFromPath(const std::wstring& path);

    static bool SaveImage(
        const BgraImage& img,
        const std::wstring& path,
        ImageFormat fmt = ImageFormat::Auto,
        int quality = 92,
        std::wstring* err = nullptr);

    static bool EncodeToBytes(
        const BgraImage& img,
        ImageFormat fmt,
        std::vector<uint8_t>& out_bytes,
        int quality = 92,
        std::wstring* err = nullptr);

    static bool LoadImage(
        const std::wstring& path,
        BgraImage& out_img,
        std::wstring* err = nullptr);

    static bool DecodeFromBytes(
        const uint8_t* data,
        size_t size,
        BgraImage& out_img,
        std::wstring* err = nullptr);
};

// ---------------- Clipboard ----------------
// CRITICAL: Transparent clipboard paste (e.g., Obsidian, Chrome, Word, Photoshop)
// requires writing BOTH registered "PNG" format AND CF_DIBV5.

class Clipboard {
public:
    static uint32_t PngFormatId();

    static bool WriteImage(HWND owner, const BgraImage& img, bool include_png_format = true);
    static bool ReadImage(HWND owner, BgraImage& out_img);

    static bool WriteText(HWND owner, const std::wstring& text);
    static bool ReadText(HWND owner, std::wstring& out_text);

    static bool WriteFiles(HWND owner, const std::vector<std::wstring>& paths);
    static bool ReadFiles(HWND owner, std::vector<std::wstring>& out_paths);

    static bool HasImage();
    static bool HasText();
    static bool HasFiles();
};

// ---------------- Multi-Monitor & DPI ----------------

class MonitorManager {
public:
    static std::vector<MonitorInfo> EnumerateMonitors();
    static RectI GetVirtualScreenBounds();
    static MonitorInfo MonitorFromPoint(int32_t x, int32_t y);
    static MonitorInfo MonitorFromRect(const RectI& rect);
    static MonitorInfo PrimaryMonitor();
    static uint32_t GetDpiForPoint(int32_t x, int32_t y);
    static uint32_t GetDpiForWindow(HWND hwnd);
    static float ScaleForDpi(uint32_t dpi);
};

// ---------------- Configuration (Portable + AppData JSON) ----------------

class ConfigStore {
public:
    static std::wstring GetExeDirectory();
    static std::wstring ResolveConfigPath();
    static std::wstring GetDefaultSaveDir();

    static bool Load(AppConfig& out_config, const std::wstring& path = L"", std::wstring* err = nullptr);
    static bool Save(const AppConfig& config, const std::wstring& path = L"", std::wstring* err = nullptr);

    static std::string SerializeToJson(const AppConfig& config);
    static bool DeserializeFromJson(const std::string& json, AppConfig& out_config, std::wstring* err = nullptr);
};

// ---------------- Thread-Safe Logger ----------------

class Logger {
public:
    enum class LogLevel {
        Debug = 0,
        Info,
        Warn,
        Error
    };

    static void Init(const std::wstring& log_path = L"", size_t max_bytes = 2 * 1024 * 1024);
    static void Log(LogLevel level, const std::string& msg);
    static void LogW(LogLevel level, const std::wstring& msg);
    static void Debug(const std::string& msg);
    static void Info(const std::string& msg);
    static void Warn(const std::string& msg);
    static void Error(const std::string& msg);
    static std::wstring CurrentLogPath();
};

} // namespace snappin
