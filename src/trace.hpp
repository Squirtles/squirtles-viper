#pragma once

// Session journal. Every interaction, feature call, Native invocation, queue
// transition, memory access, window/input change and periodic state snapshot is
// recorded with wall time, monotonic time, thread and context, and written as
// plain text under %LOCALAPPDATA%\squirtlesviper\trace\<session>\.
//
//   all.log            every event, human readable
//   events.tsv         every event, one tab-separated row (machine readable)
//   <channel>.log      one file per channel (ui.log, native.log, ...)
//   native_stats.tsv   per-Native call counts and timing (rewritten periodically)
//   session.txt        build / process / OS header
//   state/latest.txt   most recent state snapshot
//   moddata/           mod-making dump (see moddata.hpp)

#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace trace {

enum class Channel : int {
    Lifecycle, // startup, shutdown, module load/unload
    Ui,        // widget interactions inside the menu
    Action,    // trainer feature calls and their results
    Status,    // feature status transitions
    Native,    // Native invocations (hash, handler, args, return, timing)
    Queue,     // script-thread queue push/drain
    Memory,    // raw memory reads, writes and pattern scans
    Lua,       // Lua script lifecycle, API calls, callbacks
    Window,    // menu show/hide, focus, minimize, DPI
    Input,     // hotkeys and mouse clicks
    State,     // periodic and action-triggered game state snapshots
    Log,       // mirror of the classic log
    Count,
};

[[nodiscard]] const char* channel_name(Channel channel) noexcept;

struct Field {
    std::string_view key;
    std::string value;
    Field(std::string_view k, std::string v) : key(k), value(std::move(v)) {}
    Field(std::string_view k, std::string_view v) : key(k), value(v) {}
    Field(std::string_view k, const char* v) : key(k), value(v ? v : "") {}
    Field(std::string_view k, bool v) : key(k), value(v ? "true" : "false") {}
    Field(std::string_view k, int v) : key(k), value(std::to_string(v)) {}
    Field(std::string_view k, unsigned v) : key(k), value(std::to_string(v)) {}
    Field(std::string_view k, long v) : key(k), value(std::to_string(v)) {}
    Field(std::string_view k, unsigned long v) : key(k), value(std::to_string(v)) {}
    Field(std::string_view k, long long v) : key(k), value(std::to_string(v)) {}
    Field(std::string_view k, unsigned long long v) : key(k), value(std::to_string(v)) {}
    Field(std::string_view k, float v);
    Field(std::string_view k, double v);
};

bool initialize();
void shutdown();

void event(Channel channel, std::string_view name, std::initializer_list<Field> fields = {});
void event(Channel channel, std::string_view name, const std::vector<Field>& fields);

[[nodiscard]] bool enabled(Channel channel) noexcept;
void set_enabled(Channel channel, bool value) noexcept;

// Verbose Native tracing writes one line per call (rate-limited per hash).
// Aggregate statistics are always collected.
[[nodiscard]] bool verbose_natives() noexcept;
void set_verbose_natives(bool value) noexcept;

// Names the calling thread in every event it records ("ui", "script", "lua", ...).
void set_thread_role(const char* role) noexcept;
[[nodiscard]] const char* thread_role() noexcept;

// UI context attached to Ui/Action events (current page).
void set_ui_context(std::string_view page);

[[nodiscard]] std::wstring app_root();          // %LOCALAPPDATA%\squirtlesviper
[[nodiscard]] std::wstring session_directory(); // ...\trace\<session>
[[nodiscard]] std::string session_name();
[[nodiscard]] std::uint64_t event_count() noexcept;
[[nodiscard]] std::uint64_t dropped_count() noexcept;
[[nodiscard]] std::vector<std::string> recent(std::size_t limit = 200);

// Writes a text file relative to the session directory (sub-directories are created).
bool write_session_file(std::wstring_view relative, std::string_view content);
// Writes a text file relative to app_root() (sub-directories are created).
bool write_root_file(std::wstring_view relative, std::string_view content);

// Native call statistics, fed by native_invoker.
void record_native(std::uint64_t hash, std::uintptr_t handler, const std::uint64_t* args, int arg_count,
                   const std::uint64_t* ret, std::uint64_t nanoseconds, const char* origin) noexcept;
void record_missing_native(std::uint64_t hash, const char* origin) noexcept;

struct NativeStat {
    std::uint64_t hash{};
    std::uintptr_t handler{};
    std::uint64_t calls{};
    std::uint64_t total_ns{};
    std::uint64_t max_ns{};
    std::uint64_t first_ms{};
    std::uint64_t last_ms{};
    std::string last_args;
    std::string last_return;
    std::string origins;
};
[[nodiscard]] std::vector<NativeStat> native_stats();
void flush_native_stats();

// Formatting helpers.
[[nodiscard]] std::string hex(std::uint64_t value, int width = 0);
[[nodiscard]] std::string hex_bytes(const void* data, std::size_t size, std::size_t limit = 64);
[[nodiscard]] std::string to_utf8(std::wstring_view text);
[[nodiscard]] std::uint64_t session_ms() noexcept;

} // namespace trace
