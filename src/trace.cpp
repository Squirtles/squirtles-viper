#include "trace.hpp"

#include "moddata.hpp"
#include "native_invoker.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>

namespace trace {
namespace {

constexpr std::size_t kMaximumPending = 65536;
constexpr std::size_t kRecentLines = 600;
constexpr std::uint64_t kNativeLinesPerSecond = 12;
constexpr std::size_t kChannelCount = static_cast<std::size_t>(Channel::Count);

constexpr const char* kChannelNames[kChannelCount]{
    "lifecycle", "ui", "action", "status", "native", "queue", "memory", "lua", "window", "input", "state", "log",
};

struct Pending {
    Channel channel;
    std::string human;
    std::string tsv;
};

std::mutex g_mutex;
std::condition_variable g_wakeup;
std::deque<Pending> g_pending;
std::deque<std::string> g_recent;
std::thread g_writer;
bool g_stopping{};
bool g_initialized{};
std::wstring g_root;
std::wstring g_session_dir;
std::string g_session_name;
std::string g_ui_context = "-";
std::mutex g_context_mutex;

std::atomic<bool> g_enabled[kChannelCount];
std::atomic<bool> g_verbose_natives{true};
std::atomic<std::uint64_t> g_sequence{};
std::atomic<std::uint64_t> g_dropped{};
LARGE_INTEGER g_qpc_frequency{};
LARGE_INTEGER g_qpc_start{};

thread_local const char* t_role = "thread";

std::uintptr_t native_invoker_base() noexcept { return native_invoker::cached_image_base(); }

struct NativeEntry {
    NativeStat stat;
    std::uint64_t window_start{};
    std::uint64_t window_lines{};
    std::uint64_t suppressed{};
};
std::mutex g_native_mutex;
std::unordered_map<std::uint64_t, NativeEntry> g_natives;
std::atomic<bool> g_native_dirty{};

std::wstring local_app_data() {
    DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!size || size > 32768) return {};
    std::wstring value(size, L'\0');
    size = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), size);
    if (!size) return {};
    value.resize(size);
    return value;
}

std::string wall_clock() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char value[40]{};
    std::snprintf(value, sizeof(value), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
        time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);
    return value;
}

std::uint64_t session_us() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (!g_qpc_frequency.QuadPart) return 0;
    const auto delta = static_cast<std::uint64_t>(now.QuadPart - g_qpc_start.QuadPart);
    return delta / static_cast<std::uint64_t>(g_qpc_frequency.QuadPart) * 1000000ull +
        delta % static_cast<std::uint64_t>(g_qpc_frequency.QuadPart) * 1000000ull /
        static_cast<std::uint64_t>(g_qpc_frequency.QuadPart);
}

// Escapes a value so a line stays on one line and quotes stay balanced.
std::string escape(std::string_view value, bool for_tsv) {
    std::string out;
    out.reserve(value.size() + 2);
    for (const char c : value) {
        switch (c) {
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += for_tsv ? "\\t" : "\t"; break;
            case '"': out += for_tsv ? "\"" : "\\\""; break;
            case '\\': out += "\\\\"; break;
            default: out.push_back(c);
        }
    }
    return out;
}

