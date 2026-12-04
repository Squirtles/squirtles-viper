#include "native_invoker.hpp"
#include "logger.hpp"
#include "process_memory.hpp"
#include "game_features.hpp"
#include "trace.hpp"

#include <Windows.h>
#include <MinHook.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <unordered_map>
#include <vector>

namespace native_invoker {
namespace {

constexpr DWORD kGameTimestamp = 0x6AF783D4;
constexpr DWORD kGameImageSize = 0x0B06D000;
constexpr std::size_t kMaxImageSearches = 400000;

struct NativeHandlerEntry {
    DWORD thread_id;
    DWORD padding;
    void* thread;
};
static_assert(sizeof(NativeHandlerEntry) == 16);

struct ScriptThreadHolder {
    void* reserved;
    void* active_thread;
};

using UpdateAllFunction = void(*)(void*);

struct RuntimeState {
    std::uintptr_t update_all{};
    std::uint32_t tls_holder_offset{};
    std::uint32_t* thread_hash_count{};
    void** thread_hash_table{};
    std::uintptr_t text_start{};
    std::uintptr_t text_end{};
    UpdateAllFunction original_update_all{};
    bool hook_installed{};
};

RuntimeState g_runtime;
std::unordered_map<std::uint64_t, Handler> g_handlers;
std::mutex g_queue_mutex;
std::mutex g_execution_mutex;
std::vector<std::function<void()>> g_queue;
std::mutex g_status_mutex;
std::wstring g_status = L"Native runtime is not initialized.";
std::atomic<bool> g_ready{};
std::mutex g_game_image_mutex;
std::uintptr_t g_game_image_base{};
std::atomic<bool> g_hook_active{};
std::atomic<std::size_t> g_handler_count{};
std::atomic<std::uint32_t> g_active_hook_calls{};
std::mutex g_initialize_mutex;
std::atomic<bool> g_call_tracing{true};
std::atomic<std::uintptr_t> g_cached_base{};
std::atomic<std::size_t> g_queue_depth{};
std::mutex g_missing_mutex;
std::unordered_map<std::uint64_t, unsigned> g_missing_counts;
LARGE_INTEGER g_tick_frequency{};

void hooked_update_all(void* thread_collection);

void set_status(std::wstring status) {
    const int size = WideCharToMultiByte(CP_UTF8, 0, status.c_str(), -1,
        nullptr, 0, nullptr, nullptr);
    if (size > 1) {
        std::string text(static_cast<std::size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, status.c_str(), -1,
            text.data(), size, nullptr, nullptr);
        text.resize(static_cast<std::size_t>(size - 1));
        squirtlesviper_log::write(text);
    }
    std::lock_guard lock(g_status_mutex);
    g_status = std::move(status);
}

bool read_pointer(std::uintptr_t address, void** value) {
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) ||
        region.State != MEM_COMMIT) return false;
    *value = *reinterpret_cast<void* const*>(address);
    return true;
}

bool read_integer(std::uintptr_t address, std::uint32_t* value) {
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) ||
        region.State != MEM_COMMIT) return false;
    *value = *reinterpret_cast<const std::uint32_t*>(address);
    return true;
}

bool matches_game_image(std::uintptr_t base) {
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<const void*>(base), &region, sizeof(region)) ||
        region.State != MEM_COMMIT || region.AllocationBase != reinterpret_cast<void*>(base)) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0xF00) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    if (nt->FileHeader.TimeDateStamp == kGameTimestamp && nt->OptionalHeader.SizeOfImage == kGameImageSize) return true;
#if defined(SQUIRTLES_RELAXED_IMAGE)
    // VIper runs a patched copy (<game>.viper) with its mods linked in: same build, extra
    // sections appended. Accept the original timestamp with a somewhat larger image; the
    // code signatures checked afterwards still have to match uniquely.
    if (nt->FileHeader.TimeDateStamp == kGameTimestamp && nt->OptionalHeader.SizeOfImage > kGameImageSize &&
        nt->OptionalHeader.SizeOfImage <= kGameImageSize + 0x04000000u) return true;
#endif
    return false;
}

