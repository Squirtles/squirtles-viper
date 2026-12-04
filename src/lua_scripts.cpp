#include "lua_scripts.hpp"

#include "logger.hpp"
#include "native_invoker.hpp"
#include "trace.hpp"
#include "moddata.hpp"
#include "process_memory.hpp"

#include <Windows.h>
#include <imgui.h>
#include <lua.hpp>
#include <lauxlib.h>
#include <lualib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <list>
#include <memory>
#include <mutex>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

namespace lua_scripts {
namespace {

constexpr std::size_t kScriptMemoryLimit = 16 * 1024 * 1024;
constexpr std::size_t kScriptFileLimit = 1024 * 1024;
constexpr auto kCallbackBudget = std::chrono::milliseconds(3);
constexpr auto kMinimumTickInterval = std::chrono::milliseconds(16);
constexpr auto kMaximumTickInterval = std::chrono::milliseconds(60000);
constexpr std::size_t kMaximumPendingEvents = 256;
constexpr std::size_t kMaximumPendingNativeCalls = 256;
constexpr std::size_t kMaximumPendingMemoryRequests = 128;
constexpr std::size_t kMaximumPendingScans = 8;

using NativePed = native_invoker::Ped;
struct NativeVector3 {
    float x{};
    float y{};
    float z{};
};

using NativeArgument = std::variant<bool, std::int8_t, std::uint8_t,
    std::int16_t, std::uint16_t, std::int32_t, std::uint32_t,
    std::int64_t, std::uint64_t, float, double,
    std::string, NativePed, NativeVector3>;

enum class NativeType {
    Void,
    Boolean,
    Int8,
    UInt8,
    Int16,
    UInt16,
    Int32,
    UInt32,
    Int64,
    UInt64,
    Float,
    Double,
    Pointer,
    String,
    Guid,
    Ped,
    Vector3
};

struct NativeSignature {
    std::uint64_t hash;
    std::vector<NativeType> arguments;
    NativeType result;
};

struct NativeCompletion {
    std::uint64_t script_id{};
    std::uint64_t request_id{};
    NativeType result_type{NativeType::Void};
    std::array<std::byte, 32> result{};
    const char* error{};
};

enum class MemoryOperation {
    Scan,
    Read,
    Write
};

struct MemoryRequest {
    MemoryOperation operation;
    std::uint64_t script_id{};
    int callback_ref{LUA_NOREF};
    NativeType type{NativeType::Void};
    std::uintptr_t address{};
    std::string bytes;
    std::string module;
    std::string section;
    process_memory::Pattern pattern;
    const char* error{};
};

struct MemoryQueue {
    std::size_t capacity;
    std::list<MemoryRequest> pending;
    std::size_t outstanding{};
};

struct Script;

struct ScriptTab {
    std::string title;
    int callback_ref{LUA_NOREF};
};

struct ScriptTick {
    std::chrono::milliseconds interval{};
    std::chrono::steady_clock::time_point next_run{};
    int callback_ref{LUA_NOREF};
};

struct ScriptEvent {
    std::string name;
    int callback_ref{LUA_NOREF};
};

struct ScriptNativeRequest {
    int callback_ref{LUA_NOREF};
};

struct Script {
    std::filesystem::path path;
    std::string name;
    std::string error;
    lua_State* state{};
    std::vector<ScriptTab> tabs;
    std::vector<ScriptTick> ticks;
    std::vector<ScriptEvent> events;
    std::unordered_map<std::uint64_t, ScriptNativeRequest> native_requests;
    std::size_t allocated{};
    std::uint64_t id{};
    std::uint64_t next_native_request{};
    std::uint64_t next_memory_request{};
    bool enabled{true};
    bool loading{};
    bool accepting_memory_requests{true};