template<typename Fields>
void record(Channel channel, std::string_view name, const Fields& fields) {
    const auto index = static_cast<std::size_t>(channel);
    if (index >= kChannelCount || !g_enabled[index].load(std::memory_order_relaxed)) return;

    const auto sequence = ++g_sequence;
    const auto wall = wall_clock();
    const auto us = session_us();
    const auto tid = GetCurrentThreadId();
    std::string context;
    {
        std::lock_guard lock(g_context_mutex);
        context = g_ui_context;
    }

    char head[160]{};
    std::snprintf(head, sizeof(head), "%s | +%llu.%06llus | #%07llu | T%-6lu %-8s | %-9s | ",
        wall.c_str(), static_cast<unsigned long long>(us / 1000000), static_cast<unsigned long long>(us % 1000000),
        static_cast<unsigned long long>(sequence), static_cast<unsigned long>(tid), t_role, kChannelNames[index]);

    std::string human = head;
    human.append(name);
    std::string packed;
    for (const auto& field : fields) {
        human += ' ';
        human.append(field.key);
        human += "=\"";
        human += escape(field.value, false);
        human += '"';
        if (!packed.empty()) packed += "; ";
        packed.append(field.key);
        packed += '=';
        packed += escape(field.value, true);
    }
    if (channel == Channel::Ui || channel == Channel::Action) {
        human += " page=\"" + escape(context, false) + '"';
    }
    human += '\n';

    char tsv_head[128]{};
    std::snprintf(tsv_head, sizeof(tsv_head), "%llu\t%s\t%llu\t%lu\t%s\t%s\t",
        static_cast<unsigned long long>(sequence), wall.c_str(), static_cast<unsigned long long>(us),
        static_cast<unsigned long>(tid), t_role, kChannelNames[index]);
    std::string tsv = tsv_head;
    tsv += escape(name, true);
    tsv += '\t';
    tsv += escape(context, true);
    tsv += '\t';
    tsv += packed;
    tsv += '\n';

    {
        std::lock_guard lock(g_mutex);
        g_recent.push_back(human);
        if (g_recent.size() > kRecentLines) g_recent.pop_front();
        if (!g_initialized) return;
        if (g_pending.size() >= kMaximumPending) {
            g_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        g_pending.push_back({channel, std::move(human), std::move(tsv)});
    }
    g_wakeup.notify_one();
}

class FileSet {
public:
    ~FileSet() { close(); }
    void close() {
        for (auto& handle : channels_) {
            if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            handle = nullptr;
        }
        for (auto* handle : {&all_, &tsv_}) {
            if (*handle && *handle != INVALID_HANDLE_VALUE) CloseHandle(*handle);
            *handle = nullptr;
        }
    }
    void write(const Pending& item) {
        append(all_, L"all.log", item.human, nullptr);
        append(tsv_, L"events.tsv", item.tsv,
            "seq\twall_time\tsession_us\tthread_id\tthread_role\tchannel\tevent\tpage\tfields\n");
        const auto index = static_cast<std::size_t>(item.channel);
        std::wstring file(kChannelNames[index], kChannelNames[index] + std::strlen(kChannelNames[index]));
        append(channels_[index], file + L".log", item.human, nullptr);
    }
    void flush() {
        for (auto handle : channels_) if (handle && handle != INVALID_HANDLE_VALUE) FlushFileBuffers(handle);
        if (all_ && all_ != INVALID_HANDLE_VALUE) FlushFileBuffers(all_);
        if (tsv_ && tsv_ != INVALID_HANDLE_VALUE) FlushFileBuffers(tsv_);
    }

private:
    void append(HANDLE& handle, const std::wstring& name, const std::string& line, const char* header) {
        if (!handle) {
            const auto path = g_session_dir + L"\\" + name;
            handle = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle != INVALID_HANDLE_VALUE && header) {
                LARGE_INTEGER size{};
                if (GetFileSizeEx(handle, &size) && size.QuadPart == 0) {
                    DWORD written{};
                    WriteFile(handle, header, static_cast<DWORD>(std::strlen(header)), &written, nullptr);
                }
            }
        }
        if (handle == INVALID_HANDLE_VALUE) return;
        DWORD written{};
        WriteFile(handle, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    }

    std::array<HANDLE, kChannelCount> channels_{};
    HANDLE all_{};
    HANDLE tsv_{};
};

void writer_loop() {
    set_thread_role("trace");
    FileSet files;
    auto last_flush = GetTickCount64();
    auto last_stats = GetTickCount64();
    for (;;) {
        std::deque<Pending> batch;
        bool stopping{};
        {
            std::unique_lock lock(g_mutex);
            g_wakeup.wait_for(lock, std::chrono::milliseconds(500),
                [] { return g_stopping || !g_pending.empty(); });
            batch.swap(g_pending);
            stopping = g_stopping;
        }
        for (const auto& item : batch) files.write(item);
        const auto now = GetTickCount64();
        if (!batch.empty() && now - last_flush >= 250) {
            files.flush();
            last_flush = now;
        }
        if (now - last_stats >= 5000) {
            if (g_native_dirty.exchange(false)) flush_native_stats();
            last_stats = now;
        }
        if (stopping) {
            std::lock_guard lock(g_mutex);
            if (g_pending.empty()) break;
        }
    }
    files.flush();
}

std::string session_header() {
    std::ostringstream out;
    out << "Squirtles VIper trace session\n";
    out << "session: " << g_session_name << '\n';
    out << "started: " << wall_clock() << " (local)\n";
    out << "built: " << __DATE__ << ' ' << __TIME__ << '\n';
    out << "process id: " << GetCurrentProcessId() << '\n';
    wchar_t exe[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    out << "process image: " << to_utf8(std::wstring_view(exe, length)) << '\n';
    HMODULE self{};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&session_header), &self)) {
        wchar_t dll[MAX_PATH]{};
        const DWORD dll_length = GetModuleFileNameW(self, dll, MAX_PATH);
        out << "trainer module: " << to_utf8(std::wstring_view(dll, dll_length)) << " @ "
            << hex(reinterpret_cast<std::uintptr_t>(self)) << '\n';
    }
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    if (const auto ntdll = GetModuleHandleW(L"ntdll.dll")) {
        if (const auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
            OSVERSIONINFOW version{sizeof(version)};
            if (fn(&version) == 0) {
                out << "windows: " << version.dwMajorVersion << '.' << version.dwMinorVersion << '.'
                    << version.dwBuildNumber << '\n';
            }
        }
    }
    SYSTEM_INFO system{};
    GetNativeSystemInfo(&system);
    out << "logical processors: " << system.dwNumberOfProcessors << '\n';
    MEMORYSTATUSEX memory{sizeof(memory)};
    if (GlobalMemoryStatusEx(&memory)) out << "physical memory MiB: " << memory.ullTotalPhys / (1024 * 1024) << '\n';
    out << "\nFiles in this folder:\n"
           "  all.log            every event, human readable\n"
           "  events.tsv         every event as a tab-separated row\n"
           "  <channel>.log      one file per channel\n"
           "  native_stats.tsv   per-Native call counts, timing, last args/return\n"
           "  state/             periodic and per-action game state snapshots\n"
           "  moddata/           mod-making dump (image, sections, imports, Native table, catalogs)\n"
           "\nLine format: wall time | +seconds since session start | #sequence | thread id + role | channel | event key=\"value\" ...\n";
    return out.str();
}