#if defined(SQUIRTLES_RELAXED_IMAGE)
// Fallback when the patcher also rewrote the PE timestamp: a very large x64 image whose
// .text contains the script-update signature exactly once.
bool looks_like_patched_game(std::uintptr_t base) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0xF00) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.SizeOfImage < kGameImageSize) return false;
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(sections[i].Name, ".text", 5) != 0) continue;
        const auto start = base + sections[i].VirtualAddress;
        const auto size = sections[i].Misc.VirtualSize ? sections[i].Misc.VirtualSize : sections[i].SizeOfRawData;
        const auto pattern = process_memory::parse_pattern("41 57 41 56 56 57 55 53 48 83 EC 28 48 8D B1 10 07 00 00");
        if (!pattern) return false;
        return process_memory::find_matches({reinterpret_cast<const std::uint8_t*>(start), size}, *pattern).count == 1;
    }
    return false;
}
#endif

std::uintptr_t find_game_image() {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    auto address = reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress);
    const auto maximum = reinterpret_cast<std::uintptr_t>(system.lpMaximumApplicationAddress);
    std::unordered_set<std::uintptr_t> visited;
    std::uintptr_t found{};
    std::size_t queried{};

    while (address < maximum && queried < kMaxImageSearches) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) ||
            region.RegionSize == 0) break;
        ++queried;

        const auto allocation = reinterpret_cast<std::uintptr_t>(region.AllocationBase);
        if (region.State == MEM_COMMIT && region.Type == MEM_IMAGE &&
            allocation == reinterpret_cast<std::uintptr_t>(region.BaseAddress) &&
            visited.insert(allocation).second && matches_game_image(allocation)) {
            if (found) return 0;
            found = allocation;
        }

        const auto next = reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
        if (next <= address) break;
        address = next;
    }
#if defined(SQUIRTLES_RELAXED_IMAGE)
    if (!found) {
        visited.clear();
        address = reinterpret_cast<std::uintptr_t>(system.lpMinimumApplicationAddress);
        queried = 0;
        while (address < maximum && queried < kMaxImageSearches) {
            MEMORY_BASIC_INFORMATION region{};
            if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) || region.RegionSize == 0) break;
            ++queried;
            const auto allocation = reinterpret_cast<std::uintptr_t>(region.AllocationBase);
            if (region.State == MEM_COMMIT && region.Type == MEM_IMAGE &&
                allocation == reinterpret_cast<std::uintptr_t>(region.BaseAddress) &&
                visited.insert(allocation).second && looks_like_patched_game(allocation)) {
                if (found) return 0;
                found = allocation;
            }
            const auto next = reinterpret_cast<std::uintptr_t>(region.BaseAddress) + region.RegionSize;
            if (next <= address) break;
            address = next;
        }
        if (found) squirtlesviper_log::write("Game image accepted by signature (patched build).");
    }
#endif
    return found;
}

std::uintptr_t unique_match(std::uintptr_t start, std::size_t size, std::string_view text,
                            const wchar_t* description) {
    const auto pattern = process_memory::parse_pattern(text);
    if (!pattern) {
        set_status(std::wstring(L"Invalid ") + description + L" signature.");
        return 0;
    }
    const auto matches = process_memory::find_matches(
        {reinterpret_cast<const std::uint8_t*>(start), size}, *pattern);
    if (matches.count != 1) {
        set_status(std::wstring(L"Expected one ") + description +
            L" signature, found " + std::to_wstring(matches.count) + L'.');
        return 0;
    }
    return start + matches.first;
}

bool resolve_rip_target(std::uintptr_t instruction, std::size_t displacement_offset,
                        std::size_t instruction_size, std::uintptr_t& target) {
    std::int32_t displacement{};
    std::memcpy(&displacement, reinterpret_cast<const void*>(instruction + displacement_offset),
        sizeof(displacement));
    const auto next = instruction + instruction_size;
    target = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(next) + displacement);
    return true;
}

