#include "vehicle_spawn.hpp"
#include "game_features.hpp"
#include "native_invoker.hpp"
#include "process_memory.hpp"
#include "trainer_features.hpp"
#include "logger.hpp"
#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vehicle_spawn {
namespace {
using namespace native_invoker;
using i18n::Text;
using trainer_features::Vector3;
constexpr std::uint64_t get_player = 0x2DFE46C8D8A0DAA1, current_vehicle = 0xE5D157829F6B52FE;
constexpr std::uint64_t coordinates = 0x6C660BB25792A0F9, heading = 0x91D0AAF83DCF226A;
constexpr std::uint64_t entity_model = 0x6DEF2C9A2589560C, exists = 0xD1F0E9882BD42914;
constexpr std::uint64_t model_valid = 0xF848F103C6D37271, model_vehicle = 0xD21824F5CAB09D98;
constexpr std::uint64_t model_request = 0x9DB903CF05D701C5, model_loaded = 0x622A2E49ED7C4747;
constexpr std::uint64_t model_release = 0xD742B065B5269106, collision_request = 0xAF2E76B07C5728E9;
struct Preset {
    std::uint64_t model;
    const char* internal_name;
    const char* display_name;
    std::size_t category;
};
// Source: data/vehicles.tsv. PS5 categories are joined by full model key at import time.
constexpr Preset presets[]{
#include "vehicle_catalog.inc"
};
constexpr Text categories[]{
    Text::VehicleClassSuper, Text::VehicleClassSports, Text::VehicleClassSportsClassics,
    Text::VehicleClassMuscle, Text::VehicleClassCoupes, Text::VehicleClassSedans,
    Text::VehicleClassCompacts, Text::VehicleClassSUVs, Text::VehicleClassPickups,
    Text::VehicleClassOffRoad, Text::VehicleClassVans, Text::VehicleClassMotorcycles,
    Text::VehicleClassCycles, Text::VehicleClassBoats, Text::VehicleClassHelicopters,
    Text::VehicleClassPlanes, Text::VehicleClassEmergency, Text::VehicleClassMilitary,
    Text::VehicleClassTrucks, Text::VehicleClassService, Text::VehicleClassIndustrial,
    Text::VehicleClassUtility, Text::VehicleClassTrailers, Text::VehicleClassTrains,
    Text::VehicleClassOther
};
bool contains(std::string_view value, std::string_view search) noexcept {
    const auto lower = [](unsigned char ch) { return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch; };
    return std::search(value.begin(), value.end(), search.begin(), search.end(),
        [lower](unsigned char a, unsigned char b) { return lower(a) == lower(b); }) != value.end();
}

// Scarlett's request extends the PS5 request. See analysis/vehicle-spawn-scarlett.md.
struct alignas(16) Request {
    std::uint64_t model{};
    std::uint32_t random_type{}, reserved0{};
    void* variation{};
    std::uint32_t variation_hash{};
    std::int32_t region{-1};
    Vector3 position{}; // +0x20
    float heading{}, ground_offset{}; // Heading is radians, as in worker 0x02084FA0.
    std::uint8_t flags[0x18]{}; // +0x38 .. +0x4F
    float tuning{}, placement_radius{3.0f};
    std::uint64_t reserved1{};
    std::uint32_t mod_capacity{9}, mod_count{};
    std::uint32_t* mods{}; // +0x68, points at inline_mods even when count == 0.
    std::uint32_t inline_mods[9]{};
    std::uint32_t reserved2[3]{};
    Vector3 rotation{}; // +0xA0
    std::uint32_t script_hash{};
    std::int32_t source_index{-1};
    float extra_tuning{}; // +0xB8: PC worker reads this, outside PS5's 0xB0-byte request.
    std::uint32_t reserved3{};
};
static_assert(sizeof(Request) == 0xC0);
static_assert(offsetof(Request, position) == 0x20 && offsetof(Request, mods) == 0x68);
static_assert(offsetof(Request, inline_mods) == 0x70 && offsetof(Request, extra_tuning) == 0xB8);
struct Pool {
    std::uintptr_t storage{};
    std::uint32_t stride{}, capacity{}, used{}, reserved{};
    std::uintptr_t pages{};
    std::uint64_t free_head{};
    std::uintptr_t slots{};
    std::uint32_t mask{}, padding{};
};
static_assert(sizeof(Pool) == 0x38 && offsetof(Pool, slots) == 0x28);
struct Work {
    Ped ped{};
    std::uint64_t model{};
    Vector3 target{};
    float heading{};
    ULONGLONG started{}, submitted{}, next_poll{};
    std::uint32_t request_id{};
    Pool pool{};
    std::vector<std::uint32_t> before;
} work;
std::atomic<bool> active{};
bool stopping{};

template<class T> bool read(std::uintptr_t address, T& value) noexcept {
    return address && !process_memory::read(address, {reinterpret_cast<char*>(&value), sizeof(value)});
}
bool executable(std::uintptr_t rva) noexcept {
    const auto base = game_image_base();
    MEMORY_BASIC_INFORMATION info{};
    return base && VirtualQuery(reinterpret_cast<void*>(base + rva), &info, sizeof(info)) &&
        info.State == MEM_COMMIT && info.AllocationBase == reinterpret_cast<void*>(base) &&
        !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
        (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}
bool finite(Vector3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool pool(Pool& result) {
    std::uintptr_t address{};
    return read(game_image_base() + 0x0ABBE8C8, address) && read(address, result) &&
        result.storage && result.slots && result.stride == 0x100 &&
        result.capacity > 0 && result.capacity <= 16384 && result.mask == 0x1FFFF;
}
bool slots(const Pool& pool, std::vector<std::uint32_t>& result) {
    result.resize(pool.capacity);
    return !process_memory::read(pool.slots,
        {reinterpret_cast<char*>(result.data()), result.size() * sizeof(result[0])});
}
std::uint32_t submit(Request* request, int* status) noexcept {
    // All three callbacks are optional; no DLL code/data is retained by the game.
    alignas(16) std::array<std::uintptr_t, 12> callbacks{};
    __try {
        return reinterpret_cast<std::uint32_t (*)(Request*, const void*, int*)>(
            game_image_base() + 0x04ABE250)(request, callbacks.data(), status);
    } __except(EXCEPTION_EXECUTE_HANDLER) { *status = -1; return UINT32_MAX; }
}
Entity guid(std::uintptr_t entity) noexcept {
    Entity result{};
    __try {
        reinterpret_cast<void (*)(void*, Entity*, int)>(game_image_base() + 0x002A6520)(
            reinterpret_cast<void*>(entity), &result, 2);
    } __except(EXCEPTION_EXECUTE_HANDLER) { result = {}; }
    return result;
}
void finish(Text status) {
    if (work.model) invoke<void>(model_release, work.model);
    work = {};
    active.store(false);
    game_features::report_status(status);
}
// Returns -1 if pool changed, 0 while waiting, 1 for a unique new matching vehicle, 2 if ambiguous.
int find_result(Entity& result) {
    Pool current{};
    if (!pool(current) || current.storage != work.pool.storage || current.slots != work.pool.slots ||
        current.capacity != work.pool.capacity) return -1;
    std::vector<std::uint32_t> after;
    if (!slots(current, after)) return -1;
    int found{};
    for (std::size_t i = 0; i < after.size(); ++i) {
        if (after[i] == work.before[i] || (after[i] & current.mask) != current.mask) continue;
        const auto entity = current.storage + i * current.stride;
        std::uintptr_t archetype{};
        std::uint64_t model{};
        std::uint8_t type{};
        if (!read(entity + 0x30, type) || type != 2 || !read(entity + 0x20, archetype) ||
            !read(archetype ? archetype + 0x60 : 0, model) || model != work.model) continue;
        const auto candidate = guid(entity);
        if (!candidate.IsValid() || !invoke<bool>(exists, candidate)) continue;
        const auto position = invoke<Vector3>(coordinates, candidate, true);
        if (!finite(position) || std::hypot(position.x - work.target.x, position.y - work.target.y,
            position.z - work.target.z) > 20.0f) continue;
        std::uint32_t stable{};
        if (!read(current.slots + i * sizeof(stable), stable) || stable != after[i]) continue;
        result = candidate;
        if (++found > 1) return 2;
    }
    return found;
}
} // namespace

bool available() noexcept {
    if (!ready()) return false;
    for (auto hash : {get_player, current_vehicle, coordinates, heading, entity_model, exists,
            model_valid, model_vehicle, model_request, model_loaded, model_release, collision_request})
        if (!find_handler(hash)) return false;
    return executable(0x04ABE250) && executable(0x002A6520);
}
bool busy() noexcept { return active.load(); }
std::size_t preset_count() noexcept { return std::size(presets) + 1; }
const char* preset_name(std::size_t index, i18n::Language language) noexcept {
    return index > 0 && index < preset_count() ? presets[index - 1].display_name :
        i18n::utf8(language, Text::SpawnCurrentModelName);
}
const char* preset_internal_name(std::size_t index) noexcept {
    return index > 0 && index < preset_count() ? presets[index - 1].internal_name : "";
}
std::size_t preset_category(std::size_t index) noexcept {
    return index > 0 && index < preset_count() ? presets[index - 1].category : std::size(categories) - 1;
}
bool preset_matches(std::size_t index, std::string_view search) noexcept {
    if (index == 0 || index >= preset_count()) return false;
    return search.empty() || contains(presets[index - 1].display_name, search) ||
        contains(presets[index - 1].internal_name, search);
}
std::size_t category_count() noexcept { return std::size(categories); }
Text category_name(std::size_t category) noexcept {
    return categories[category < std::size(categories) ? category : std::size(categories) - 1];
}
bool spawn(std::size_t preset, float distance) {
    if (!available() || busy() || preset >= preset_count() || !std::isfinite(distance)) return false;
    distance = std::clamp(distance, 5.0f, 30.0f);
    return game_features::queue_action(Text::ActionQueued, [preset, distance] {
        if (stopping || busy()) return Text::SpawnBusy;
        const auto ped = invoke<Ped>(get_player, 0);
        if (!ped.IsValid() || !invoke<bool>(exists, ped)) return Text::LocalPlayerNotReady;
        auto model = preset ? presets[preset - 1].model : std::uint64_t{};
        if (!model) {
            const auto vehicle = invoke<Entity>(current_vehicle, ped, false);
            if (!vehicle.IsValid()) return Text::VehicleRequired;
            model = invoke<std::uint64_t>(entity_model, vehicle);
        }
        if (!model || !invoke<bool>(model_valid, model) || !invoke<bool>(model_vehicle, model))
            return Text::SpawnInvalidModel;
        const auto position = invoke<Vector3>(coordinates, ped, true);
        const auto angle = invoke<float>(heading, ped);
        if (!finite(position) || !std::isfinite(angle)) return Text::ActionFailed;
        work = {};
        work.ped = ped;
        work.model = model;
        work.heading = angle;
        work.target = {position.x - std::sin(angle) * distance,
            position.y + std::cos(angle) * distance, position.z + 1.0f};
        work.started = GetTickCount64();
        active.store(true);
        invoke<void>(model_request, model);
        squirtlesviper_log::write("Vehicle model requested: " + std::to_string(model));
        return Text::SpawnLoading;
    });
}
void tick() {
    if (stopping || !busy()) return;
    const auto now = GetTickCount64();
    if (!(invoke<Ped>(get_player, 0) == work.ped) || !invoke<bool>(exists, work.ped)) {
        finish(work.submitted ? Text::SpawnStoppedAfterSubmit : Text::SpawnCancelled); return;
    }
    if (now - work.started > 20000) {
        finish(work.submitted ? Text::SpawnUnconfirmed : Text::SpawnLoadTimeout); return;
    }
    if (now < work.next_poll) return;
    work.next_poll = now + 100;
    invoke<void>(collision_request, work.target);
    if (!work.submitted) {
        if (!invoke<bool>(model_loaded, work.model)) return;
        if (!pool(work.pool) || !slots(work.pool, work.before)) { finish(Text::SpawnPoolUnavailable); return; }
        Request request{};
        request.model = work.model;
        request.position = work.target;
        request.heading = work.heading;
        request.mods = request.inline_mods;
        request.flags[0x3A - 0x38] = 1;
        request.flags[0x45 - 0x38] = 1;
        int status{};
        const auto id = submit(&request, &status);
        if (status == 1 && id == UINT32_MAX) { work.next_poll = now + 250; return; }
        squirtlesviper_log::write("Vehicle create request=" + std::to_string(id) + ", status=" + std::to_string(status));
        if (status != 5 || id == UINT32_MAX) { finish(Text::SpawnRejected); return; }
        work.request_id = id;
        work.submitted = now;
        game_features::report_status(Text::SpawnSubmitted);
        return; // Never submit again after the game accepts this request.
    }
    Entity result{};
    const auto match = find_result(result);
    if (match < 0) finish(Text::SpawnStoppedAfterSubmit);
    else if (match > 1) {
        squirtlesviper_log::write("Multiple new matching vehicles near destination for request " +
            std::to_string(work.request_id) + "; result attribution is ambiguous.");
        finish(Text::SpawnAmbiguous);
    }
    else if (match == 1) {
        squirtlesviper_log::write("New matching vehicle detected for request " + std::to_string(work.request_id) +
            ": GUID low=" + std::to_string(result.Low) + ", high=" + std::to_string(result.High));
        finish(Text::SpawnDetected);
    }
}
bool cancel() {
    if (!ready() || !busy()) return false;
    return queue([] { if (busy()) finish(work.submitted ? Text::SpawnStoppedAfterSubmit : Text::SpawnCancelled); });
}
void shutdown() {
    stopping = true;
    if (busy()) finish(work.submitted ? Text::SpawnStoppedAfterSubmit : Text::SpawnCancelled);
}
} // namespace vehicle_spawn
