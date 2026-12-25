#include "snappin/common.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <system_error>

namespace snappin {

std::string PathUtil::WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring PathUtil::Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

bool PathUtil::EnsureDirectoryExists(const std::wstring& dir) {
    if (dir.empty()) return false;
    std::error_code ec;
    const std::filesystem::path p(dir);
    if (std::filesystem::exists(p, ec) && std::filesystem::is_directory(p, ec)) {
        return true;
    }
    std::filesystem::create_directories(p, ec);
    return !ec;
}

std::wstring PathUtil::GenerateTimestampFileName(const std::wstring& prefix, const std::wstring& ext) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[128]{};
    const wchar_t* clean_ext = ext.c_str();
    if (clean_ext[0] == L'.') {
        ++clean_ext;
    }
    swprintf_s(
        buf,
        L"%s_%04u%02u%02u_%02u%02u%02u_%03u.%s",
        prefix.c_str(),
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        clean_ext);
    return buf;
}

} // namespace snappin
