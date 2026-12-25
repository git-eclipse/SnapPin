#include "snappin/common.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace snappin {

namespace {

std::mutex g_log_mutex;
std::wstring g_log_path;
size_t g_max_bytes = 2 * 1024 * 1024;
bool g_initialized = false;

const char* LevelTag(Logger::LogLevel level) noexcept {
    switch (level) {
    case Logger::LogLevel::Debug: return "DEBUG";
    case Logger::LogLevel::Info:  return "INFO ";
    case Logger::LogLevel::Warn:  return "WARN ";
    case Logger::LogLevel::Error: return "ERROR";
    }
    return "INFO ";
}

std::wstring ResolveDefaultLogPath() {
    const std::filesystem::path cfg_path(ConfigStore::ResolveConfigPath());
    const std::filesystem::path dir = cfg_path.parent_path();
    if (!dir.empty()) {
        PathUtil::EnsureDirectoryExists(dir.wstring());
        return (dir / L"snappin.log").wstring();
    }
    return (std::filesystem::path(ConfigStore::GetExeDirectory()) / L"snappin.log").wstring();
}

void RotateIfNeededLocked() {
    if (g_log_path.empty() || g_max_bytes == 0) return;
    std::error_code ec;
    const auto sz = std::filesystem::file_size(g_log_path, ec);
    if (!ec && sz >= g_max_bytes) {
        const std::wstring bak = g_log_path + L".bak";
        MoveFileExW(g_log_path.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

void EnsureInitLocked() {
    if (!g_initialized) {
        g_log_path = ResolveDefaultLogPath();
        g_initialized = true;
    }
}

} // namespace

void Logger::Init(const std::wstring& log_path, size_t max_bytes) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_max_bytes = max_bytes;
    if (!log_path.empty()) {
        const std::filesystem::path p(log_path);
        if (p.has_parent_path()) {
            PathUtil::EnsureDirectoryExists(p.parent_path().wstring());
        }
        g_log_path = log_path;
    } else {
        g_log_path = ResolveDefaultLogPath();
    }
    g_initialized = true;
}

void Logger::Log(LogLevel level, const std::string& msg) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    EnsureInitLocked();
    RotateIfNeededLocked();

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char header[64]{};
    sprintf_s(
        header,
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u][%s][T%lu] ",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        LevelTag(level),
        static_cast<unsigned long>(GetCurrentThreadId()));

    std::ofstream ofs(std::filesystem::path(g_log_path), std::ios::app | std::ios::binary);
    if (ofs) {
        ofs << header << msg << "\r\n";
    }
}

void Logger::LogW(LogLevel level, const std::wstring& msg) {
    Log(level, PathUtil::WideToUtf8(msg));
}

void Logger::Debug(const std::string& msg) { Log(LogLevel::Debug, msg); }
void Logger::Info(const std::string& msg)  { Log(LogLevel::Info, msg); }
void Logger::Warn(const std::string& msg)  { Log(LogLevel::Warn, msg); }
void Logger::Error(const std::string& msg) { Log(LogLevel::Error, msg); }

std::wstring Logger::CurrentLogPath() {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    EnsureInitLocked();
    return g_log_path;
}

} // namespace snappin
