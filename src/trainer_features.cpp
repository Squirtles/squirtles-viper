#include "trainer_features.hpp"

#include "game_features.hpp"
#include "logger.hpp"
#include "process_memory.hpp"
#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <optional>
#include <string>

namespace trainer_features {
namespace {
using namespace native_invoker;
using i18n::Text;
constexpr std::uint64_t player = 0x2DFE46C8D8A0DAA1, exists = 0xD1F0E9882BD42914;
constexpr std::uint64_t current_vehicle = 0xE5D157829F6B52FE;
constexpr std::uint64_t set_entity_invincible = 0x3BD903475A3C78C9;
constexpr std::uint64_t get_entity_can_be_damaged = 0x0D0FFA028A20618C;
constexpr std::uint64_t visible = 0x37B27ED0E86B4B03, is_visible = 0x805BFB3500369134;
constexpr std::uint64_t ragdoll = 0xA95AB1D54ED7C88F, breath = 0xD7261ADD945BD73A;
constexpr std::uint64_t tyres = 0xCAEF901A142F5B16;
constexpr std::uint64_t armour_max = 0x9B2B5774602469A3, armour_set = 0xC3357AF4A6E5DEC9;
constexpr std::uint64_t fuel_set = 0x27AF2B2CB362AC7B;
constexpr std::uint64_t focus = 0x99BABF1DDA091077, clear_focus = 0x1B6C104179335083;
constexpr std::uint64_t collision_request = 0xAF2E76B07C5728E9, collision_ready = 0xEC63BA54940423B9;
constexpr std::uint64_t ground_query = 0x9CE61954D5D63565;
constexpr std::uint64_t coordinates = 0x6C660BB25792A0F9, heading_get = 0x91D0AAF83DCF226A;
constexpr std::uint64_t move = 0xA3DF0FC3F6E71CA9;
constexpr std::uint64_t freeze = 0x294E68AB82610485, is_frozen = 0xA848BFF0F7C2B682;
constexpr std::uint64_t collision = 0xB7EC78A51FA7F137;
constexpr std::uint64_t collision_disabled = 0xF0BA562555D0522C, velocity = 0x91692E90E3664484;
constexpr std::uint64_t camera_rotation = 0xA7D6A859FDAD2D4A;
constexpr std::uint64_t mod_add = 0xF8D9720AB9633C40, mod_remove = 0xBAF45734DD937C4E;
constexpr std::uint64_t nitro_fill = 0xF8608BD96BB7A1E7;
constexpr std::uint32_t nitro_category = 0xCF237743, nitro_part = 0x587B20F4;

constexpr auto count = static_cast<std::size_t>(Toggle::Count);
std::array<std::atomic<bool>, count> desired{};
struct Applied {
    Entity entity{};
    bool active{};
    bool flag{};
    float number{};
    int state{};
};
std::array<Applied, count> applied{};
std::atomic<float> noclip_speed{10.0f};
std::atomic<HWND> menu_window{};
ULONGLONG last_noclip{};
bool stopping{};
std::atomic<bool> teleport_active{};
struct Teleport {
    Ped ped{};
    Entity entity{};
    Vector3 target{};
    float heading{};
    bool ground{};
    bool moved{};
    ULONGLONG started{}, placed{};
    unsigned ready_samples{};
} teleport;
struct Nitro {
    Entity vehicle{};
    std::uint32_t original{};
    enum class Phase { Idle, Installing, Active, Restoring } phase{};
    ULONGLONG submitted{};
} nitro;

template<class T> bool read(std::uintptr_t address, T& value) noexcept {
    return address && !process_memory::read(address, {reinterpret_cast<char*>(&value), sizeof(value)});
}
bool handlers(std::initializer_list<std::uint64_t> hashes) noexcept {
    return ready() && std::all_of(hashes.begin(), hashes.end(), [](auto hash) { return find_handler(hash) != nullptr; });
}
bool executable(std::uintptr_t rva) noexcept {
    const auto base = game_image_base();
    MEMORY_BASIC_INFORMATION info{};
    return base && VirtualQuery(reinterpret_cast<void*>(base + rva), &info, sizeof(info)) &&
        info.State == MEM_COMMIT && info.AllocationBase == reinterpret_cast<void*>(base) &&
        !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
        (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}
// These accessors and offsets were checked against Scarlett workers, not copied from PS5.
std::uintptr_t resolve(Entity guid) noexcept {
    if (!guid.IsValid() || !executable(0x007BA630)) return 0;
    __try {
        return reinterpret_cast<std::uintptr_t (*)(const Entity*)>(game_image_base() + 0x007BA630)(&guid);
    } __except(EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
std::uintptr_t component(Entity guid, std::uintptr_t getter) noexcept {
    const auto entity = resolve(guid);
    std::uint32_t id{};
    if (!read(entity ? entity + 0x9C : 0, id) || !executable(getter)) return 0;
    __try {
        return reinterpret_cast<std::uintptr_t (*)(std::uint32_t)>(game_image_base() + getter)(id);
    } __except(EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
bool restore_ragdoll(Entity guid, int state) noexcept {
    const auto comp = component(guid, 0x050F21C0);
    if (!comp || !executable(0x00EC7D40)) return false;
    __try {
        reinterpret_cast<void (*)(void*, int)>(game_image_base() + 0x00EC7D40)(reinterpret_cast<void*>(comp), state);
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool breath_limit(Entity guid, float& limit) noexcept {
    const auto comp = component(guid, 0x05049640);
    std::uintptr_t data{};
    if (comp && read(comp + 0x20, data) && read(data ? data + 0x1C : 0, limit)) return std::isfinite(limit);
    const auto entity = resolve(guid);
    if (!entity || !executable(0x00A78F00)) return false;
    __try {
        limit = reinterpret_cast<float (*)(void*)>(game_image_base() + 0x00A78F00)(reinterpret_cast<void*>(entity));
        return std::isfinite(limit);
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool vehicle_part(Entity guid, std::uint32_t category, std::uint32_t& part) noexcept {
    const auto entity = resolve(guid);
    std::uint32_t id{};
    if (!read(entity ? entity + 0x9C : 0, id) || !component(guid, 0x04E681D0) ||
        !executable(0x01244DC0)) return false;
    __try {
        // Scarlett's accessor reads the part at +0x20, unlike the PS5 menu's +0x1C.
        reinterpret_cast<void (*)(std::uint32_t*, std::uint32_t, std::uint32_t)>(
            game_image_base() + 0x01244DC0)(&part, id, category);
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void restore_nitro() {
    if (nitro.phase == Nitro::Phase::Idle || nitro.phase == Nitro::Phase::Restoring) return;
    if (!invoke<bool>(exists, nitro.vehicle) || nitro.original == nitro_part) { nitro = {}; return; }
    invoke<void>(mod_remove, nitro.vehicle, nitro_part);
    if (nitro.original) invoke<void>(mod_add, nitro.vehicle, nitro.original);
    nitro.phase = Nitro::Phase::Restoring;
    nitro.submitted = GetTickCount64();
    squirtlesviper_log::write("Original nitro part restoration requested.");
}
void nitro_tick(Entity vehicle) {
    auto& wanted = desired[static_cast<std::size_t>(Toggle::Nitro)];
    const auto now = GetTickCount64();
    if (!wanted.load() || !(nitro.vehicle == vehicle)) restore_nitro();
    if (nitro.phase == Nitro::Phase::Restoring) {
        std::uint32_t actual{};
        if (!invoke<bool>(exists, nitro.vehicle) ||
            (now - nitro.submitted >= 100 && vehicle_part(nitro.vehicle, nitro_category, actual) && actual == nitro.original)) {
            nitro = {};
        } else if (now - nitro.submitted > 5000) {
            squirtlesviper_log::write("Nitro part restoration could not be confirmed; no retry submitted.");
            game_features::report_status(Text::NitroFailed);
            wanted.store(false);
            nitro = {};
        }
        return;
    }
    if (!wanted.load() || !vehicle.IsValid() || !invoke<bool>(exists, vehicle)) return;
    if (nitro.phase == Nitro::Phase::Idle) {
        std::uint32_t original{};
        if (!vehicle_part(vehicle, nitro_category, original)) return;
        nitro = {vehicle, original, Nitro::Phase::Installing, now};
        if (original != nitro_part) {
            if (original) invoke<void>(mod_remove, vehicle, original);
            invoke<void>(mod_add, vehicle, nitro_part);
        }
        game_features::report_status(Text::NitroPending);
    }
    std::uint32_t actual{};
    if (vehicle_part(vehicle, nitro_category, actual) && actual == nitro_part) {
        if (nitro.phase == Nitro::Phase::Installing) {
            nitro.phase = Nitro::Phase::Active;
            game_features::report_status(Text::NitroApplied);
        }
        // Verified handler 0x04A907B0 -> worker 0x04AA0F10: current = capacity * ratio.
        invoke<void>(nitro_fill, vehicle, 1.0f);
    } else if (nitro.phase == Nitro::Phase::Active || now - nitro.submitted > 5000) {
        wanted.store(false);
        restore_nitro();
        game_features::report_status(Text::NitroFailed);
    }
}
void restore_one(Toggle feature) {
    auto& state = applied[static_cast<std::size_t>(feature)];
    if (!state.active) return;
    if (invoke<bool>(exists, state.entity)) {
        switch (feature) {
        case Toggle::Invisible: invoke<void>(visible, state.entity, state.flag); break;
        case Toggle::LongBreath: invoke<void>(breath, state.entity, state.number); break;
        case Toggle::NoRagdoll:
            if (!restore_ragdoll(state.entity, state.state)) squirtlesviper_log::write("Could not restore ragdoll state.");
            break;
        case Toggle::BulletproofTyres: invoke<void>(tyres, state.entity, state.flag); break;
        case Toggle::VehicleInvincible: invoke<void>(set_entity_invincible, state.entity, state.flag); break;
        case Toggle::Noclip:
            invoke<void>(velocity, state.entity, Vector3{});
            invoke<void>(collision, state.entity, state.flag, true);
            invoke<void>(freeze, state.entity, state.state != 0);
            last_noclip = 0;
            break;
        default: break;
        }
    }
    state = {};
}
bool capture(Toggle feature, Entity entity, Applied& state) {
    state.entity = entity;
    switch (feature) {
    case Toggle::Invisible: state.flag = invoke<bool>(is_visible, entity); break;
    case Toggle::NoRagdoll: {
        const auto comp = component(entity, 0x050F21C0);
        std::uint32_t flags{};
        if (!read(comp ? comp + 0x4AC : 0, flags)) return false;
        state.state = flags & 0xF;
        break;
    }
    case Toggle::LongBreath: if (!breath_limit(entity, state.number)) return false; break;
    case Toggle::BulletproofTyres: {
        const auto comp = component(entity, 0x0515D910);
        std::uint32_t flags{};
        if (!read(comp ? comp + 0x10 : 0, flags)) return false;
        state.flag = !(flags & 0x20); // can burst
        break;
    }
    case Toggle::VehicleInvincible:
        state.flag = !invoke<bool>(get_entity_can_be_damaged, entity);
        break;
    case Toggle::Noclip: {
        // _IS_ENTITY_FROZEN reads entity +0x36 bit 1 (worker 0x020842F0).
        // The optional interaction component does not describe this freeze state.
        state.flag = !invoke<bool>(collision_disabled, entity);
        state.state = invoke<bool>(is_frozen, entity) ? 1 : 0;
        break;
    }
    default: return false;
    }
    state.active = true;
    return true;
}
void finish_teleport(Text result) {
    invoke<void>(clear_focus);
    teleport = {};
    teleport_active.store(false);
    game_features::report_status(result);
}
bool finite(Vector3 value) { return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z); }
void teleport_tick() {
    if (!teleport_active.load()) return;
    const auto ped = invoke<Ped>(player, 0);
    const auto vehicle = ped.IsValid() ? invoke<Entity>(current_vehicle, ped, false) : Entity{};
    const auto target = vehicle.IsValid() ? vehicle : ped;
    if (!(ped == teleport.ped) || !(target == teleport.entity) || !invoke<bool>(exists, target)) {
        finish_teleport(Text::TeleportCancelled); return;
    }
    const auto now = GetTickCount64();
    if (now - teleport.started > 12000) { finish_teleport(Text::TeleportTimedOut); return; }
    if (teleport.moved) {
        if (now - teleport.placed < 100) return;
        const auto after = invoke<Vector3>(coordinates, target, true);
        finish_teleport(finite(after) && std::hypot(after.x - teleport.target.x, after.y - teleport.target.y,
            after.z - teleport.target.z) < 5.0f ? Text::WaypointVerified : Text::WaypointCheckLogs);
        return;
    }
    invoke<void>(collision_request, teleport.target);
    if (teleport.ground) {
        float z{};
        Vector3 normal{};
        auto probe = teleport.target;
        probe.z = std::max(probe.z, 1000.0f);
        if (!invoke<bool>(ground_query, probe, &z, &normal) || !std::isfinite(z)) return;
        teleport.target.z = z + (target == ped ? 0.5f : 1.0f);
    }
    if (!invoke<bool>(collision_ready, teleport.target)) { teleport.ready_samples = 0; return; }
    if (++teleport.ready_samples < 3 || now - teleport.started < 200) return;
    invoke<void>(move, target, teleport.target, teleport.heading, false, std::int32_t{0}, 0.0f);
    teleport.moved = true;
    teleport.placed = now;
}
void noclip_tick(Entity entity) {
    const auto now = GetTickCount64();
    const float elapsed = last_noclip ? std::min((now - last_noclip) / 1000.0f, 0.05f) : 0.0f;
    last_noclip = now;
    invoke<void>(freeze, entity, true);
    invoke<void>(collision, entity, false, true);
    invoke<void>(velocity, entity, Vector3{});
    const auto window = GetForegroundWindow();
    DWORD pid{};
    GetWindowThreadProcessId(window, &pid);
    const auto menu = menu_window.load();
    if (pid != GetCurrentProcessId() || (menu && IsWindowVisible(menu)) || teleport_active.load()) return;
    const auto key = [](int value) { return (GetAsyncKeyState(value) & 0x8000) ? 1.0f : 0.0f; };
    float forward = key('W') - key('S'), side = key('D') - key('A'), up = key(VK_SPACE) - key(VK_CONTROL);
    const float length = std::hypot(forward, side, up);
    if (length <= 0) return;
    const auto rotation = invoke<Vector3>(camera_rotation, 2);
    auto position = invoke<Vector3>(coordinates, entity, true);
    if (!finite(rotation) || !finite(position)) return;
    // Scarlett's camera worker 0x03CE1FF0 returns Euler angles in radians.
    const float yaw = rotation.z, pitch = rotation.x;
    const float step = noclip_speed.load() * elapsed * (key(VK_SHIFT) ? 3.0f : 1.0f) / length;
    position.x += (-std::sin(yaw) * std::cos(pitch) * forward + std::cos(yaw) * side) * step;
    position.y += ( std::cos(yaw) * std::cos(pitch) * forward + std::sin(yaw) * side) * step;
    position.z += (std::sin(pitch) * forward + up) * step;
    invoke<void>(move, entity, position, invoke<float>(heading_get, entity), false, 0, 0.0f);
}
} // namespace

bool available(Toggle feature) noexcept {
    if (!handlers({player, exists})) return false;
    switch (feature) {
    case Toggle::NoRagdoll: return handlers({ragdoll}) && executable(0x050F21C0) && executable(0x00EC7D40);
    case Toggle::Invisible: return handlers({visible, is_visible});
    case Toggle::LongBreath: return handlers({breath}) && executable(0x05049640) && executable(0x00A78F00);
    case Toggle::BulletproofTyres: return handlers({current_vehicle, tyres}) && executable(0x0515D910);
    case Toggle::VehicleInvincible:
        return handlers({current_vehicle, set_entity_invincible, get_entity_can_be_damaged});
    case Toggle::Noclip: return handlers({current_vehicle, freeze, is_frozen, collision, collision_disabled,
        velocity, coordinates, move, heading_get, camera_rotation});
    case Toggle::Nitro: return handlers({current_vehicle, mod_add, mod_remove, nitro_fill}) &&
        executable(0x007BA630) && executable(0x04E681D0) && executable(0x01244DC0);
    default: return false;
    }
}
bool enabled(Toggle feature) noexcept {
    const auto index = static_cast<std::size_t>(feature);
    return index < count && desired[index].load();
}
bool set_enabled(Toggle feature, bool value) {
    if (!available(feature)) return false;
    auto action = [feature, value] {
        const auto index = static_cast<std::size_t>(feature);
        desired[index].store(value);
        if (!value) restore_one(feature);
        tick();
        if (feature == Toggle::Nitro) return value ? (!desired[index].load() ? Text::NitroFailed :
            nitro.phase == Nitro::Phase::Active ? Text::NitroApplied : Text::NitroPending) : Text::VehicleActionSent;
        if (feature == Toggle::Noclip && value)
            return applied[index].active ? Text::NoclipEnabled : Text::NoclipWaiting;
        return !value || applied[index].active ? Text::ModifiersApplied :
            ((feature == Toggle::BulletproofTyres || feature == Toggle::VehicleInvincible) ?
                Text::VehicleRequired : Text::ModifierWaiting);
    };
    // Turning off a temporary modifier must remain possible during a teleport/cash operation.
    if (!value) return queue([action] { game_features::report_status(action()); });
    return game_features::queue_action(Text::ActionQueued, std::move(action));
}
bool armour_available() noexcept { return handlers({player, armour_max, armour_set}); }
bool refill_armour() {
    if (!armour_available()) return false;
    return game_features::queue_action(Text::ActionQueued, [] {
        const auto ped = invoke<Ped>(player, 0);
        if (!ped.IsValid()) return Text::LocalPlayerNotReady;
        int parts{};
        for (int part = 0; part < 6; ++part) {
            const auto maximum = invoke<float>(armour_max, ped, part);
            if (!std::isfinite(maximum) || maximum <= 0) continue;
            invoke<void>(armour_set, ped, maximum, part);
            ++parts;
        }
        squirtlesviper_log::write("Armour refill requested for " + std::to_string(parts) + " body parts.");
        return parts ? Text::ArmourSent : Text::ArmourUnavailable;
    });
}
bool fuel_available() noexcept { return handlers({player, current_vehicle, fuel_set}); }
bool refill_fuel() {
    if (!fuel_available()) return false;
    return game_features::queue_action(Text::ActionQueued, [] {
        const auto ped = invoke<Ped>(player, 0);
        if (!ped.IsValid()) return Text::LocalPlayerNotReady;
        const auto vehicle = invoke<Entity>(current_vehicle, ped, false);
        if (!vehicle.IsValid()) return Text::VehicleRequired;
        invoke<void>(fuel_set, vehicle, 1.0f);
        return Text::VehicleActionSent;
    });
}
void set_menu_window(void* window) noexcept { menu_window.store(static_cast<HWND>(window)); }
void set_noclip_speed(float speed) noexcept {
    if (std::isfinite(speed)) noclip_speed.store(std::clamp(speed, 1.0f, 100.0f));
}
void tick() {
    if (stopping) return;
    teleport_tick();
    bool needed = false;
    for (std::size_t i = 0; i < count; ++i) needed |= desired[i].load() || applied[i].active;
    needed |= nitro.phase != Nitro::Phase::Idle;
    if (!needed) return;
    const auto ped = invoke<Ped>(player, 0);
    const auto vehicle = ped.IsValid() ? invoke<Entity>(current_vehicle, ped, false) : Entity{};
    nitro_tick(vehicle);
    for (std::size_t i = 0; i < count; ++i) {
        const auto feature = static_cast<Toggle>(i);
        if (feature == Toggle::Nitro) continue;
        const auto target = (feature == Toggle::BulletproofTyres || feature == Toggle::VehicleInvincible) ? vehicle :
            (feature == Toggle::Noclip && vehicle.IsValid() ? vehicle : ped);
        auto& state = applied[i];
        if (!desired[i].load() || !(state.entity == target)) restore_one(feature);
        if (!desired[i].load() || !target.IsValid() || !invoke<bool>(exists, target)) continue;
        if (!state.active) {
            if (!capture(feature, target, state)) continue;
            if (feature == Toggle::Noclip) game_features::report_status(Text::NoclipEnabled);
        }
        switch (feature) {
        case Toggle::NoRagdoll: invoke<void>(ragdoll, target, false); break;
        case Toggle::Invisible: invoke<void>(visible, target, false); break;
        case Toggle::LongBreath: invoke<void>(breath, target, 100000.0f); break;
        case Toggle::BulletproofTyres: invoke<void>(tyres, target, false); break;
        case Toggle::VehicleInvincible: invoke<void>(set_entity_invincible, target, true); break;
        case Toggle::Noclip: noclip_tick(target); break;
        default: break;
        }
    }
}
void restore() {
    stopping = true;
    restore_nitro(); // Requests are game-owned; they can finish after this DLL unloads.
    if (teleport_active.load()) finish_teleport(Text::TeleportCancelled);
    for (std::size_t i = 0; i < count; ++i) {
        desired[i].store(false);
        restore_one(static_cast<Toggle>(i));
    }
}
bool teleport_available() noexcept {
    return handlers({player, exists, current_vehicle, coordinates, move, focus, clear_focus,
        collision_request, collision_ready, ground_query});
}
bool teleport_busy() noexcept { return teleport_active.load(); }
Text begin_teleport(Ped ped, Entity entity, Vector3 position, float heading, bool ground) {
    if (teleport_active.load()) return Text::TeleportBusy;
    if (!teleport_available() || !ped.IsValid() || !entity.IsValid() || !finite(position) || !std::isfinite(heading))
        return Text::ActionFailed;
    teleport = {ped, entity, position, heading, ground, false, GetTickCount64()};
    invoke<void>(focus, position, Vector3{});
    invoke<void>(collision_request, position);
    teleport_active.store(true);
    return Text::TeleportLoading;
}
bool cancel_teleport() {
    if (!ready() || !teleport_active.load()) return false;
    return queue([] { if (teleport_active.load()) finish_teleport(Text::TeleportCancelled); });
}
} // namespace trainer_features
