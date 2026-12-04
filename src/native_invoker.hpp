#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace native_invoker {

struct alignas(16) scrGuid {
    std::uint64_t Low{};
    std::uint64_t High{};

    [[nodiscard]] bool IsValid() const noexcept { return Low != 0 || High != 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return IsValid(); }
    [[nodiscard]] bool operator==(const scrGuid&) const noexcept = default;
};
static_assert(sizeof(scrGuid) == 16 && alignof(scrGuid) == 16);

using Entity = scrGuid;
using Ped = scrGuid;

class CallContext {
public:
    static constexpr std::size_t max_argument_slots = 32;

    CallContext() noexcept { reset(); }

    void reset() noexcept;

    template<typename T>
    void push(T value) noexcept {
        using Value = std::decay_t<T>;
        static_assert(sizeof(Value) <= 16);
        constexpr auto slot_count = (sizeof(Value) + sizeof(std::uint64_t) - 1) /
            sizeof(std::uint64_t);
        if constexpr (slot_count > 1) {
            if (static_cast<std::size_t>(argument_count_) + slot_count > max_argument_slots) return;
            std::memset(&argument_slots_[argument_count_], 0,
                slot_count * sizeof(std::uint64_t));
            std::memcpy(&argument_slots_[argument_count_], &value, sizeof(value));
            argument_count_ += static_cast<std::int32_t>(slot_count);
        } else if constexpr (std::is_same_v<Value, bool>) {
            if (static_cast<std::size_t>(argument_count_) + 1 > max_argument_slots) return;
            argument_slots_[argument_count_++] = value ? 1 : 0;
        } else {
            if (static_cast<std::size_t>(argument_count_) + 1 > max_argument_slots) return;
            std::uint64_t slot = 0;
            std::memcpy(&slot, &value, sizeof(value));
            argument_slots_[argument_count_++] = slot;
        }
    }

    template<typename T>
    [[nodiscard]] T result() const noexcept {
        if constexpr (std::is_same_v<T, bool>) {
            return *static_cast<const std::uint8_t*>(return_value_) != 0;
        }
        T value{};
        std::memcpy(&value, return_value_, sizeof(value));
        return value;
    }

    [[nodiscard]] std::uint64_t* argument_data() noexcept { return argument_slots_; }
    [[nodiscard]] void* return_data() noexcept { return return_slots_; }
    [[nodiscard]] std::int32_t argument_count() const noexcept { return argument_count_; }

private:
    std::uint64_t* arguments_{};
    void* return_value_{};
    std::int32_t argument_count_{};
    std::uint32_t reserved_{};
    alignas(16) std::uint64_t argument_slots_[max_argument_slots]{};
    alignas(16) std::uint64_t return_slots_[4]{};
};

using Handler = void(*)(CallContext*);
Handler find_handler(std::uint64_t hash) noexcept;

// Call journal hooks (see trace.hpp). Cheap when tracing is off.
[[nodiscard]] bool call_tracing() noexcept;
void set_call_tracing(bool enabled) noexcept;
[[nodiscard]] std::uint64_t ticks() noexcept;
void record_call(std::uint64_t hash, Handler handler, CallContext& context, std::uint64_t start_ticks,
                 const char* origin) noexcept;
void record_missing(std::uint64_t hash, const char* origin) noexcept;

// Everything the runtime resolved, for mod makers (see moddata.hpp).
struct RuntimeInfo {
    std::uintptr_t image_base{};
    std::uintptr_t text_start{};
    std::uintptr_t text_end{};
    std::uintptr_t update_all{};
    std::uintptr_t original_update_all{};
    std::uint32_t tls_holder_offset{};
    std::uintptr_t thread_hash_count{};
    std::uint32_t thread_hash_count_value{};
    std::uintptr_t thread_hash_table{};
    std::uintptr_t thread_hash_table_value{};
    bool hook_installed{};
    bool ready{};
    std::size_t handler_count{};
};
[[nodiscard]] RuntimeInfo runtime_info();
[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uintptr_t>> handlers_snapshot();
[[nodiscard]] std::uintptr_t cached_image_base() noexcept;
[[nodiscard]] std::size_t queue_depth() noexcept;

bool initialize();
bool shutdown();
[[nodiscard]] bool ready() noexcept;
[[nodiscard]] std::uintptr_t game_image_base();
[[nodiscard]] std::size_t handler_count() noexcept;
[[nodiscard]] std::wstring status();
bool queue(std::function<void()> callback);

template<typename Return, typename... Arguments>
Return invoke(std::uint64_t hash, Arguments&&... arguments) noexcept {
    thread_local CallContext context;
    context.reset();
    (context.push(std::forward<Arguments>(arguments)), ...);
    auto handler = find_handler(hash);
    if (!handler) {
        record_missing(hash, "trainer");
        if constexpr (!std::is_void_v<Return>) return Return{};
        else return;
    }
    const bool tracing = call_tracing();
    const std::uint64_t start = tracing ? ticks() : 0;
    handler(&context);
    if (tracing) record_call(hash, handler, context, start, "trainer");
    if constexpr (!std::is_void_v<Return>) return context.result<Return>();
}

} // namespace native_invoker