bool extract_stub_hash(const std::uint8_t* function, std::uint32_t function_size,
                       const std::uint8_t* text_start, const std::uint8_t* text_end,
                       std::uint64_t& hash) {
    const std::uint32_t scan_size = (std::min)(function_size, 64u);
    for (std::uint32_t i = 0; i + 10 < scan_size; ++i) {
        if (function[i] != 0x83 || function[i + 1] != 0x79 ||
            function[i + 2] != 0x10 || function[i + 3] != 0x00) continue;

        const std::uint32_t branch_end = (std::min)(scan_size, i + 16);
        const std::uint8_t* branch_target{};
        for (std::uint32_t j = i + 4; j + 2 <= branch_end; ++j) {
            if (function[j] == 0x78) {
                branch_target = function + j + 2 + static_cast<std::int8_t>(function[j + 1]);
                break;
            }
            if (j + 6 <= scan_size && function[j] == 0x0F && function[j + 1] == 0x88) {
                std::int32_t relative{};
                std::memcpy(&relative, function + j + 2, sizeof(relative));
                branch_target = function + j + 6 + relative;
                break;
            }
        }
        if (!branch_target || branch_target < text_start ||
            branch_target + 16 > text_end) return false;

        for (std::uint32_t j = 0; j < 16 && branch_target + j + 10 <= text_end; ++j) {
            if (branch_target[j] == 0x48 &&
                branch_target[j + 1] >= 0xB8 && branch_target[j + 1] <= 0xBF) {
                std::memcpy(&hash, branch_target + j + 2, sizeof(hash));
                return hash != 0;
            }
        }
        return false;
    }
    return false;
}

std::size_t resolve_handlers(std::uintptr_t image_base, std::uintptr_t text_start,
                             std::uintptr_t text_end) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image_base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image_base + dos->e_lfanew);
    const auto& exception_table =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!exception_table.VirtualAddress || exception_table.Size < sizeof(RUNTIME_FUNCTION)) return 0;

    const auto* functions =
        reinterpret_cast<const RUNTIME_FUNCTION*>(image_base + exception_table.VirtualAddress);
    const auto count = exception_table.Size / sizeof(RUNTIME_FUNCTION);
    g_handlers.clear();
    g_handlers.reserve(6818);

    for (std::size_t i = 0; i < count; ++i) {
        const auto& function = functions[i];
        if (function.EndAddress <= function.BeginAddress) continue;
        const auto address = image_base + function.BeginAddress;
        const auto length = function.EndAddress - function.BeginAddress;
        if (address < text_start || address + length > text_end) continue;

        std::uint64_t hash{};
        if (extract_stub_hash(reinterpret_cast<const std::uint8_t*>(address), length,
                              reinterpret_cast<const std::uint8_t*>(text_start),
                              reinterpret_cast<const std::uint8_t*>(text_end), hash)) {
            g_handlers.emplace(hash, reinterpret_cast<Handler>(address));
        }
    }
    return g_handlers.size();
}

bool find_runtime_signatures(std::uintptr_t image_base) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image_base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image_base + dos->e_lfanew);
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    std::uintptr_t text_start{};
    std::size_t text_size{};

    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(sections[i].Name, ".text", 5) == 0) {
            text_start = image_base + sections[i].VirtualAddress;
            text_size = sections[i].Misc.VirtualSize
                ? sections[i].Misc.VirtualSize : sections[i].SizeOfRawData;
            break;
        }
    }
    if (!text_start || !text_size) {
        set_status(L"The game image has no executable .text section.");
        return false;
    }
    g_runtime.text_start = text_start;
    g_runtime.text_end = text_start + text_size;

    // VIctory patches the first nine TLS-signature bytes while mapping this
    // build. The remaining instruction sequence still carries the same offset.
    const auto tls = unique_match(text_start, text_size,
        "48 8B 00 48 8B 90 ?? ?? ?? ?? 31 C0 48 85 D2 75 03 89 01 C3",
        L"TLS holder");
    const auto count = unique_match(text_start, text_size,
        "44 8B 05 ?? ?? ?? ?? 45 85 C0 0F 84 ?? ?? ?? ?? 89 F0 41 FF C8 C1 E8 10 31 F0 69 C0 6B CA EB 85",
        L"thread hash count");
    const auto update = unique_match(text_start, text_size,
        "41 57 41 56 56 57 55 53 48 83 EC 28 48 8D B1 10 07 00 00",
        L"script update");
    if (!tls || !count || !update) return false;
    squirtlesviper_log::write("Native runtime signatures matched uniquely.");

    std::memcpy(&g_runtime.tls_holder_offset, reinterpret_cast<const void*>(tls + 6),
        sizeof(g_runtime.tls_holder_offset));
    std::uintptr_t count_target{};
    resolve_rip_target(count, 3, 7, count_target);
    g_runtime.thread_hash_count = reinterpret_cast<std::uint32_t*>(count_target);

    const auto ptr = unique_match(count, 0x80,
        "48 8B 15 ?? ?? ?? ?? 44 21 C0 49 89 C1 49 C1 E1 04",
        L"thread hash table pointer");
    if (!ptr) return false;
    std::uintptr_t table_target{};
    resolve_rip_target(ptr, 3, 7, table_target);
    g_runtime.thread_hash_table = reinterpret_cast<void**>(table_target);
    g_runtime.update_all = update;

    std::uint32_t thread_count{};
    void* thread_table{};
    if (g_runtime.tls_holder_offset != 0x1478 ||
        !read_integer(count_target, &thread_count) ||
        !read_pointer(table_target, &thread_table) ||
        thread_count > 4096 || (thread_count != 0 && !thread_table)) {
        set_status(L"The game thread context did not pass validation.");
        return false;
    }
    squirtlesviper_log::write("Script thread state validated. Registered thread count: " +
        std::to_string(thread_count) + ".");
    return true;
}