std::string dir_utf8(const std::wstring& path) { return to_utf8(path); }

bool write_file(const std::filesystem::path& path, std::string_view content) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) return false;
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(stream);
}

} // namespace

Field::Field(std::string_view k, float v) : key(k) {
    char buffer[48]{};
    std::snprintf(buffer, sizeof(buffer), "%.6g", static_cast<double>(v));
    value = buffer;
}

Field::Field(std::string_view k, double v) : key(k) {
    char buffer[48]{};
    std::snprintf(buffer, sizeof(buffer), "%.9g", v);
    value = buffer;
}

const char* channel_name(Channel channel) noexcept {
    const auto index = static_cast<std::size_t>(channel);
    return index < kChannelCount ? kChannelNames[index] : "?";
}

bool initialize() {
    std::lock_guard lock(g_mutex);
    if (g_initialized) return true;
    QueryPerformanceFrequency(&g_qpc_frequency);
    QueryPerformanceCounter(&g_qpc_start);
    for (auto& flag : g_enabled) flag.store(true);

    const auto local = local_app_data();
    if (local.empty()) return false;
    g_root = local + L"\\squirtlesviper";
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char name[64]{};
    std::snprintf(name, sizeof(name), "%04u%02u%02u-%02u%02u%02u-pid%lu",
        time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond,
        static_cast<unsigned long>(GetCurrentProcessId()));
    g_session_name = name;
    g_session_dir = g_root + L"\\trace\\" + std::wstring(g_session_name.begin(), g_session_name.end());
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(g_session_dir) / L"state", error);
    if (error) return false;
    write_file(std::filesystem::path(g_session_dir) / L"session.txt", session_header());
    write_file(std::filesystem::path(g_root) / L"trace" / L"LATEST.txt",
        g_session_name + "\n" + dir_utf8(g_session_dir) + "\n");
    g_stopping = false;
    g_initialized = true;
    g_writer = std::thread(writer_loop);
    return true;
}

