#include "logger.hpp"
#include "trace.hpp"

#include <Windows.h>

#include <algorithm>
#include <cstddef>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>

namespace squirtlesviper_log {
namespace {

constexpr std::size_t kMaximumPendingLines = 4096;
constexpr std::size_t kMaximumVisibleLines = 240;

std::mutex g_mutex;
std::condition_variable g_has_pending;
std::deque<std::string> g_pending;
std::deque<std::string> g_history;
std::wstring g_path;
std::thread g_writer;
bool g_stopping{};
bool g_initialized{};

void write_file() {
    HANDLE file = CreateFileW(g_path.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;

    for (;;) {
        std::string line;
        {
            std::unique_lock lock(g_mutex);
            g_has_pending.wait(lock, [] { return g_stopping || !g_pending.empty(); });
            if (g_pending.empty() && g_stopping) break;
            line = std::move(g_pending.front());
            g_pending.pop_front();
        }
        DWORD written{};
        WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        FlushFileBuffers(file);
    }
    CloseHandle(file);
}

std::string timestamp() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char value[40]{};
    sprintf_s(value, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
        time.wYear, time.wMonth, time.wDay,
        time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);
    return value;
}

} // namespace

bool initialize() {
    std::lock_guard lock(g_mutex);
    if (g_initialized) return true;
    DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!size || size > 32768) return false;
    std::wstring local(size, L'\0');
    size = GetEnvironmentVariableW(L"LOCALAPPDATA", local.data(), size);
    if (!size) return false;
    local.resize(size);

    const std::wstring root = local + L"\\squirtlesviper";
    const std::wstring directory = root + L"\\logs";
    if (!CreateDirectoryW(root.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;

    g_path = directory + L"\\squirtlesviper-" + std::to_wstring(GetCurrentProcessId()) + L".log";
    g_stopping = false;
    g_initialized = true;
    g_writer = std::thread(write_file);
    return true;
}

void shutdown() {
    {
        std::lock_guard lock(g_mutex);
        if (!g_initialized) return;
        g_stopping = true;
    }
    g_has_pending.notify_one();
    if (g_writer.joinable()) g_writer.join();
    std::lock_guard lock(g_mutex);
    g_initialized = false;
}

void write(std::string_view message) {
    if (message.empty()) return;
    std::string line = timestamp();
    line.append(message);
    if (line.back() != '\n') line.push_back('\n');
    {
        std::lock_guard lock(g_mutex);
        g_history.push_back(line);
        if (g_history.size() > kMaximumVisibleLines) g_history.pop_front();
        if (g_initialized && g_pending.size() < kMaximumPendingLines) {
            g_pending.push_back(line);
        }
    }
    g_has_pending.notify_one();
    trace::event(trace::Channel::Log, "log", {{"message", std::string(message)}});
}

std::vector<std::string> recent(std::size_t limit) {
    std::lock_guard lock(g_mutex);
    const auto count = (std::min)(limit, g_history.size());
    std::vector<std::string> lines;
    lines.reserve(count);
    auto begin = g_history.end() - static_cast<std::ptrdiff_t>(count);
    for (auto it = begin; it != g_history.end(); ++it) lines.push_back(*it);
    return lines;
}

std::wstring file_path() {
    std::lock_guard lock(g_mutex);
    return g_path;
}

} // namespace squirtlesviper_log