bool initialize_hook() {
    const auto init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        set_status(L"MinHook could not initialize.");
        return false;
    }

    void* original{};
    const auto create = MH_CreateHook(reinterpret_cast<void*>(g_runtime.update_all),
        reinterpret_cast<void*>(&hooked_update_all), &original);
    if (create != MH_OK) {
        set_status(L"The game script-update hook could not be created.");
        MH_Uninitialize();
        return false;
    }
    g_runtime.original_update_all = reinterpret_cast<UpdateAllFunction>(original);
    const auto enabled = MH_EnableHook(reinterpret_cast<void*>(g_runtime.update_all));
    if (enabled != MH_OK) {
        set_status(L"The game script-update hook could not be enabled.");
        MH_RemoveHook(reinterpret_cast<void*>(g_runtime.update_all));
        MH_Uninitialize();
        g_runtime.original_update_all = nullptr;
        return false;
    }
    g_runtime.hook_installed = true;
    g_hook_active.store(true, std::memory_order_release);
    squirtlesviper_log::write("Script UpdateAll hook installed.");
    return true;
}

void drain_queue() noexcept {
    std::vector<std::function<void()>> batch;
    {
        std::lock_guard lock(g_queue_mutex);
        if (g_queue.empty()) return;
        batch.swap(g_queue);
        g_queue_depth.store(0, std::memory_order_relaxed);
    }
    const auto batch_start = ticks();
    std::size_t index{};
    for (auto& callback : batch) {
        const auto start = ticks();
        bool failed{};
        try {
            callback();
        } catch (...) {
            failed = true;
            set_status(L"A queued game action failed.");
        }
        const auto elapsed_us = static_cast<double>(ticks() - start) * 1e6 /
            static_cast<double>(g_tick_frequency.QuadPart ? g_tick_frequency.QuadPart : 1);
        trace::event(trace::Channel::Queue, "queue.run", {
            {"index", static_cast<unsigned long long>(index)},
            {"batch", static_cast<unsigned long long>(batch.size())},
            {"us", elapsed_us},
            {"result", failed ? "exception" : "ok"},
        });
        ++index;
    }
    trace::event(trace::Channel::Queue, "queue.drained", {
        {"count", static_cast<unsigned long long>(batch.size())},
        {"us", static_cast<double>(ticks() - batch_start) * 1e6 /
            static_cast<double>(g_tick_frequency.QuadPart ? g_tick_frequency.QuadPart : 1)},
    });
}

void hooked_update_all(void* thread_collection) {
    trace::set_thread_role("script");
    g_active_hook_calls.fetch_add(1, std::memory_order_acq_rel);
    if (g_runtime.original_update_all) g_runtime.original_update_all(thread_collection);
    if (g_ready.load(std::memory_order_acquire)) {
        std::lock_guard lock(g_execution_mutex);
        drain_queue();
        game_features::tick();
    }
    g_active_hook_calls.fetch_sub(1, std::memory_order_acq_rel);
}

} // namespace