void shutdown() {
    flush_native_stats();
    {
        std::lock_guard lock(g_mutex);
        if (!g_initialized) return;
        g_stopping = true;
    }
    g_wakeup.notify_one();
    if (g_writer.joinable()) g_writer.join();
    std::lock_guard lock(g_mutex);
    g_initialized = false;
}

void event(Channel channel, std::string_view name, std::initializer_list<Field> fields) {
    record(channel, name, fields);
}

void event(Channel channel, std::string_view name, const std::vector<Field>& fields) {
    record(channel, name, fields);
}

bool enabled(Channel channel) noexcept {
    const auto index = static_cast<std::size_t>(channel);
    return index < kChannelCount && g_enabled[index].load(std::memory_order_relaxed);
}

void set_enabled(Channel channel, bool value) noexcept {
    const auto index = static_cast<std::size_t>(channel);
    if (index < kChannelCount) g_enabled[index].store(value, std::memory_order_relaxed);
}

bool verbose_natives() noexcept { return g_verbose_natives.load(std::memory_order_relaxed); }
void set_verbose_natives(bool value) noexcept { g_verbose_natives.store(value, std::memory_order_relaxed); }

void set_thread_role(const char* role) noexcept { t_role = role ? role : "thread"; }
const char* thread_role() noexcept { return t_role; }

void set_ui_context(std::string_view page) {
    std::lock_guard lock(g_context_mutex);
    g_ui_context.assign(page);
}

std::wstring app_root() {
    std::lock_guard lock(g_mutex);
    if (!g_root.empty()) return g_root;
    const auto local = local_app_data();
    return local.empty() ? std::wstring{} : local + L"\\squirtlesviper";
}

std::wstring session_directory() {
    std::lock_guard lock(g_mutex);
    return g_session_dir;
}

std::string session_name() {
    std::lock_guard lock(g_mutex);
    return g_session_name;
}

std::uint64_t event_count() noexcept { return g_sequence.load(std::memory_order_relaxed); }
std::uint64_t dropped_count() noexcept { return g_dropped.load(std::memory_order_relaxed); }

std::vector<std::string> recent(std::size_t limit) {
    std::lock_guard lock(g_mutex);
    const auto count = (std::min)(limit, g_recent.size());
    return {g_recent.end() - static_cast<std::ptrdiff_t>(count), g_recent.end()};
}

bool write_session_file(std::wstring_view relative, std::string_view content) {
    const auto directory = session_directory();
    if (directory.empty()) return false;
    return write_file(std::filesystem::path(directory) / std::filesystem::path(relative), content);
}

bool write_root_file(std::wstring_view relative, std::string_view content) {
    const auto root = app_root();
    if (root.empty()) return false;
    return write_file(std::filesystem::path(root) / std::filesystem::path(relative), content);
}