    ~Script() {
        if (state) lua_close(state);
    }
};

std::vector<std::unique_ptr<Script>> g_scripts;
std::filesystem::path g_script_directory;
bool g_initialized{};
std::mutex g_scripts_mutex;
std::condition_variable g_scheduler_wakeup;
std::deque<std::string> g_pending_events;
std::mutex g_native_completion_mutex;
std::array<NativeCompletion, kMaximumPendingNativeCalls> g_native_completions;
std::size_t g_native_completion_head{};
std::size_t g_native_completion_count{};
std::atomic<std::size_t> g_outstanding_native_calls{};
std::mutex g_memory_mutex;
std::condition_variable g_memory_wakeup;
MemoryQueue g_scan_queue{kMaximumPendingScans};
MemoryQueue g_transfer_queue{kMaximumPendingMemoryRequests};
std::list<MemoryRequest> g_memory_completions;
std::atomic<bool> g_memory_stopping{true};
std::thread g_scan_worker;
std::thread g_transfer_worker;
std::uint64_t g_next_script_id{};
std::atomic<bool> g_scheduler_stop{};
std::thread g_scheduler;
thread_local std::chrono::steady_clock::time_point g_callback_deadline;

std::string path_utf8(const std::filesystem::path& path) {
    const auto wide = path.wstring();
    if (wide.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1,
        nullptr, 0, nullptr, nullptr);
    if (size <= 1) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, result.data(), size,
        nullptr, nullptr);
    result.resize(static_cast<std::size_t>(size - 1));
    return result;
}

void* script_allocator(void* user_data, void* pointer, std::size_t old_size,
                       std::size_t new_size) {
    auto& script = *static_cast<Script*>(user_data);
    if (!pointer) old_size = 0;
    if (new_size == 0) {
        std::free(pointer);
        script.allocated -= (std::min)(script.allocated, old_size);
        return nullptr;
    }
    const auto base = script.allocated - (std::min)(script.allocated, old_size);
    if (new_size > kScriptMemoryLimit - base) return nullptr;
    void* resized = std::realloc(pointer, new_size);
    if (resized) script.allocated = base + new_size;
    return resized;
}

void budget_hook(lua_State* state, lua_Debug*) {
    if (std::chrono::steady_clock::now() > g_callback_deadline) {
        luaL_error(state, "script callback exceeded its time budget");
    }
}

bool run_protected(Script& script, int argument_count, int result_count) {
    g_callback_deadline = std::chrono::steady_clock::now() + kCallbackBudget;
    lua_sethook(script.state, budget_hook, LUA_MASKCOUNT, 1000);
    const int result = lua_pcall(script.state, argument_count, result_count, 0);
    lua_sethook(script.state, nullptr, 0, 0);
    if (result == 0) return true;
    const char* message = lua_tostring(script.state, -1);
    script.error = message ? message : "unknown Lua error";
    trace::event(trace::Channel::Lua, "script.error", {{"script", script.name}, {"error", script.error}});
    squirtlesviper_log::write("Lua " + script.name + " failed: " + script.error);
    lua_pop(script.state, 1);
    script.enabled = false;
    return false;
}

Script* script_from_upvalue(lua_State* state) {
    return static_cast<Script*>(lua_touserdata(state, lua_upvalueindex(1)));
}

void push_script_closure(lua_State* state, Script& script, lua_CFunction function) {
    lua_pushlightuserdata(state, &script);
    lua_pushcclosure(state, function, 1);
}

int api_log(lua_State* state) {
    auto* script = script_from_upvalue(state);
    std::size_t length{};
    const char* message = luaL_checklstring(state, 1, &length);
    squirtlesviper_log::write("Lua " + script->name + ": " + std::string(message, length));
    return 0;
}

int api_register_tab(lua_State* state) {
    auto* script = script_from_upvalue(state);
    if (!script->loading) {
        lua_pushnil(state);
        lua_pushliteral(state, "register_tab is only available while loading a script");
        return 2;
    }
    if (!lua_isstring(state, 1) || !lua_isfunction(state, 2)) {
        lua_pushnil(state);
        lua_pushliteral(state, "register_tab expects a title and a function");
        return 2;
    }
    std::size_t length{};
    const char* title = luaL_checklstring(state, 1, &length);
    if (length == 0 || length > 64) {
        lua_pushnil(state);
        lua_pushliteral(state, "tab title must contain 1 to 64 bytes");
        return 2;
    }
    const std::string tab_title(title, length);
    const auto duplicate = std::find_if(script->tabs.begin(), script->tabs.end(),
        [&](const ScriptTab& tab) { return tab.title == tab_title; });
    if (duplicate != script->tabs.end()) {
        lua_pushnil(state);
        lua_pushliteral(state, "duplicate tab title");
        return 2;
    }
    lua_pushvalue(state, 2);
    script->tabs.push_back({tab_title, luaL_ref(state, LUA_REGISTRYINDEX)});
    return 0;
}

std::string_view lua_string_view(lua_State* state, int index) {
    if (lua_type(state, index) != LUA_TSTRING) return {};
    std::size_t length{};
    const char* text = lua_tolstring(state, index, &length);
    return {text, length};
}

bool parse_native_hash(lua_State* state, int index, std::uint64_t& hash) {
    if (lua_isinteger(state, index)) {
        // Lua hex literals use signed integers, including when bit 63 is set.
        hash = static_cast<std::uint64_t>(lua_tointeger(state, index));
        return hash != 0;
    }
    auto digits = lua_string_view(state, index);
    int base = 10;
    if (digits.starts_with("0x") || digits.starts_with("0X")) {
        digits.remove_prefix(2);
        base = 16;
    }
    if (digits.empty()) return false;
    const auto end = digits.data() + digits.size();
    const auto parsed = std::from_chars(digits.data(), end, hash, base);
    return parsed.ec == std::errc{} && parsed.ptr == end && hash != 0;
}

bool parse_native_type(lua_State* state, int index, NativeType& type,
                       bool allow_void) {
    const auto name = lua_string_view(state, index);
    if (allow_void && name == "void") type = NativeType::Void;
    else if (name == "bool" || name == "boolean") type = NativeType::Boolean;
    else if (name == "int8") type = NativeType::Int8;
    else if (name == "uint8" || name == "byte") type = NativeType::UInt8;
    else if (name == "int16" || name == "short") type = NativeType::Int16;
    else if (name == "uint16" || name == "ushort") type = NativeType::UInt16;
    else if (name == "int32" || name == "int") type = NativeType::Int32;
    else if (name == "uint32" || name == "uint") type = NativeType::UInt32;
    else if (name == "int64" || name == "long") type = NativeType::Int64;
    else if (name == "uint64" || name == "ulong") type = NativeType::UInt64;
    else if (name == "float" || name == "float32") type = NativeType::Float;
    else if (name == "double" || name == "float64") type = NativeType::Double;
    else if (name == "pointer" || name == "ptr" || name == "uintptr") type = NativeType::Pointer;
    else if (name == "string" || name == "cstring") type = NativeType::String;
    else if (name == "guid") type = NativeType::Guid;
    else if (name == "ped") type = NativeType::Ped;
    else if (name == "entity") type = NativeType::Guid;
    else if (name == "vector3" || name == "vec3") type = NativeType::Vector3;
    else return false;
    return true;
}

std::size_t native_type_slots(NativeType type) {
    if (type == NativeType::Guid || type == NativeType::Ped ||
        type == NativeType::Vector3) return 2;
    return type == NativeType::Void ? 0 : 1;
}

template<typename T>
const char* read_integer(lua_State* state, int index, NativeArgument& value) {
    if (!lua_isinteger(state, index)) return "expected a Lua integer";
    const auto integer = lua_tointeger(state, index);
    if (integer < static_cast<lua_Integer>(std::numeric_limits<T>::lowest()) ||
        integer > static_cast<lua_Integer>(std::numeric_limits<T>::max())) {
        return "integer is outside the declared type range";
    }
    value = static_cast<T>(integer);
    return nullptr;
}

bool read_address(lua_State* state, int index, std::uintptr_t& address) {
    std::uint64_t value{};
    if (lua_isinteger(state, index)) {
        value = static_cast<std::uint64_t>(lua_tointeger(state, index));
    } else if (!parse_native_hash(state, index, value)) {
        return false;
    }
    address = static_cast<std::uintptr_t>(value);
    return true;
}

const char* read_native_argument(lua_State* state, int index, NativeType type,
                                NativeArgument& value) {
    switch (type) {
        case NativeType::Boolean:
            if (!lua_isboolean(state, index)) return "expected a boolean";
            value = lua_toboolean(state, index) != 0;
            return nullptr;
        case NativeType::Int8: return read_integer<std::int8_t>(state, index, value);
        case NativeType::UInt8: return read_integer<std::uint8_t>(state, index, value);
        case NativeType::Int16: return read_integer<std::int16_t>(state, index, value);
        case NativeType::UInt16: return read_integer<std::uint16_t>(state, index, value);
        case NativeType::Int32: return read_integer<std::int32_t>(state, index, value);
        case NativeType::UInt32: return read_integer<std::uint32_t>(state, index, value);
        case NativeType::Int64:
            if (!lua_isinteger(state, index)) return "expected a Lua integer";
            value = static_cast<std::int64_t>(lua_tointeger(state, index));
            return nullptr;
        case NativeType::UInt64:
            if (lua_isinteger(state, index)) value = static_cast<std::uint64_t>(lua_tointeger(state, index));
            else {
                std::uint64_t address{};
                if (!parse_native_hash(state, index, address)) return "expected an unsigned integer or hexadecimal string";
                value = address;
            }
            return nullptr;
        case NativeType::Float:
        case NativeType::Double: {
            if (lua_type(state, index) != LUA_TNUMBER) return "expected a Lua number";
            const auto number = lua_tonumber(state, index);
            if (!std::isfinite(number)) return "number must be finite";
            if (type == NativeType::Float) {
                const auto converted = static_cast<float>(number);
                if (!std::isfinite(converted)) return "number is outside the float range";
                value = converted;
            } else {
                value = static_cast<double>(number);
            }
            return nullptr;
        }
        case NativeType::Pointer: {
            std::uintptr_t address{};
            if (!read_address(state, index, address)) return "expected an integer address or hexadecimal string";
            value = static_cast<std::uint64_t>(address);
            return nullptr;
        }
        case NativeType::String: {
            if (lua_type(state, index) != LUA_TSTRING) return "expected a string";
            std::size_t length{};
            const char* text = lua_tolstring(state, index, &length);
            value = std::string(text, length);
            return nullptr;
        }
        case NativeType::Ped:
        case NativeType::Guid: {
            if (!lua_istable(state, index)) return "expected a GUID array { low, high }";

            const int table_index = lua_absindex(state, index);
            lua_rawgeti(state, table_index, 1);
            lua_rawgeti(state, table_index, 2);
            if (!lua_isinteger(state, -2) || !lua_isinteger(state, -1)) {
                lua_pop(state, 2);
                return "GUID array elements 1 and 2 must be Lua integers";
            }

            value = NativePed{
                static_cast<std::uint64_t>(lua_tointeger(state, -2)),
                static_cast<std::uint64_t>(lua_tointeger(state, -1))
            };
            lua_pop(state, 2);
            return nullptr;
        }
        case NativeType::Vector3: {
            if (!lua_istable(state, index) || lua_rawlen(state, index) != 3) {
                return "expected a Vector3 table with three numeric elements";
            }
            NativeVector3 vector{};
            float* components[] = {&vector.x, &vector.y, &vector.z};
            for (int component = 0; component < 3; ++component) {
                lua_rawgeti(state, index, component + 1);
                if (lua_type(state, -1) != LUA_TNUMBER || !std::isfinite(lua_tonumber(state, -1))) {
                    lua_pop(state, 1);
                    return "Vector3 components must be finite numbers";
                }
                *components[component] = static_cast<float>(lua_tonumber(state, -1));
                if (!std::isfinite(*components[component])) {
                    lua_pop(state, 1);
                    return "Vector3 component is outside the float range";
                }
                lua_pop(state, 1);
            }
            value = vector;
            return nullptr;
        }
        case NativeType::Void: return "void is only a return type";
    }
    return "unsupported Native type";
}

int api_error(lua_State* state, const char* message) {
    lua_pushnil(state);
    lua_pushstring(state, message);
    return 2;
}

MemoryQueue& memory_queue(MemoryOperation operation) {
    return operation == MemoryOperation::Scan ? g_scan_queue : g_transfer_queue;
}

void memory_worker(MemoryQueue& queue) {
    trace::set_thread_role("memory");
    std::list<MemoryRequest> active;
    std::unique_lock lock(g_memory_mutex);
    for (;;) {
        g_memory_wakeup.wait(lock, [&] {
            return g_memory_stopping.load(std::memory_order_acquire) || !queue.pending.empty();
        });
        if (g_memory_stopping.load(std::memory_order_acquire)) return;

        active.splice(active.end(), queue.pending, queue.pending.begin());
        lock.unlock();
        auto& request = active.front();
        try {
            switch (request.operation) {
                case MemoryOperation::Scan:
                    request.error = process_memory::find_pattern(request.module, request.section,
                        request.pattern, g_memory_stopping, request.address);
                    break;
                case MemoryOperation::Read:
                    request.error = process_memory::read(request.address, request.bytes);
                    break;
                case MemoryOperation::Write:
                    request.error = process_memory::write(request.address, request.bytes);
                    break;
            }
        } catch (const std::bad_alloc&) {
            request.error = "could not allocate memory for the request";
        }
        lock.lock();
        g_memory_completions.splice(g_memory_completions.end(), active);
        g_scheduler_wakeup.notify_one();
    }
}

void cancel_queued_memory_requests() {
    std::lock_guard lock(g_memory_mutex);
    for (auto* queue : {&g_scan_queue, &g_transfer_queue}) {
        queue->outstanding -= queue->pending.size();
        queue->pending.clear();
    }
}

void stop_memory_workers() {
    {
        std::lock_guard lock(g_memory_mutex);
        g_memory_stopping.store(true, std::memory_order_release);
    }
    g_memory_wakeup.notify_all();
    if (g_scan_worker.joinable()) g_scan_worker.join();
    if (g_transfer_worker.joinable()) g_transfer_worker.join();
    std::lock_guard lock(g_memory_mutex);
    for (auto* queue : {&g_scan_queue, &g_transfer_queue}) {
        queue->pending.clear();
        queue->outstanding = 0;
    }
    g_memory_completions.clear();
}

void start_memory_workers() {
    g_memory_stopping.store(false, std::memory_order_release);
    try {
        g_scan_worker = std::thread(memory_worker, std::ref(g_scan_queue));
        g_transfer_worker = std::thread(memory_worker, std::ref(g_transfer_queue));
    } catch (const std::system_error&) {
        stop_memory_workers();
        squirtlesviper_log::write("Lua memory workers could not be started.");
    }
}

int enqueue_memory_request(lua_State* state, MemoryRequest request, int callback_index) {
    auto& script = *script_from_upvalue(state);
    if (!script.accepting_memory_requests) return api_error(state, "Lua script is unloading");
    request.script_id = script.id;
    lua_pushvalue(state, callback_index);
    const int callback_ref = luaL_ref(state, LUA_REGISTRYINDEX);
    request.callback_ref = callback_ref;

    const char* error{};
    {
        std::lock_guard lock(g_memory_mutex);
        auto& queue = memory_queue(request.operation);
        if (g_memory_stopping.load(std::memory_order_acquire)) {
            error = "memory runtime is unavailable";
        } else if (queue.outstanding >= queue.capacity) {
            error = "too many memory requests are pending";
        } else {
            try {
                queue.pending.push_back(std::move(request));
                ++queue.outstanding;
            } catch (const std::bad_alloc&) {
                error = "could not allocate memory for the request";
            }
        }
    }
    if (error) {
        luaL_unref(state, LUA_REGISTRYINDEX, callback_ref);
        return api_error(state, error);
    }
    g_memory_wakeup.notify_all();
    lua_pushboolean(state, true);
    lua_pushinteger(state, static_cast<lua_Integer>(++script.next_memory_request));
    return 2;
}

bool valid_scan_name(std::string_view name, std::size_t max_size) {
    return !name.empty() && name.size() <= max_size && name.find('\0') == std::string_view::npos;
}

int api_find_pattern(lua_State* state) {
    if (lua_gettop(state) != 4 || !lua_isfunction(state, 4)) {
        return api_error(state, "find_pattern expects module, section, pattern, and callback");
    }
    const auto module = lua_string_view(state, 1);
    const auto section = lua_string_view(state, 2);
    const auto text = lua_string_view(state, 3);
    if (!valid_scan_name(module, 1024) || !valid_scan_name(section, IMAGE_SIZEOF_SHORT_NAME)) {
        return api_error(state, "invalid module or PE section name");
    }
    if (text.size() > 4 * process_memory::max_pattern_size) {
        return api_error(state, "pattern text is too long");
    }
    try {
        auto pattern = process_memory::parse_pattern(text);
        if (!pattern) return api_error(state, "expected a pattern of hex bytes and ?? wildcards");
        MemoryRequest request{MemoryOperation::Scan};
        request.module = module;
        request.section = section;
        request.pattern = std::move(*pattern);
        return enqueue_memory_request(state, std::move(request), 4);
    } catch (const std::bad_alloc&) {
        return api_error(state, "could not allocate memory for the request");
    }
}

std::size_t memory_type_size(NativeType type) {
    switch (type) {
        case NativeType::Boolean:
        case NativeType::Int8:
        case NativeType::UInt8: return 1;
        case NativeType::Int16:
        case NativeType::UInt16: return 2;
        case NativeType::Int32:
        case NativeType::UInt32:
        case NativeType::Float: return 4;
        case NativeType::Int64:
        case NativeType::UInt64:
        case NativeType::Double:
        case NativeType::Pointer: return 8;
        default: return 0;
    }
}

int api_memory_transfer(lua_State* state, MemoryOperation operation) {
    const bool writing = operation == MemoryOperation::Write;
    const bool raw_bytes = lua_string_view(state, 2) == "bytes";
    const int callback_index = writing || raw_bytes ? 4 : 3;
    if (lua_gettop(state) != callback_index || !lua_isfunction(state, callback_index)) {
        return api_error(state, "invalid memory arguments or missing callback");
    }
    MemoryRequest request{operation};
    if (!read_address(state, 1, request.address) || !request.address) {
        return api_error(state, "expected a nonzero integer address or uint64 string");
    }
    std::size_t size{};
    std::string_view input;
    if (raw_bytes) {
        if (writing) {
            input = lua_string_view(state, 3);
            size = input.size();
        } else if (lua_isinteger(state, 3)) {
            const auto length = lua_tointeger(state, 3);
            if (length > 0 && length <= static_cast<lua_Integer>(process_memory::max_transfer_size)) {
                size = static_cast<std::size_t>(length);
            }
        }
        if (size == 0 || size > process_memory::max_transfer_size) {
            return api_error(state, "byte transfers require 1 to 65536 bytes");
        }
    } else {
        if (!parse_native_type(state, 2, request.type, false) ||
            !(size = memory_type_size(request.type))) {
            return api_error(state, "unsupported memory type");
        }
    }
    try {
        if (!writing) {
            request.bytes.resize(size);
        } else if (raw_bytes) {
            request.bytes = input;
        } else {
            NativeArgument value;
            if (const char* error = read_native_argument(state, 3, request.type, value)) {
                return api_error(state, error);
            }
            request.bytes.resize(size);
            if (request.type == NativeType::Boolean) {
                request.bytes[0] = std::get<bool>(value) ? 1 : 0;
            } else {
                std::visit([&](const auto& scalar) {
                    if constexpr (std::is_arithmetic_v<std::decay_t<decltype(scalar)>>) {
                        std::memcpy(request.bytes.data(), &scalar, sizeof(scalar));
                    }
                }, value);
            }
        }
        return enqueue_memory_request(state, std::move(request), callback_index);
    } catch (const std::bad_alloc&) {
        return api_error(state, "could not allocate memory for the request");
    }
}

int api_memory_read(lua_State* state) {
    return api_memory_transfer(state, MemoryOperation::Read);
}

int api_memory_write(lua_State* state) {
    return api_memory_transfer(state, MemoryOperation::Write);
}

// squirtlesviper.native.name(hash) -> name or nil
int api_native_name(lua_State* state) {
    std::uint64_t hash{};
    if (!parse_native_hash(state, 1, hash)) return api_error(state, "hash must be a nonzero Lua integer or uint64 string");
    const char* name = moddata::native_name(hash);
    if (name) lua_pushstring(state, name);
    else lua_pushnil(state);
    return 1;
}

// squirtlesviper.native.signature(hash) -> { namespace, rva, argc, slots = {...}, returns, available } or nil
int api_native_signature(lua_State* state) {
    std::uint64_t hash{};
    if (!parse_native_hash(state, 1, hash)) return api_error(state, "hash must be a nonzero Lua integer or uint64 string");
    const auto* signature = moddata::native_signature(hash);
    if (!signature) {
        lua_pushnil(state);
        return 1;
    }
    lua_createtable(state, 0, 6);
    lua_pushstring(state, signature->name_space.c_str());
    lua_setfield(state, -2, "namespace");
    lua_pushinteger(state, static_cast<lua_Integer>(signature->rva));
    lua_setfield(state, -2, "rva");
    lua_pushinteger(state, signature->argc);
    lua_setfield(state, -2, "argc");
    lua_createtable(state, static_cast<int>(signature->args.size()), 0);
    for (std::size_t i = 0; i < signature->args.size(); ++i) {
        lua_pushstring(state, signature->args[i].c_str());
        lua_rawseti(state, -2, static_cast<lua_Integer>(i + 1));
    }
    lua_setfield(state, -2, "slots");
    lua_pushstring(state, signature->returns.c_str());
    lua_setfield(state, -2, "returns");
    lua_pushboolean(state, native_invoker::ready() && native_invoker::find_handler(hash) != nullptr);
    lua_setfield(state, -2, "available");
    return 1;
}

int api_native_invoke(lua_State* state) {
    constexpr int signature_index = 2;
    constexpr int values_index = 3;
    constexpr int callback_index = 4;
    if (lua_gettop(state) != callback_index || !lua_isfunction(state, callback_index)) {
        return api_error(state, "invoke expects hash, signature, arguments, and callback");
    }
    std::uint64_t hash{};
    if (!parse_native_hash(state, 1, hash)) {
        return api_error(state, "hash must be a nonzero Lua integer or uint64 string");
    }

    if (!lua_istable(state, signature_index) || !lua_istable(state, values_index)) {
        return api_error(state, "signature and argument values must be tables");
    }

    NativeSignature signature{hash, {}, NativeType::Void};
    lua_pushliteral(state, "returns");
    lua_rawget(state, signature_index);
    const bool has_return_type = parse_native_type(state, -1, signature.result, true);
    lua_pop(state, 1);
    if (!has_return_type) return api_error(state, "signature returns contains an unsupported type");

    lua_pushliteral(state, "args");
    lua_rawget(state, signature_index);
    if (!lua_istable(state, -1)) {
        lua_pop(state, 1);
        return api_error(state, "signature args must be an array of type names");
    }
    const auto argument_count = lua_rawlen(state, -1);
    if (argument_count > native_invoker::CallContext::max_argument_slots ||
        lua_rawlen(state, values_index) != argument_count) {
        lua_pop(state, 1);
        return api_error(state, "argument counts exceed the Native call limits or do not match");
    }
    std::size_t total_slots{};
    for (std::size_t i = 0; i < argument_count; ++i) {
        const auto index = static_cast<lua_Integer>(i + 1);
        lua_rawgeti(state, -1, index);
        NativeType type{};
        const bool type_matches = parse_native_type(state, -1, type, false);
        lua_pop(state, 1);
        if (!type_matches) {
            lua_pop(state, 1);
            return api_error(state, "signature args contains an unsupported type");
        }
        signature.arguments.push_back(type);
        total_slots += native_type_slots(type);
    }
    if (total_slots > native_invoker::CallContext::max_argument_slots) {
        lua_pop(state, 1);
        return api_error(state, "signature exceeds the Native call slot limit");
    }
    if (lua_rawlen(state, values_index) != signature.arguments.size()) {
        lua_pop(state, 1);
        return api_error(state, "argument counts do not match the Native signature");
    }
    std::vector<NativeArgument> arguments(argument_count);
    for (std::size_t i = 0; i < signature.arguments.size(); ++i) {
        const auto index = static_cast<lua_Integer>(i + 1);

        lua_rawgeti(state, values_index, index);
        const char* error = read_native_argument(state, -1, signature.arguments[i], arguments[i]);
        lua_pop(state, 1);
        if (error) {
            lua_pop(state, 1);
            return api_error(state, error);
        }
    }
    if (!native_invoker::ready() || !native_invoker::find_handler(hash)) {
        return api_error(state, "Native handler is unavailable for this game build");
    }

    auto& script = *script_from_upvalue(state);
    if (g_outstanding_native_calls.load(std::memory_order_acquire) >= kMaximumPendingNativeCalls) {
        return api_error(state, "too many Native calls are pending");
    }
    lua_pushvalue(state, callback_index);
    const int callback_ref = luaL_ref(state, LUA_REGISTRYINDEX);
    const auto request_id = ++script.next_native_request;
    script.native_requests.emplace(request_id, ScriptNativeRequest{callback_ref});
    g_outstanding_native_calls.fetch_add(1, std::memory_order_acq_rel);

    if (!native_invoker::queue([signature = std::move(signature), arguments = std::move(arguments),
                                script_id = script.id, request_id] {
        NativeCompletion completion;
        completion.script_id = script_id;
        completion.request_id = request_id;
        completion.result_type = signature.result;
        const auto handler = native_invoker::ready() ? native_invoker::find_handler(signature.hash) : nullptr;
        if (handler) {
            native_invoker::CallContext context;
            for (const auto& argument : arguments) {
                std::visit([&](const auto& value) {
                    using Value = std::decay_t<decltype(value)>;
                    if constexpr (std::is_same_v<Value, std::string>) {
                        context.push(reinterpret_cast<std::uintptr_t>(value.c_str()));
                    } else {
                        context.push(value);
                    }
                }, argument);
            }
            const bool tracing = native_invoker::call_tracing();
            const auto started = tracing ? native_invoker::ticks() : 0;
            handler(&context);
            if (tracing) native_invoker::record_call(signature.hash, handler, context, started, "lua");
            switch (signature.result) {
                case NativeType::Boolean: {
                    const auto result = context.result<bool>();
                    std::memcpy(completion.result.data(), &result, sizeof(result));
                    break;
                }
                case NativeType::Int8: { const auto r = context.result<std::int8_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::UInt8: { const auto r = context.result<std::uint8_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Int16: { const auto r = context.result<std::int16_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::UInt16: { const auto r = context.result<std::uint16_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Int32: { const auto r = context.result<std::int32_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::UInt32: { const auto r = context.result<std::uint32_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Int64: { const auto r = context.result<std::int64_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::UInt64: { const auto r = context.result<std::uint64_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Float: { const auto r = context.result<float>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Double: { const auto r = context.result<double>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Pointer: { const auto r = context.result<std::uintptr_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Guid:
                case NativeType::Ped: { const auto r = context.result<NativePed>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Vector3: { const auto r = context.result<NativeVector3>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::String: { const auto r = context.result<std::uintptr_t>(); std::memcpy(completion.result.data(), &r, sizeof(r)); break; }
                case NativeType::Void: break;
            }
        } else {
            completion.error = "Native handler became unavailable before execution";
        }
        {
            std::lock_guard lock(g_native_completion_mutex);
            const auto index = (g_native_completion_head + g_native_completion_count) %
                g_native_completions.size();
            g_native_completions[index] = completion;
            ++g_native_completion_count;
        }
        g_scheduler_wakeup.notify_one();
    })) {
        script.native_requests.erase(request_id);
        luaL_unref(state, LUA_REGISTRYINDEX, callback_ref);
        g_outstanding_native_calls.fetch_sub(1, std::memory_order_acq_rel);
        return api_error(state, "Native request could not be queued");
    }

    lua_pushboolean(state, true);
    lua_pushinteger(state, static_cast<lua_Integer>(request_id));
    return 2;
}

int api_on_tick(lua_State* state) {
    auto* script = script_from_upvalue(state);
    if (!script->loading) {
        lua_pushnil(state);
        lua_pushliteral(state, "on_tick is only available while loading a script");
        return 2;
    }
    if (!lua_isinteger(state, 1) || !lua_isfunction(state, 2)) {
        lua_pushnil(state);
        lua_pushliteral(state, "on_tick expects an integer interval and a function");
        return 2;
    }
    const auto interval = lua_tointeger(state, 1);
    if (interval < kMinimumTickInterval.count() || interval > kMaximumTickInterval.count()) {
        lua_pushnil(state);
        lua_pushliteral(state, "on_tick interval must be between 16 and 60000 ms");
        return 2;
    }
    lua_pushvalue(state, 2);
    const int callback_ref = luaL_ref(state, LUA_REGISTRYINDEX);
    const auto duration = std::chrono::milliseconds(interval);
    script->ticks.push_back({duration, std::chrono::steady_clock::now() + duration,
        callback_ref});
    lua_pushboolean(state, true);
    return 1;
}

int api_on_event(lua_State* state) {
    auto* script = script_from_upvalue(state);
    if (!script->loading) {
        lua_pushnil(state);
        lua_pushliteral(state, "on_event is only available while loading a script");
        return 2;
    }
    if (!lua_isstring(state, 1) || !lua_isfunction(state, 2)) {
        lua_pushnil(state);
        lua_pushliteral(state, "on_event expects an event name and a function");
        return 2;
    }
    std::size_t length{};
    const char* event_name = lua_tolstring(state, 1, &length);
    const std::string_view name(event_name, length);
    if (name != "menu.open" && name != "menu.close") {
        lua_pushnil(state);
        lua_pushliteral(state, "supported events are menu.open and menu.close");
        return 2;
    }
    lua_pushvalue(state, 2);
    const int callback_ref = luaL_ref(state, LUA_REGISTRYINDEX);
    script->events.push_back({std::string(name), callback_ref});
    lua_pushboolean(state, true);
    return 1;
}

int ui_text(lua_State* state) {
    std::size_t length{};
    const char* value = luaL_checklstring(state, 1, &length);
    ImGui::TextUnformatted(value, value + length);
    return 0;
}

int ui_button(lua_State* state) {
    std::size_t length{};
    const char* label = luaL_checklstring(state, 1, &length);
    const std::string text(label, length);
    const bool clicked = ImGui::Button(text.c_str());
    if (clicked) trace::event(trace::Channel::Ui, "lua.button.click", {{"label", text}});
    lua_pushboolean(state, clicked);
    return 1;
}

int ui_checkbox(lua_State* state) {
    std::size_t length{};
    const char* label = luaL_checklstring(state, 1, &length);
    bool value = lua_toboolean(state, 2) != 0;
    const bool changed = ImGui::Checkbox(std::string(label, length).c_str(), &value);
    if (changed) trace::event(trace::Channel::Ui, "lua.checkbox.change",
        {{"label", std::string(label, length)}, {"value", value}});
    lua_pushboolean(state, changed);
    lua_pushboolean(state, value);
    return 2;
}

int ui_slider_int(lua_State* state) {
    std::size_t length{};
    const char* label = luaL_checklstring(state, 1, &length);
    int value = static_cast<int>(luaL_checkinteger(state, 2));
    const int minimum = static_cast<int>(luaL_checkinteger(state, 3));
    const int maximum = static_cast<int>(luaL_checkinteger(state, 4));
    if (minimum > maximum) return luaL_error(state, "slider minimum exceeds maximum");
    const bool changed = ImGui::SliderInt(std::string(label, length).c_str(), &value, minimum, maximum);
    if (ImGui::IsItemDeactivatedAfterEdit()) trace::event(trace::Channel::Ui, "lua.slider.commit",
        {{"label", std::string(label, length)}, {"value", value}});
    lua_pushboolean(state, changed);
    lua_pushinteger(state, value);
    return 2;
}

int ui_separator(lua_State*) {
    ImGui::Separator();
    return 0;
}

void add_api_function(lua_State* state, Script& script, const char* name,
                      lua_CFunction function) {
    push_script_closure(state, script, function);
    lua_setfield(state, -2, name);
}

void register_api(Script& script) {
    auto* state = script.state;
    lua_newtable(state);
    add_api_function(state, script, "log", api_log);
    add_api_function(state, script, "register_tab", api_register_tab);
    add_api_function(state, script, "on_tick", api_on_tick);
    add_api_function(state, script, "on_event", api_on_event);

    lua_newtable(state);
    add_api_function(state, script, "invoke", api_native_invoke);
    add_api_function(state, script, "name", api_native_name);
    add_api_function(state, script, "signature", api_native_signature);
    lua_setfield(state, -2, "native");

    lua_newtable(state);
    add_api_function(state, script, "find_pattern", api_find_pattern);
    add_api_function(state, script, "read", api_memory_read);
    add_api_function(state, script, "write", api_memory_write);
    lua_setfield(state, -2, "memory");

    lua_setglobal(state, "squirtlesviper");
}

void register_ui_api(lua_State* state) {
    lua_newtable(state);
    lua_pushcfunction(state, ui_text);
    lua_setfield(state, -2, "text");
    lua_pushcfunction(state, ui_button);
    lua_setfield(state, -2, "button");
    lua_pushcfunction(state, ui_checkbox);
    lua_setfield(state, -2, "checkbox");
    lua_pushcfunction(state, ui_slider_int);
    lua_setfield(state, -2, "slider_int");
    lua_pushcfunction(state, ui_separator);
    lua_setfield(state, -2, "separator");
}

void remove_global(lua_State* state, const char* name) {
    lua_pushnil(state);
    lua_setglobal(state, name);
}

bool load_script(std::unique_ptr<Script>& script) {
    script->state = lua_newstate(script_allocator, script.get());
    if (!script->state) {
        script->error = "could not create Lua state within the memory limit";
        return false;
    }
    luaL_requiref(script->state, "_G", luaopen_base, 1);
    lua_pop(script->state, 1);
    luaL_requiref(script->state, "table", luaopen_table, 1);
    lua_pop(script->state, 1);
    luaL_requiref(script->state, "string", luaopen_string, 1);
    lua_pop(script->state, 1);
    luaL_requiref(script->state, "math", luaopen_math, 1);
    lua_pop(script->state, 1);
    luaL_requiref(script->state, "utf8", luaopen_utf8, 1);
    lua_pop(script->state, 1);
    for (const char* name : {"io", "os", "package", "require", "debug", "dofile",
                              "loadfile", "loadstring", "load", "coroutine"}) {
        remove_global(script->state, name);
    }
    register_api(*script);

    std::ifstream file(script->path, std::ios::binary);
    if (!file) {
        script->error = "could not open script file";
        return false;
    }
    file.seekg(0, std::ios::end);
    const auto length = file.tellg();
    if (length < 0 || static_cast<std::uint64_t>(length) > kScriptFileLimit) {
        script->error = "script file exceeds the 1 MiB limit";
        return false;
    }
    std::string source(static_cast<std::size_t>(length), '\0');
    file.seekg(0, std::ios::beg);
    if (!source.empty() && !file.read(source.data(), static_cast<std::streamsize>(source.size()))) {
        script->error = "could not read script file";
        return false;
    }
    script->loading = true;
    if (luaL_loadbufferx(script->state, source.data(), source.size(), script->name.c_str(), "t") != 0 ||
        !run_protected(*script, 0, 0)) {
        script->loading = false;
        if (script->error.empty()) {
            const char* message = lua_tostring(script->state, -1);
            script->error = message ? message : "script could not be compiled";
            lua_pop(script->state, 1);
        }
        return false;
    }
    script->loading = false;
    trace::event(trace::Channel::Lua, "script.loaded", {
        {"script", script->name},
        {"tabs", static_cast<unsigned long long>(script->tabs.size())},
        {"timers", static_cast<unsigned long long>(script->ticks.size())},
        {"events", static_cast<unsigned long long>(script->events.size())},
        {"bytes", static_cast<unsigned long long>(source.size())},
    });
    squirtlesviper_log::write("Loaded Lua script " + script->name + " (" +
        std::to_string(script->tabs.size()) + " tab(s), " +
        std::to_string(script->ticks.size()) + " timer(s), " +
        std::to_string(script->events.size()) + " event(s)).");
    return true;
}

void load_all_scripts() {
    for (auto& script : g_scripts) script->accepting_memory_requests = false;
    cancel_queued_memory_requests();
    g_scripts.clear();
    std::error_code error;
    std::filesystem::directory_iterator entry(g_script_directory, error);
    if (error) {
        squirtlesviper_log::write("Lua scripts directory could not be read.");
        return;
    }
    for (const auto& file : entry) {
        if (!file.is_regular_file(error) || error || file.path().extension() != L".lua") continue;
        auto script = std::make_unique<Script>();
        script->id = ++g_next_script_id;
        script->path = file.path();
        script->name = path_utf8(file.path().filename());
        load_script(script);
        if (!script->error.empty()) {
            squirtlesviper_log::write("Lua " + script->name + " failed to load: " + script->error);
        }
        g_scripts.push_back(std::move(script));
    }
}

void invoke_tab(Script& script, const ScriptTab& tab) {
    lua_rawgeti(script.state, LUA_REGISTRYINDEX, tab.callback_ref);
    register_ui_api(script.state);
    if (!run_protected(script, 1, 0)) return;
}

void invoke_tick(Script& script, const ScriptTick& tick) {
    lua_rawgeti(script.state, LUA_REGISTRYINDEX, tick.callback_ref);
    run_protected(script, 0, 0);
}

void invoke_event(Script& script, const ScriptEvent& event) {
    trace::event(trace::Channel::Lua, "script.event", {{"script", script.name}, {"event", event.name}});
    lua_rawgeti(script.state, LUA_REGISTRYINDEX, event.callback_ref);
    lua_pushlstring(script.state, event.name.data(), event.name.size());
    run_protected(script, 1, 0);
}

void push_typed_result(lua_State* state, NativeType type, const void* data) {
    const auto push_integer = [&](auto tag) {
        using Value = decltype(tag);
        Value value{};
        std::memcpy(&value, data, sizeof(value));
        lua_pushinteger(state, static_cast<lua_Integer>(value));
    };
    switch (type) {
        case NativeType::Boolean: {
            lua_pushboolean(state, *static_cast<const unsigned char*>(data) != 0);
            break;
        }
        case NativeType::Int8: push_integer(std::int8_t{}); break;
        case NativeType::UInt8: push_integer(std::uint8_t{}); break;
        case NativeType::Int16: push_integer(std::int16_t{}); break;
        case NativeType::UInt16: push_integer(std::uint16_t{}); break;
        case NativeType::Int32: push_integer(std::int32_t{}); break;
        case NativeType::UInt32: push_integer(std::uint32_t{}); break;
        case NativeType::Int64: push_integer(std::int64_t{}); break;
        case NativeType::UInt64: push_integer(std::uint64_t{}); break;
        case NativeType::Pointer:
        case NativeType::String: push_integer(std::uintptr_t{}); break;
        case NativeType::Float: {
            float value{};
            std::memcpy(&value, data, sizeof(value));
            lua_pushnumber(state, value);
            break;
        }
        case NativeType::Double: {
            double value{};
            std::memcpy(&value, data, sizeof(value));
            lua_pushnumber(state, value);
            break;
        }
        case NativeType::Guid:
        case NativeType::Ped: {
            NativePed guid{};
            std::memcpy(&guid, data, sizeof(guid));
            lua_createtable(state, 2, 0);
            lua_pushinteger(state, static_cast<lua_Integer>(guid.Low));
            lua_rawseti(state, -2, 1);
            lua_pushinteger(state, static_cast<lua_Integer>(guid.High));
            lua_rawseti(state, -2, 2);
            break;
        }
        case NativeType::Vector3: {
            NativeVector3 value{};
            std::memcpy(&value, data, sizeof(value));
            lua_createtable(state, 3, 0);
            lua_pushnumber(state, value.x);
            lua_rawseti(state, -2, 1);
            lua_pushnumber(state, value.y);
            lua_rawseti(state, -2, 2);
            lua_pushnumber(state, value.z);
            lua_rawseti(state, -2, 3);
            break;
        }
        case NativeType::Void: break;
    }
}

int deliver_native_completion(lua_State* state) {
    const auto& completion = *static_cast<const NativeCompletion*>(lua_touserdata(state, 1));
    const auto callback_ref = lua_tointeger(state, 2);
    lua_rawgeti(state, LUA_REGISTRYINDEX, callback_ref);
    lua_pushboolean(state, completion.error == nullptr);
    int argument_count = 1;
    if (completion.error) {
        lua_pushstring(state, completion.error);
        ++argument_count;
    } else if (completion.result_type != NativeType::Void) {
        push_typed_result(state, completion.result_type, completion.result.data());
        ++argument_count;
    }
    lua_call(state, argument_count, 0);
    return 0;
}

void process_native_completions() {
    std::array<NativeCompletion, kMaximumPendingNativeCalls> completions;
    std::size_t count{};
    {
        std::lock_guard lock(g_native_completion_mutex);
        count = g_native_completion_count;
        for (std::size_t i = 0; i < count; ++i) {
            const auto index = (g_native_completion_head + i) % g_native_completions.size();
            completions[i] = std::move(g_native_completions[index]);
            g_native_completions[index] = NativeCompletion{};
        }
        g_native_completion_head = (g_native_completion_head + count) %
            g_native_completions.size();
        g_native_completion_count = 0;
    }

    for (std::size_t i = 0; i < count; ++i) {
        auto& completion = completions[i];
        g_outstanding_native_calls.fetch_sub(1, std::memory_order_acq_rel);
        const auto script_it = std::find_if(g_scripts.begin(), g_scripts.end(),
            [&](const auto& script) { return script->id == completion.script_id; });
        if (script_it == g_scripts.end()) continue;
        auto& script = **script_it;
        const auto request_it = script.native_requests.find(completion.request_id);
        if (request_it == script.native_requests.end()) continue;
        const int callback_ref = request_it->second.callback_ref;
        script.native_requests.erase(request_it);
        if (script.enabled && script.state) {
            lua_pushcfunction(script.state, deliver_native_completion);
            lua_pushlightuserdata(script.state, &completion);
            lua_pushinteger(script.state, callback_ref);
            run_protected(script, 2, 0);
        }
        if (script.state) luaL_unref(script.state, LUA_REGISTRYINDEX, callback_ref);
    }
}

int deliver_memory_completion(lua_State* state) {
    const auto& request = *static_cast<const MemoryRequest*>(lua_touserdata(state, 1));
    lua_rawgeti(state, LUA_REGISTRYINDEX, request.callback_ref);
    lua_pushboolean(state, request.error == nullptr);
    int argument_count = 2;
    if (request.error) {
        lua_pushstring(state, request.error);
    } else if (request.operation == MemoryOperation::Scan) {
        lua_pushinteger(state, static_cast<lua_Integer>(request.address));
    } else if (request.operation == MemoryOperation::Write) {
        argument_count = 1;
    } else if (request.type == NativeType::Void) {
        lua_pushlstring(state, request.bytes.data(), request.bytes.size());
    } else {
        push_typed_result(state, request.type, request.bytes.data());
    }
    lua_call(state, argument_count, 0);
    return 0;
}

void process_memory_completions() {
    std::list<MemoryRequest> completions;
    {
        std::lock_guard lock(g_memory_mutex);
        for (const auto& request : g_memory_completions) --memory_queue(request.operation).outstanding;
        completions.splice(completions.end(), g_memory_completions);
    }
    for (auto& request : completions) {
        const auto script_it = std::find_if(g_scripts.begin(), g_scripts.end(),
            [&](const auto& script) { return script->id == request.script_id; });
        if (script_it == g_scripts.end()) continue;
        auto& script = **script_it;
        if (script.enabled && script.state && script.error.empty()) {
            lua_pushcfunction(script.state, deliver_memory_completion);
            lua_pushlightuserdata(script.state, &request);
            run_protected(script, 1, 0);
        }
        if (script.state) luaL_unref(script.state, LUA_REGISTRYINDEX, request.callback_ref);
    }
}

void scheduler_loop() {
    trace::set_thread_role("lua");
    std::unique_lock lock(g_scripts_mutex);
    while (!g_scheduler_stop.load(std::memory_order_acquire)) {
        process_native_completions();
        process_memory_completions();
        while (!g_pending_events.empty()) {
            auto event_name = std::move(g_pending_events.front());
            g_pending_events.pop_front();
            for (auto& script : g_scripts) {
                if (!script->enabled || !script->state) continue;
                for (const auto& event : script->events) {
                    if (event.name == event_name) invoke_event(*script, event);
                    if (!script->enabled) break;
                }
            }
        }

        const auto now = std::chrono::steady_clock::now();
        for (auto& script : g_scripts) {
            if (!script->enabled || !script->state) continue;
            for (auto& tick : script->ticks) {
                if (now >= tick.next_run) {
                    tick.next_run = now + tick.interval;
                    invoke_tick(*script, tick);
                    if (!script->enabled) break;
                }
            }
        }

        g_scheduler_wakeup.wait_for(lock, std::chrono::milliseconds(5), [] {
            if (g_scheduler_stop.load(std::memory_order_acquire) || !g_pending_events.empty()) return true;
            std::lock_guard memory_lock(g_memory_mutex);
            return !g_memory_completions.empty();
        });
    }
}

} // namespace

bool initialize() {
    if (g_initialized) return true;
    DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!size || size > 32768) return false;
    std::wstring local(size, L'\0');
    size = GetEnvironmentVariableW(L"LOCALAPPDATA", local.data(), size);
    if (!size) return false;
    local.resize(size);
    g_script_directory = std::filesystem::path(local) / L"squirtlesviper" / L"scripts";
    std::error_code error;
    std::filesystem::create_directories(g_script_directory, error);
    if (error) {
        squirtlesviper_log::write("Lua scripts directory could not be created.");
        return false;
    }
    start_memory_workers();
    load_all_scripts();
    g_initialized = true;
    g_scheduler_stop.store(false, std::memory_order_release);
    g_scheduler = std::thread(scheduler_loop);
    squirtlesviper_log::write("Lua scripts directory: " + path_utf8(g_script_directory));
    return true;
}

void shutdown() {
    g_scheduler_stop.store(true, std::memory_order_release);
    g_scheduler_wakeup.notify_all();
    if (g_scheduler.joinable()) g_scheduler.join();
    stop_memory_workers();
    std::lock_guard lock(g_scripts_mutex);
    g_scripts.clear();
    g_pending_events.clear();
    g_initialized = false;
}

void draw_manager_tab(i18n::Language language) {
    using i18n::Text;
    const auto text = [language](Text key) { return i18n::utf8(language, key); };
    std::lock_guard lock(g_scripts_mutex);
    if (!g_initialized) {
        ImGui::TextDisabled("%s", text(Text::LuaUnavailable));
        return;
    }
    const auto directory = path_utf8(g_script_directory);
    ImGui::TextWrapped(text(Text::ScriptsDirectory), directory.c_str());
    if (ImGui::Button(text(Text::ReloadScripts))) load_all_scripts();
    ImGui::Separator();
    if (g_scripts.empty()) ImGui::TextDisabled("%s", text(Text::NoLuaFiles));
    for (auto& script : g_scripts) {
        ImGui::PushID(script->name.c_str());
        ImGui::Checkbox(script->name.c_str(), &script->enabled);
        ImGui::SameLine();
        if (!script->error.empty()) ImGui::TextColored(ImVec4(1.0f, 0.42f, 0.38f, 1.0f), "%s", script->error.c_str());
        else ImGui::TextDisabled("%s", text(script->enabled ? Text::Loaded : Text::ScriptDisabled));
        ImGui::PopID();
    }
}

void draw_registered_tabs() {
    std::lock_guard lock(g_scripts_mutex);
    for (auto& script : g_scripts) {
        if (!script->enabled || !script->error.empty() || !script->state) continue;
        for (const auto& tab : script->tabs) {
            const std::string label = script->name + " / " + tab.title;
            if (ImGui::BeginTabItem(label.c_str())) {
                ImGui::PushID(script->name.c_str());
                ImGui::PushID(tab.title.c_str());
                invoke_tab(*script, tab);
                ImGui::PopID();
                ImGui::PopID();
                ImGui::EndTabItem();
            }
            if (!script->enabled) break;
        }
    }
}

void emit_event(std::string_view name) {
    if (name != "menu.open" && name != "menu.close") return;
    {
        std::lock_guard lock(g_scripts_mutex);
        if (!g_initialized || g_pending_events.size() >= kMaximumPendingEvents) return;
        g_pending_events.emplace_back(name);
    }
    g_scheduler_wakeup.notify_one();
}

} // namespace lua_scripts