void CallContext::reset() noexcept {
    arguments_ = argument_slots_;
    return_value_ = return_slots_;
    argument_count_ = 0;
    reserved_ = 0;
    std::memset(return_slots_, 0, sizeof(return_slots_));
}

bool initialize() {
    std::lock_guard lock(g_initialize_mutex);
    if (g_ready.load(std::memory_order_acquire)) return true;
    QueryPerformanceFrequency(&g_tick_frequency);

    set_status(L"Searching the mapped GTA VI image.");
    const auto image_base = game_image_base();
    if (!image_base) {
        set_status(L"The supported Scarlett 1.0.2.1 image was not found.");
        return false;
    }
    squirtlesviper_log::write("Supported GTA VI image located at base 0x" +
        std::to_string(image_base) + ".");
    if (!find_runtime_signatures(image_base)) return false;

    set_status(L"Resolving Native handlers from the PE exception directory.");
    const auto handlers = resolve_handlers(image_base, g_runtime.text_start, g_runtime.text_end);
    g_handler_count.store(handlers, std::memory_order_release);
    squirtlesviper_log::write("Resolved " + std::to_string(handlers) + " Native handlers.");
    if (handlers < 1000) {
        set_status(L"Native handler resolution did not return enough handlers.");
        g_handlers.clear();
        return false;
    }

    if (!initialize_hook()) {
        g_handlers.clear();
        g_handler_count.store(0, std::memory_order_release);
        return false;
    }
    g_ready.store(true, std::memory_order_release);
    trace::event(trace::Channel::Lifecycle, "native_runtime.ready", {
        {"handlers", static_cast<unsigned long long>(handlers)},
        {"image_base", trace::hex(image_base)},
        {"update_all", trace::hex(g_runtime.update_all)},
        {"update_all_rva", trace::hex(g_runtime.update_all - image_base)},
        {"tls_holder_offset", trace::hex(g_runtime.tls_holder_offset)},
        {"text", trace::hex(g_runtime.text_start) + "-" + trace::hex(g_runtime.text_end)},
    });
    set_status(L"Native runtime ready. " + std::to_wstring(handlers) + L" handlers.");
    return true;
}

bool shutdown() {
    std::lock_guard lock(g_initialize_mutex);
    {
        std::lock_guard image_lock(g_game_image_mutex);
        g_game_image_base = 0;
    }
    g_ready.store(false, std::memory_order_release);
    {
        std::lock_guard queue_lock(g_queue_mutex);
        g_queue.clear();
    }
    if (g_runtime.hook_installed) {
        const auto disabled = MH_DisableHook(reinterpret_cast<void*>(g_runtime.update_all));
        if (disabled != MH_OK) {
            set_status(L"The script-update hook could not be disabled. The DLL must remain loaded.");
            return false;
        }
        g_hook_active.store(false, std::memory_order_release);
        unsigned idle_samples = 0;
        while (idle_samples < 10) {
            if (g_active_hook_calls.load(std::memory_order_acquire) == 0) {
                ++idle_samples;
            } else {
                idle_samples = 0;
            }
            Sleep(10);
        }
        const auto removed = MH_RemoveHook(reinterpret_cast<void*>(g_runtime.update_all));
        if (removed != MH_OK) {
            set_status(L"The script-update hook could not be removed. The DLL must remain loaded.");
            return false;
        }
        g_runtime.hook_installed = false;
        MH_Uninitialize();
        squirtlesviper_log::write("Script UpdateAll hook removed.");
    }
    g_runtime = {};
    g_handlers.clear();
    g_handler_count.store(0, std::memory_order_release);
    set_status(L"Native runtime stopped.");
    return true;
}

bool ready() noexcept {
    return g_ready.load(std::memory_order_acquire);
}

std::uintptr_t game_image_base() {
    std::lock_guard lock(g_game_image_mutex);
    if (!g_game_image_base) {
        g_game_image_base = find_game_image();
        g_cached_base.store(g_game_image_base, std::memory_order_release);
        if (g_game_image_base) {
            trace::event(trace::Channel::Lifecycle, "game_image.found", {{"base", trace::hex(g_game_image_base)}});
        }
    }
    return g_game_image_base;
}