void record_native(std::uint64_t hash, std::uintptr_t handler, const std::uint64_t* args, int arg_count,
                   const std::uint64_t* ret, std::uint64_t nanoseconds, const char* origin) noexcept {
    try {
        std::string arg_text;
        for (int i = 0; i < arg_count && i < 32; ++i) {
            if (i) arg_text += ',';
            arg_text += hex(args[i]);
        }
        const std::string ret_text = ret ? hex(ret[0]) + ',' + hex(ret[1]) : std::string("-");
        const auto ms = session_ms();
        bool emit{};
        std::uint64_t suppressed{};
        {
            std::lock_guard lock(g_native_mutex);
            auto& entry = g_natives[hash];
            auto& stat = entry.stat;
            if (!stat.calls) {
                stat.hash = hash;
                stat.first_ms = ms;
            }
            stat.handler = handler;
            ++stat.calls;
            stat.total_ns += nanoseconds;
            stat.max_ns = (std::max)(stat.max_ns, nanoseconds);
            stat.last_ms = ms;
            stat.last_args = arg_text;
            stat.last_return = ret_text;
            if (origin && stat.origins.find(origin) == std::string::npos && stat.origins.size() < 120) {
                if (!stat.origins.empty()) stat.origins += ',';
                stat.origins += origin;
            }
            if (ms - entry.window_start >= 1000) {
                entry.window_start = ms;
                entry.window_lines = 0;
            }
            if (g_verbose_natives.load(std::memory_order_relaxed) && entry.window_lines < kNativeLinesPerSecond) {
                ++entry.window_lines;
                emit = true;
                suppressed = entry.suppressed;
                entry.suppressed = 0;
            } else {
                ++entry.suppressed;
            }
        }
        g_native_dirty.store(true, std::memory_order_relaxed);
        if (!emit) return;
        const char* name = moddata::native_name(hash);
        record(Channel::Native, "native.call", std::initializer_list<Field>{
            {"hash", hex(hash, 16)},
            {"name", name ? name : "?"},
            {"handler", hex(handler)},
            {"rva", hex(handler && native_invoker_base() ? handler - native_invoker_base() : 0)},
            {"origin", origin ? origin : "?"},
            {"argc", arg_count},
            {"args", arg_text},
            {"ret", ret_text},
            {"us", static_cast<double>(nanoseconds) / 1000.0},
            {"suppressed_since_last", suppressed},
        });
    } catch (...) {
    }
}

void record_missing_native(std::uint64_t hash, const char* origin) noexcept {
    try {
        const char* name = moddata::native_name(hash);
        record(Channel::Native, "native.missing", std::initializer_list<Field>{
            {"hash", hex(hash, 16)}, {"name", name ? name : "?"}, {"origin", origin ? origin : "?"}});
    } catch (...) {
    }
}

std::vector<NativeStat> native_stats() {
    std::vector<NativeStat> result;
    {
        std::lock_guard lock(g_native_mutex);
        result.reserve(g_natives.size());
        for (const auto& [hash, entry] : g_natives) result.push_back(entry.stat);
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.calls > b.calls; });
    return result;
}

void flush_native_stats() {
    const auto stats = native_stats();
    if (stats.empty()) return;
    const auto base = native_invoker_base();
    std::ostringstream out;
    out << "hash\tname\thandler\trva\tcalls\ttotal_us\tavg_us\tmax_us\tfirst_ms\tlast_ms\torigins\tlast_args\tlast_return\n";
    for (const auto& stat : stats) {
        const char* name = moddata::native_name(stat.hash);
        out << hex(stat.hash, 16) << '\t' << (name ? name : "?") << '\t' << hex(stat.handler) << '\t'
            << hex(stat.handler && base ? stat.handler - base : 0) << '\t' << stat.calls << '\t'
            << stat.total_ns / 1000 << '\t' << (stat.calls ? stat.total_ns / stat.calls / 1000.0 : 0.0) << '\t'
            << stat.max_ns / 1000.0 << '\t' << stat.first_ms << '\t' << stat.last_ms << '\t' << stat.origins << '\t'
            << stat.last_args << '\t' << stat.last_return << '\n';
    }
    write_session_file(L"native_stats.tsv", out.str());
}

std::string hex(std::uint64_t value, int width) {
    char buffer[32]{};
    if (width > 0) std::snprintf(buffer, sizeof(buffer), "0x%0*llX", width, static_cast<unsigned long long>(value));
    else std::snprintf(buffer, sizeof(buffer), "0x%llX", static_cast<unsigned long long>(value));
    return buffer;
}

std::string hex_bytes(const void* data, std::size_t size, std::size_t limit) {
    static constexpr char digits[] = "0123456789ABCDEF";
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    const auto count = (std::min)(size, limit);
    std::string out;
    out.reserve(count * 3 + 8);
    for (std::size_t i = 0; i < count; ++i) {
        if (i) out += ' ';
        out += digits[bytes[i] >> 4];
        out += digits[bytes[i] & 15];
    }
    if (size > count) out += " ...";
    return out;
}

std::string to_utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
        nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr,
        nullptr);
    return result;
}

std::uint64_t session_ms() noexcept { return session_us() / 1000; }

} // namespace trace
