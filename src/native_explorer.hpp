#pragma once

// Native Explorer: build typed arguments for any Native, call it on the game script
// thread, decode the result several ways and keep a history. Every call also goes through
// the session journal (origin "explorer").

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace native_explorer {

enum class ArgKind { Int, Float, Bool, Hash, Raw, String, Entity, Vector3, Count };
enum class EntitySource { PlayerPed, CurrentVehicle, LastSpawned, Custom, Count };
enum class VectorSource { Custom, PlayerPosition, Waypoint, AheadOfPlayer, Count };

struct Arg {
    ArgKind kind{ArgKind::Int};
    long long integer{};
    float real{};
    bool boolean{};
    char text[128]{};          // Hash (name or 0x...), Raw (0x... or decimal), String
    EntitySource entity{EntitySource::PlayerPed};
    VectorSource vector{VectorSource::PlayerPosition};
    float xyz[3]{};
    char guid[48]{};           // Custom entity: "0xHIGH:0xLOW" as shown in the journal
};

[[nodiscard]] const char* kind_name(ArgKind kind) noexcept;
[[nodiscard]] const char* entity_source_name(EntitySource source) noexcept;
[[nodiscard]] const char* vector_source_name(VectorSource source) noexcept;
[[nodiscard]] int slots(const Arg& arg) noexcept;
[[nodiscard]] int slots(const std::vector<Arg>& args) noexcept;

// Arguments inferred from the signature's slot types (x/xh or i64/i64 pairs become Entity or Vector3).
[[nodiscard]] std::vector<Arg> default_args(std::uint64_t hash);

struct Result {
    std::uint64_t id{};
    std::uint64_t hash{};
    std::string name;
    std::string args_text;
    std::string returns;   // signature return type (void b i32 u32 i64 f v128 or "?")
    bool ok{};
    std::string error;
    std::uint64_t ret[2]{};
    double microseconds{};
    std::uint64_t session_ms{};
};

// Queues the call; false (with a reason) when it cannot be queued.
bool invoke(std::uint64_t hash, const std::vector<Arg>& args, std::string* error = nullptr);
[[nodiscard]] bool busy() noexcept;
[[nodiscard]] std::vector<Result> history();
void clear_history();

// Multi-line decoding of a result (bool/int/uint/float/int64/vector/GUID + raw).
[[nodiscard]] std::string interpret(const Result& result);
// Lua snippet that makes the same call through squirtlesviper.native.invoke.
[[nodiscard]] std::string lua_snippet(std::uint64_t hash, const std::vector<Arg>& args);
// Lowercase Jenkins one-at-a-time, as used for model/weapon/weather hashes.
[[nodiscard]] std::uint32_t joaat(std::string_view text) noexcept;

// GUID of the last vehicle/ped returned by an explorer call that looked like an entity.
void remember_entity(std::uint64_t low, std::uint64_t high) noexcept;

} // namespace native_explorer