std::uintptr_t cached_image_base() noexcept {
    return g_cached_base.load(std::memory_order_acquire);
}

std::size_t queue_depth() noexcept {
    return g_queue_depth.load(std::memory_order_relaxed);
}

bool call_tracing() noexcept {
    return g_call_tracing.load(std::memory_order_relaxed);
}

void set_call_tracing(bool enabled) noexcept {
    g_call_tracing.store(enabled, std::memory_order_relaxed);
}

std::uint64_t ticks() noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(now.QuadPart);
}

void record_call(std::uint64_t hash, Handler handler, CallContext& context, std::uint64_t start_ticks,
                 const char* origin) noexcept {
    const auto elapsed = ticks() - start_ticks;
    const auto frequency = static_cast<std::uint64_t>(g_tick_frequency.QuadPart ? g_tick_frequency.QuadPart : 1);
    const auto ns = elapsed / frequency * 1000000000ull + elapsed % frequency * 1000000000ull / frequency;
    trace::record_native(hash, reinterpret_cast<std::uintptr_t>(handler), context.argument_data(),
        context.argument_count(), static_cast<const std::uint64_t*>(context.return_data()), ns, origin);
}

void record_missing(std::uint64_t hash, const char* origin) noexcept {
    try {
        {
            std::lock_guard lock(g_missing_mutex);
            if (++g_missing_counts[hash] > 5) return;
        }
        trace::record_missing_native(hash, origin);
    } catch (...) {
    }
}

RuntimeInfo runtime_info() {
    std::lock_guard lock(g_initialize_mutex);
    RuntimeInfo info;
    info.image_base = cached_image_base();
    info.text_start = g_runtime.text_start;
    info.text_end = g_runtime.text_end;
    info.update_all = g_runtime.update_all;
    info.original_update_all = reinterpret_cast<std::uintptr_t>(g_runtime.original_update_all);
    info.tls_holder_offset = g_runtime.tls_holder_offset;
    info.thread_hash_count = reinterpret_cast<std::uintptr_t>(g_runtime.thread_hash_count);
    if (g_runtime.thread_hash_count) read_integer(info.thread_hash_count, &info.thread_hash_count_value);
    info.thread_hash_table = reinterpret_cast<std::uintptr_t>(g_runtime.thread_hash_table);
    if (g_runtime.thread_hash_table) {
        void* value{};
        if (read_pointer(info.thread_hash_table, &value)) info.thread_hash_table_value = reinterpret_cast<std::uintptr_t>(value);
    }
    info.hook_installed = g_runtime.hook_installed;
    info.ready = g_ready.load(std::memory_order_acquire);
    info.handler_count = g_handler_count.load(std::memory_order_acquire);
    return info;
}

std::vector<std::pair<std::uint64_t, std::uintptr_t>> handlers_snapshot() {
    std::lock_guard lock(g_initialize_mutex);
    std::vector<std::pair<std::uint64_t, std::uintptr_t>> result;
    result.reserve(g_handlers.size());
    for (const auto& [hash, handler] : g_handlers) result.emplace_back(hash, reinterpret_cast<std::uintptr_t>(handler));
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    return result;
}

std::size_t handler_count() noexcept {
    return g_handler_count.load(std::memory_order_acquire);
}

std::wstring status() {
    std::lock_guard lock(g_status_mutex);
    return g_status;
}

bool queue(std::function<void()> callback) {
    if (!callback || !g_ready.load(std::memory_order_acquire) ||
        !g_hook_active.load(std::memory_order_acquire)) return false;
    std::size_t depth{};
    {
        std::lock_guard lock(g_queue_mutex);
        g_queue.push_back(std::move(callback));
        depth = g_queue.size();
        g_queue_depth.store(depth, std::memory_order_relaxed);
    }
    trace::event(trace::Channel::Queue, "queue.push", {{"depth", static_cast<unsigned long long>(depth)}});
    return true;
}

Handler find_handler(std::uint64_t hash) noexcept {
    const auto found = g_handlers.find(hash);
    return found == g_handlers.end() ? nullptr : found->second;
}

} // namespace native_invoker
