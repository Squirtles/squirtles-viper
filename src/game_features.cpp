#include "game_features.hpp"
#include "trace.hpp"

#include "logger.hpp"
#include "native_invoker.hpp"
#include "process_memory.hpp"
#include "world_features.hpp"
#include "trainer_features.hpp"
#include "player_progress.hpp"
#include "vehicle_spawn.hpp"

#include <Windows.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <string>

namespace game_features {
namespace {

using i18n::Text;

constexpr std::uint64_t kGetPlayerPed = 0x2DFE46C8D8A0DAA1;
constexpr std::uint64_t kSetEntityInvincible = 0x3BD903475A3C78C9;
constexpr std::uint64_t kSetPedStaminaFullFraction = 0x76405DE098A97F2F;
constexpr std::uint64_t kSetPlayerWantedLevel = 0x88C97E5E37D82C5F;
constexpr std::uint64_t kSetMaxWantedLevel = 0x11DC91E6D75B42D3;
constexpr std::uint64_t kIsWaypointActive = 0x3954A11BDFD4E440;
constexpr std::uint64_t kGetWaypointCoords = 0x3C0878C4D64CF2F8;
constexpr std::uint64_t kGetVehiclePedIsIn = 0xE5D157829F6B52FE;
constexpr std::uint64_t kGetEntityCoords = 0x6C660BB25792A0F9;
constexpr std::uint64_t kSetEntityCoords = 0x53E25C7ADC65CCAE;
constexpr std::uint64_t kGetEntityHealth = 0x158C3F087DC97878;
constexpr std::uint64_t kGetPedMaxHealth = 0x17CDB10CB8FF5BE9;
constexpr std::uint64_t kSetEntityHealth = 0x742054EA53D89812;
constexpr std::uint64_t kSetVehicleFixed = 0x562E51A9867EED7D;
constexpr std::uint64_t kRefillAmmoInCurrentPedWeapon = 0x543FAA0BF5D54848;
constexpr std::uint64_t kIsWeaponValid = 0xA30CCB4C6C838EE9;
constexpr std::uint64_t kHasPedGotWeapon = 0x770BD74372134FD0;
constexpr std::uint64_t kDoesEntityExist = 0xD1F0E9882BD42914;
constexpr std::uint64_t kSetVehicleEngineOn = 0x3465D18749B305EB;
constexpr std::uint64_t kSetVehicleDirtLevel = 0x116EA2F58A73CB9F;
constexpr std::uint64_t kGetEntityRotation = 0x3CD34B701F635079;
constexpr std::uint64_t kSetEntityRotation = 0x0121BBE16337CEB2;
constexpr std::uint64_t kGetEntityHeading = 0x91D0AAF83DCF226A;
constexpr std::uint64_t kSetCoordsAndHeading = 0xA3DF0FC3F6E71CA9;
constexpr std::uint64_t kGetStamina = 0x76C5574A88A5E358;
constexpr std::uint64_t kGetMaxStamina = 0x49EC11AA34BD501D;
constexpr std::uint64_t kGetStaminaDepletion = 0xA65F76A47DA0922A;
constexpr std::uint64_t kGetStaminaRecharge = 0x09CB540F1897814D;
constexpr std::uint64_t kSetStaminaDepletion = 0x7A276DB410A5C2DD;
constexpr std::uint64_t kSetStaminaRecharge = 0xC5754B5BCBA36066;
constexpr std::uint64_t kSetInfiniteAmmo = 0x494358BE0455E1F9;

// Scarlett RVAs from the supplied SetCash implementation.
constexpr std::uintptr_t kGetLocalPlayerInventory = 0x02EDE700;
constexpr std::uintptr_t kGetInventoryItemDef = 0x03338D40;
constexpr std::uintptr_t kInventoryForEachItemCollection = 0x02EB7360;
constexpr std::uintptr_t kInventoryFindFirstItemCallback = 0x02EB7310;
constexpr std::uint32_t kCashItemHash = 0x96F2DE61;
constexpr std::uint32_t kCurrencyCashHash = 0x7C407083;

struct InventoryItem {
    std::uint8_t padding[0x18];
    std::int64_t quantity;
};
static_assert(offsetof(InventoryItem, quantity) == 0x18);

struct alignas(16) FindItemCallback {
    InventoryItem** result;
    std::uint32_t key_filter;
    std::uint32_t name_hash;
    std::uint8_t padding[0x40];
    bool (*invoke)(FindItemCallback*, void*, std::uint32_t);
};
static_assert(offsetof(FindItemCallback, result) == 0x00);
static_assert(offsetof(FindItemCallback, key_filter) == 0x08);
static_assert(offsetof(FindItemCallback, name_hash) == 0x0C);
static_assert(offsetof(FindItemCallback, invoke) == 0x50);
static_assert(alignof(FindItemCallback) == 16);

struct alignas(16) NativeVector3 {
    float x{};
    float y{};
    float z{};
    float reserved{};
};
static_assert(sizeof(NativeVector3) == 16 && alignof(NativeVector3) == 16);

std::atomic<bool> g_invincibility_enabled{};
std::atomic<bool> g_invincibility_request_pending{};
std::atomic<bool> g_player_action_pending{};
std::atomic<Text> g_status{Text::RuntimeStarting};
std::atomic<bool> g_health_refresh_pending{};
std::mutex g_health_mutex;
std::optional<PlayerHealth> g_health;
ULONGLONG g_health_updated_at{};
std::atomic<bool> g_infinite_ammo_enabled{};
std::atomic<bool> g_cleanup_complete{};
bool g_stopping{};

struct PlayerModifiers {
    native_invoker::Ped ped{};
    std::optional<float> depletion;
    std::optional<float> recharge;
    std::optional<float> original_depletion;
    std::optional<float> original_recharge;
    bool ammo_applied{};
    bool original_ammo{};
    std::optional<bool> original_weapon_ammo;
};

PlayerModifiers g_modifiers;

struct WeaponAcquisition {
    native_invoker::Ped ped;
    std::uint32_t weapon;
    ULONGLONG deadline;
};

std::optional<WeaponAcquisition> g_weapon_acquisition;
std::atomic<bool> g_weapon_acquisition_pending{};

bool handlers_available(std::initializer_list<std::uint64_t> hashes) noexcept {
    return native_invoker::ready() && std::all_of(hashes.begin(), hashes.end(), [](auto hash) {
        return native_invoker::find_handler(hash) != nullptr;
    });
}

bool owns_weapon(native_invoker::Ped ped, std::uint32_t weapon) noexcept {
    return native_invoker::invoke<bool>(kHasPedGotWeapon, ped, weapon, std::int32_t{0}, false);
}

// Matches the raw weapon request passed by the Scarlett caller at RVA 0x0333C65C8.
struct alignas(16) WeaponInventoryRequest {
    std::uint8_t reserved[0x28]{};
    std::uint64_t inventory_slot_override{0x100000001ULL};
    std::uint8_t context[0x34]{};
    std::uint32_t weapon{};
    std::uint32_t source_context{};
    std::uint32_t source_inventory{};
    std::uint32_t reason{0xE5191663};
    std::uint32_t ammo_quantity{};
    std::uint32_t slot_key{0xA1212100};
    std::uint32_t reserved_after_slot{};
    std::uint8_t flags[8]{};
};
static_assert(offsetof(WeaponInventoryRequest, weapon) == 0x64);
static_assert(offsetof(WeaponInventoryRequest, reason) == 0x70);
static_assert(offsetof(WeaponInventoryRequest, flags) == 0x80);
static_assert(sizeof(WeaponInventoryRequest) == 0x90);

bool submit_weapon_acquisition(native_invoker::Ped ped, std::uint32_t weapon) noexcept {
    const auto base = native_invoker::game_image_base();
    std::uint32_t invalid{};
    if (!base || process_memory::read(base + 0x0AB3CD80,
            {reinterpret_cast<char*>(&invalid), sizeof(invalid)})) return false;

    WeaponInventoryRequest request;
    request.weapon = weapon;
    // Empty callback storage. The game owns the transaction and can finish it after unload.
    alignas(16) std::uint64_t callback[13]{};
    auto transaction = invalid;
#if defined(_MSC_VER)
    __try {
#endif
        if (!ped.Low) return false;
        const auto resolve_ped = reinterpret_cast<void* (*)(const native_invoker::Ped*)>(base + 0x0526E340);
        const auto get_inventory = reinterpret_cast<void* (*)(std::uint32_t)>(base + 0x004DD470);
        const auto entity = reinterpret_cast<std::uintptr_t>(resolve_ped(&ped));
        std::uint32_t entity_id{};
        if (!entity || process_memory::read(entity + 0x9C,
                {reinterpret_cast<char*>(&entity_id), sizeof(entity_id)})) return false;
        const auto inventory = reinterpret_cast<std::uintptr_t>(get_inventory(entity_id));
        if (!inventory) return false;
        const auto submit = reinterpret_cast<void (*)(void*, std::uint32_t*, WeaponInventoryRequest*, void*)>(
            base + 0x02EE4C60);
        submit(reinterpret_cast<void*>(inventory + 0x190), &transaction, &request, callback);
        return transaction != invalid;
#if defined(_MSC_VER)
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#endif
}

void tick_weapon_acquisition() {
    if (!g_weapon_acquisition) return;
    const auto ped = native_invoker::invoke<native_invoker::Ped>(kGetPlayerPed, std::int32_t{0});
    const auto& pending = *g_weapon_acquisition;
    Text result;
    if (ped != pending.ped || !native_invoker::invoke<bool>(kDoesEntityExist, ped)) {
        result = Text::WeaponAcquisitionPlayerChanged;
    } else if (owns_weapon(ped, pending.weapon)) {
        result = Text::WeaponAcquired;
    } else if (GetTickCount64() >= pending.deadline) {
        result = Text::WeaponAcquisitionUnconfirmed;
    } else {
        return;
    }
    report_status(result);
    g_weapon_acquisition.reset();
    g_weapon_acquisition_pending.store(false, std::memory_order_release);
}

bool read_original_ammo(native_invoker::Ped ped, bool& enabled, std::optional<bool>& weapon_enabled) noexcept {
    // The verified setter updates inventory-component byte +0x44E, bit 0.
#if defined(_MSC_VER)
    __try {
#endif
        const auto base = native_invoker::game_image_base();
        const auto resolve = reinterpret_cast<void* (*)(const native_invoker::Ped*)>(base + 0x0526E340);
        const auto inventory_component = reinterpret_cast<void* (*)(std::uint32_t)>(base + 0x004DD470);
        const auto entity = reinterpret_cast<std::uintptr_t>(resolve(&ped));
        std::uint32_t id{};
        if (!entity || process_memory::read(entity + 0x9C, {reinterpret_cast<char*>(&id), sizeof(id)})) return false;
        const auto component = reinterpret_cast<std::uintptr_t>(inventory_component(id));
        std::uint8_t flags{};
        if (!component || process_memory::read(component + 0x44E, {reinterpret_cast<char*>(&flags), sizeof(flags)})) return false;
        enabled = (flags & 1) != 0;
        const auto weapon_component = reinterpret_cast<void* (*)(void*)>(base + 0x052DA260);
        const auto weapon = reinterpret_cast<std::uintptr_t>(weapon_component(reinterpret_cast<void*>(entity)));
        weapon_enabled.reset();
        if (weapon) {
            std::uint32_t weapon_flags{};
            if (process_memory::read(weapon + 0x15D4,
                    {reinterpret_cast<char*>(&weapon_flags), sizeof(weapon_flags)})) return false;
            weapon_enabled = (weapon_flags & (1 << 11)) != 0;
        }
        return true;
#if defined(_MSC_VER)
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#endif
}

bool restore_weapon_ammo_flag(native_invoker::Ped ped, bool enabled) noexcept {
#if defined(_MSC_VER)
    __try {
#endif
        const auto base = native_invoker::game_image_base();
        const auto resolve = reinterpret_cast<void* (*)(const native_invoker::Ped*)>(base + 0x0526E340);
        const auto get_weapon = reinterpret_cast<void* (*)(void*)>(base + 0x052DA260);
        void* entity = resolve(&ped);
        if (!entity) return false;
        const auto weapon = reinterpret_cast<std::uintptr_t>(get_weapon(entity));
        std::uint32_t flags{};
        if (!weapon || process_memory::read(weapon + 0x15D4, {reinterpret_cast<char*>(&flags), sizeof(flags)})) return false;
        flags = (flags & ~(1u << 11)) | (static_cast<std::uint32_t>(enabled) << 11);
        return !process_memory::write(weapon + 0x15D4, {reinterpret_cast<const char*>(&flags), sizeof(flags)});
#if defined(_MSC_VER)
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#endif
}

void restore_player_modifiers() {
    const auto ped = g_modifiers.ped;
    if (ped.IsValid() && native_invoker::invoke<bool>(kDoesEntityExist, ped)) {
        if (g_modifiers.original_depletion) {
            native_invoker::invoke<void>(kSetStaminaDepletion, ped, *g_modifiers.original_depletion);
        }
        if (g_modifiers.original_recharge) {
            native_invoker::invoke<void>(kSetStaminaRecharge, ped, *g_modifiers.original_recharge);
        }
        if (g_modifiers.ammo_applied) {
            native_invoker::invoke<void>(kSetInfiniteAmmo, ped, g_modifiers.original_ammo);
            if (g_modifiers.original_weapon_ammo && *g_modifiers.original_weapon_ammo != g_modifiers.original_ammo &&
                !restore_weapon_ammo_flag(ped, *g_modifiers.original_weapon_ammo)) {
                squirtlesviper_log::write("Could not restore the previous weapon ammo flag.");
            }
        }
    }
    g_modifiers.original_depletion.reset();
    g_modifiers.original_recharge.reset();
    g_modifiers.ammo_applied = false;
    g_modifiers.original_weapon_ammo.reset();
}

void update_health(std::optional<PlayerHealth> health) {
    std::lock_guard lock(g_health_mutex);
    g_health = health;
    g_health_updated_at = GetTickCount64();
}

bool cash_functions_available(std::uintptr_t base) noexcept {
    if (!base) return false;
    for (const auto rva : {kGetLocalPlayerInventory, kGetInventoryItemDef,
                          kInventoryForEachItemCollection, kInventoryFindFirstItemCallback}) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(base + rva), &region, sizeof(region)) ||
            region.State != MEM_COMMIT || region.AllocationBase != reinterpret_cast<void*>(base) ||
            (region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 ||
            (region.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                              PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0) {
            return false;
        }
    }
    return true;
}

const char* apply_cash(std::uintptr_t base, std::int64_t amount,
                       std::int64_t& previous, std::int64_t& actual) noexcept {
#if defined(_MSC_VER)
    __try {
#endif
        const auto get_inventory = reinterpret_cast<void* (*)()>(base + kGetLocalPlayerInventory);
        const auto get_item_definition = reinterpret_cast<const void* (*)(std::uint32_t)>(
            base + kGetInventoryItemDef);
        const auto for_each_collection = reinterpret_cast<void (*)(void*, const void*, FindItemCallback*)>(
            base + kInventoryForEachItemCollection);
        void* inventory = get_inventory();
        if (!inventory) return "the local player's inventory is not ready";
        const void* definition = get_item_definition(kCashItemHash);
        if (!definition) return "the cash item definition was not found";

        InventoryItem* cash{};
        FindItemCallback find{};
        find.result = &cash;
        find.name_hash = kCurrencyCashHash;
        find.invoke = reinterpret_cast<decltype(find.invoke)>(base + kInventoryFindFirstItemCallback);
        for_each_collection(inventory, definition, &find);
        if (!cash) return "the cash item was not found in the local inventory";

        const auto address = reinterpret_cast<std::uintptr_t>(cash);
        if (address > std::numeric_limits<std::uintptr_t>::max() - offsetof(InventoryItem, quantity)) {
            return "the cash item address is invalid";
        }
        const auto quantity_address = address + offsetof(InventoryItem, quantity);
        if (const auto error = process_memory::read(quantity_address,
                {reinterpret_cast<char*>(&previous), sizeof(previous)})) return error;
        if (const auto error = process_memory::write(quantity_address,
                {reinterpret_cast<const char*>(&amount), sizeof(amount)})) return error;
        if (const auto error = process_memory::read(quantity_address,
                {reinterpret_cast<char*>(&actual), sizeof(actual)})) return error;
        return actual == amount ? nullptr : "cash readback did not match the requested amount";
#if defined(_MSC_VER)
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return "the game inventory lookup raised an exception";
    }
#endif
}

bool invincibility_handlers_available() noexcept {
    return native_invoker::ready() &&
        native_invoker::find_handler(kGetPlayerPed) &&
        native_invoker::find_handler(kSetEntityInvincible);
}

bool queue_player_action(const char* name, Text queued_status,
                         std::function<Text(native_invoker::Ped)> action) {
    if (!native_invoker::ready() || !native_invoker::find_handler(kGetPlayerPed)) {
        g_status.store(Text::PlayerHandlersUnavailable, std::memory_order_release);
        return false;
    }
    return queue_action(queued_status, [name, action = std::move(action)]() mutable {
        const auto ped = native_invoker::invoke<native_invoker::Ped>(
            kGetPlayerPed, std::int32_t{0});
        if (!ped.IsValid()) {
            squirtlesviper_log::write(std::string(name) + " failed: GET_PLAYER_PED(0) returned an invalid GUID.");
            return Text::LocalPlayerNotReady;
        }

        const auto result = action(ped);
        char message[192]{};
        sprintf_s(message, "%s finished on the game script thread for player 0, Ped GUID.high=0x%016llX GUID.low=0x%016llX",
            name, static_cast<unsigned long long>(ped.High),
            static_cast<unsigned long long>(ped.Low));
        squirtlesviper_log::write(message);
        return result;
    });
}

bool queue_vehicle_action(Text queued_status, std::function<Text(native_invoker::Entity)> action) {
    return queue_player_action("Vehicle action", queued_status, [action = std::move(action)](auto ped) {
        const auto vehicle = native_invoker::invoke<native_invoker::Entity>(kGetVehiclePedIsIn, ped, false);
        if (!vehicle.IsValid()) return Text::VehicleRequired;
        return action(vehicle);
    });
}

} // namespace

bool queue_action(Text queued_status, std::function<Text()> action) {
    if (vehicle_spawn::busy()) {
        g_status.store(Text::SpawnBusy);
        return false;
    }
    if (player_progress::cash_busy()) {
        g_status.store(Text::CashTransactionPending);
        return false;
    }
    if (trainer_features::teleport_busy()) {
        g_status.store(Text::TeleportBusy);
        return false;
    }
    if (!native_invoker::ready()) {
        g_status.store(Text::ActionQueueUnavailable, std::memory_order_release);
        return false;
    }
    if (g_player_action_pending.exchange(true, std::memory_order_acq_rel)) {
        g_status.store(Text::PlayerActionAlreadyQueued, std::memory_order_release);
        return false;
    }
    g_status.store(queued_status, std::memory_order_release);
    trace::event(trace::Channel::Status, "action.queued", {
        {"status", i18n::utf8(i18n::Language::English, queued_status)}});
    if (!native_invoker::queue([action = std::move(action)] {
        try {
            const auto started = trace::session_ms();
            const auto result = action();
            g_status.store(result, std::memory_order_release);
            trace::event(trace::Channel::Status, "action.result", {
                {"status", i18n::utf8(i18n::Language::English, result)},
                {"status_id", static_cast<int>(result)},
                {"ms", static_cast<unsigned long long>(trace::session_ms() - started)},
            });
            squirtlesviper_log::write(i18n::utf8(i18n::Language::English, result));
        } catch (...) {
            g_status.store(Text::ActionFailed, std::memory_order_release);
            trace::event(trace::Channel::Status, "action.exception", {});
        }
        g_player_action_pending.store(false, std::memory_order_release);
    })) {
        g_player_action_pending.store(false, std::memory_order_release);
        g_status.store(Text::ActionQueueUnavailable, std::memory_order_release);
        return false;
    }
    return true;
}

void tick() {
    vehicle_spawn::tick();
    player_progress::tick();
    trainer_features::tick();
    tick_weapon_acquisition();
    if (g_stopping || (!g_modifiers.depletion && !g_infinite_ammo_enabled.load() &&
        !g_modifiers.original_depletion && !g_modifiers.ammo_applied)) return;
    const auto ped = native_invoker::invoke<native_invoker::Ped>(kGetPlayerPed, std::int32_t{0});
    if (!(ped == g_modifiers.ped)) {
        restore_player_modifiers();
        g_modifiers.ped = ped;
    }
    if (!ped.IsValid()) return;
    if (g_modifiers.depletion) {
        if (!g_modifiers.original_depletion) {
            const auto maximum = native_invoker::invoke<float>(kGetMaxStamina, ped);
            if (!std::isfinite(maximum) || maximum <= 0) return;
            const auto depletion = native_invoker::invoke<float>(kGetStaminaDepletion, ped);
            const auto recharge = native_invoker::invoke<float>(kGetStaminaRecharge, ped);
            if (!std::isfinite(depletion) || !std::isfinite(recharge) || depletion < 0 || recharge < 0) return;
            g_modifiers.original_depletion = depletion;
            g_modifiers.original_recharge = recharge;
        }
        native_invoker::invoke<void>(kSetStaminaDepletion, ped, *g_modifiers.depletion);
        native_invoker::invoke<void>(kSetStaminaRecharge, ped, *g_modifiers.recharge);
    }
    if (g_infinite_ammo_enabled.load()) {
        if (!g_modifiers.ammo_applied) {
            if (!read_original_ammo(ped, g_modifiers.original_ammo, g_modifiers.original_weapon_ammo)) return;
            g_modifiers.ammo_applied = true;
        }
        native_invoker::invoke<void>(kSetInfiniteAmmo, ped, true);
    }
}

bool shutdown() {
    if (!native_invoker::ready()) return true;
    if (!native_invoker::queue([] {
        g_stopping = true;
        vehicle_spawn::shutdown();
        trainer_features::restore();
        player_progress::shutdown();
        g_weapon_acquisition.reset();
        g_weapon_acquisition_pending.store(false, std::memory_order_release);
        restore_player_modifiers();
        world_features::restore_temporary_settings();
        g_cleanup_complete.store(true, std::memory_order_release);
    })) return false;
    const auto deadline = GetTickCount64() + 3000;
    while (!g_cleanup_complete.load(std::memory_order_acquire) && GetTickCount64() < deadline) Sleep(10);
    return g_cleanup_complete.load(std::memory_order_acquire);
}

bool vehicle_controls_available() noexcept {
    return handlers_available({kGetPlayerPed, kGetVehiclePedIsIn, kSetVehicleEngineOn, kSetVehicleDirtLevel,
        kGetEntityRotation, kSetEntityRotation});
}

bool set_vehicle_engine(bool enabled) {
    if (!vehicle_controls_available()) return false;
    return queue_vehicle_action(Text::ActionQueued, [enabled](auto vehicle) {
        native_invoker::invoke<void>(kSetVehicleEngineOn, vehicle, enabled, true, false);
        return Text::VehicleActionSent;
    });
}

bool clean_current_vehicle() {
    if (!vehicle_controls_available()) return false;
    return queue_vehicle_action(Text::ActionQueued, [](auto vehicle) {
        native_invoker::invoke<void>(kSetVehicleDirtLevel, vehicle, 0.0f);
        return Text::VehicleActionSent;
    });
}

bool upright_current_vehicle() {
    if (!vehicle_controls_available()) return false;
    return queue_vehicle_action(Text::ActionQueued, [](auto vehicle) {
        auto rotation = native_invoker::invoke<NativeVector3>(kGetEntityRotation, vehicle, std::int32_t{2});
        if (!std::isfinite(rotation.z)) return Text::ActionFailed;
        rotation.x = 0;
        rotation.y = 0;
        native_invoker::invoke<void>(kSetEntityRotation, vehicle, rotation, std::int32_t{2}, true);
        return Text::VehicleActionSent;
    });
}

bool location_controls_available() noexcept {
    return trainer_features::teleport_available() &&
        handlers_available({kGetPlayerPed, kGetVehiclePedIsIn, kGetEntityCoords, kGetEntityHeading, kSetCoordsAndHeading});
}

bool save_current_location(std::string name) {
    if (!location_controls_available()) return false;
    if (name.empty() || name.find_first_not_of(" \t") == std::string::npos) {
        g_status.store(Text::LocationNameRequired);
        return false;
    }
    return queue_player_action("Save location", Text::ActionQueued, [name = std::move(name)](auto ped) {
        const auto vehicle = native_invoker::invoke<native_invoker::Entity>(kGetVehiclePedIsIn, ped, false);
        const auto entity = vehicle.IsValid() ? vehicle : ped;
        const auto position = native_invoker::invoke<NativeVector3>(kGetEntityCoords, entity, true);
        const auto heading = native_invoker::invoke<float>(kGetEntityHeading, entity);
        return saved_locations::save({name, position.x, position.y, position.z, heading})
            ? Text::LocationSaved : Text::LocationFileFailed;
    });
}

bool teleport_to_location(saved_locations::Location location) {
    if (!location_controls_available()) return false;
    return queue_player_action("Teleport to saved location", Text::ActionQueued, [location](auto ped) {
        if (!std::isfinite(location.x) || !std::isfinite(location.y) || !std::isfinite(location.z) ||
            !std::isfinite(location.heading)) return Text::ActionFailed;
        const auto vehicle = native_invoker::invoke<native_invoker::Entity>(kGetVehiclePedIsIn, ped, false);
        const auto entity = vehicle.IsValid() ? vehicle : ped;
        return trainer_features::begin_teleport(ped, entity,
            {location.x, location.y, location.z}, location.heading, false);
    });
}

bool remove_saved_location(std::string name) {
    return queue_action(Text::ActionQueued, [name = std::move(name)] {
        return saved_locations::remove(name) ? Text::LocationRemoved : Text::LocationFileFailed;
    });
}

bool stamina_modifiers_available() noexcept {
    return handlers_available({kGetPlayerPed, kDoesEntityExist, kGetStamina, kGetMaxStamina,
        kGetStaminaDepletion, kGetStaminaRecharge, kSetStaminaDepletion, kSetStaminaRecharge});
}

bool set_stamina_modifiers(float depletion, float recharge) {
    if (!stamina_modifiers_available() || !std::isfinite(depletion) || !std::isfinite(recharge) ||
        depletion < 0 || recharge < 0) return false;
    return queue_player_action("Stamina modifiers", Text::ActionQueued, [depletion, recharge](auto) {
        g_modifiers.depletion = depletion;
        g_modifiers.recharge = recharge;
        tick();
        return g_modifiers.original_depletion ? Text::ModifiersApplied : Text::ActionFailed;
    });
}

bool reset_stamina_modifiers() {
    if (!stamina_modifiers_available()) return false;
    return queue_action(Text::ActionQueued, [] {
        restore_player_modifiers();
        g_modifiers.depletion.reset();
        g_modifiers.recharge.reset();
        tick();
        return Text::ModifiersRestored;
    });
}

bool infinite_ammo_available() noexcept {
    return handlers_available({kGetPlayerPed, kDoesEntityExist, kSetInfiniteAmmo});
}

bool infinite_ammo_enabled() noexcept { return g_infinite_ammo_enabled.load(); }

bool set_infinite_ammo(bool enabled) {
    if (!infinite_ammo_available()) return false;
    return queue_action(Text::ActionQueued, [enabled] {
        restore_player_modifiers();
        g_infinite_ammo_enabled.store(enabled);
        tick();
        if (enabled && !g_modifiers.ammo_applied) {
            g_infinite_ammo_enabled.store(false);
            return Text::ActionFailed;
        }
        return Text::ModifiersApplied;
    });
}

bool health_available() noexcept {
    return native_invoker::ready() &&
        native_invoker::find_handler(kGetPlayerPed) &&
        native_invoker::find_handler(kGetEntityHealth) &&
        native_invoker::find_handler(kGetPedMaxHealth) &&
        native_invoker::find_handler(kSetEntityHealth);
}

void refresh_player_health() {
    if (!health_available()) {
        update_health(std::nullopt);
        return;
    }
    if (g_health_refresh_pending.exchange(true, std::memory_order_acq_rel)) return;
    if (!native_invoker::queue([] {
        const auto ped = native_invoker::invoke<native_invoker::Ped>(kGetPlayerPed, std::int32_t{0});
        if (ped.IsValid()) {
            const auto current = native_invoker::invoke<std::int32_t>(kGetEntityHealth, ped);
            const auto maximum = native_invoker::invoke<std::int32_t>(kGetPedMaxHealth, ped);
            if (current >= 0 && maximum > 0) {
                PlayerHealth health{current, maximum};
                if (stamina_modifiers_available()) {
                    const auto stamina = native_invoker::invoke<float>(kGetStamina, ped);
                    const auto maximum_stamina = native_invoker::invoke<float>(kGetMaxStamina, ped);
                    if (std::isfinite(stamina) && std::isfinite(maximum_stamina) && maximum_stamina > 0) {
                        health.stamina = stamina;
                        health.maximum_stamina = maximum_stamina;
                    }
                }
                update_health(health);
            }
            else update_health(std::nullopt);
        } else {
            update_health(std::nullopt);
        }
        g_health_refresh_pending.store(false, std::memory_order_release);
    })) {
        update_health(std::nullopt);
        g_health_refresh_pending.store(false, std::memory_order_release);
    }
}

std::optional<PlayerHealth> player_health() {
    std::lock_guard lock(g_health_mutex);
    if (!native_invoker::ready() || GetTickCount64() - g_health_updated_at > 2000) return std::nullopt;
    return g_health;
}

bool restore_health() {
    if (!health_available()) {
        g_status.store(Text::HealthUnavailable, std::memory_order_release);
        return false;
    }
    return queue_player_action("Restore health", Text::HealthQueued, [](native_invoker::Ped ped) {
        const auto maximum = native_invoker::invoke<std::int32_t>(kGetPedMaxHealth, ped);
        if (maximum <= 0) {
            update_health(std::nullopt);
            squirtlesviper_log::write("Restore health failed: the player's maximum health is unavailable.");
            return Text::HealthFailed;
        }
        const auto before = native_invoker::invoke<std::int32_t>(kGetEntityHealth, ped);
        native_invoker::invoke<void>(kSetEntityHealth, ped, maximum,
            native_invoker::Entity{}, false, std::int32_t{0});
        const auto after = native_invoker::invoke<std::int32_t>(kGetEntityHealth, ped);
        update_health(PlayerHealth{after, maximum});
        squirtlesviper_log::write("Restore health readback. before=" + std::to_string(before) +
            ", maximum=" + std::to_string(maximum) + ", after=" + std::to_string(after));
        return after >= maximum ? Text::HealthRestored : Text::HealthFailed;
    });
}

bool vehicle_repair_available() noexcept {
    return native_invoker::ready() &&
        native_invoker::find_handler(kGetPlayerPed) &&
        native_invoker::find_handler(kGetVehiclePedIsIn) &&
        native_invoker::find_handler(kSetVehicleFixed);
}

bool repair_current_vehicle() {
    if (!vehicle_repair_available()) {
        g_status.store(Text::VehicleRepairUnavailable, std::memory_order_release);
        return false;
    }
    return queue_player_action("Repair vehicle", Text::VehicleRepairQueued, [](native_invoker::Ped ped) {
        const auto vehicle = native_invoker::invoke<native_invoker::Entity>(
            kGetVehiclePedIsIn, ped, /*includeLast=*/false);
        if (!vehicle.IsValid()) {
            squirtlesviper_log::write("Repair vehicle skipped: the player has no current vehicle.");
            return Text::VehicleRequired;
        }
        native_invoker::invoke<void>(kSetVehicleFixed, vehicle);
        return Text::VehicleRepairSent;
    });
}

bool weapon_acquisition_available() noexcept {
    return handlers_available({kGetPlayerPed, kDoesEntityExist, kIsWeaponValid, kHasPedGotWeapon});
}

bool weapon_acquisition_pending() noexcept {
    return g_weapon_acquisition_pending.load(std::memory_order_acquire);
}

bool acquire_weapon(std::uint32_t weapon) {
    if (!weapon || !weapon_acquisition_available() || weapon_acquisition_pending()) return false;
    return queue_player_action("Acquire weapon", Text::ActionQueued, [weapon](native_invoker::Ped ped) {
        if (g_weapon_acquisition) return Text::WeaponAcquisitionWaiting;
        if (g_stopping || !native_invoker::invoke<bool>(kDoesEntityExist, ped)) return Text::LocalPlayerNotReady;
        if (!native_invoker::invoke<bool>(kIsWeaponValid, weapon)) return Text::WeaponUnavailable;
        if (owns_weapon(ped, weapon)) return Text::WeaponAlreadyOwned;
        if (!submit_weapon_acquisition(ped, weapon)) return Text::WeaponAcquisitionRejected;
        g_weapon_acquisition = WeaponAcquisition{ped, weapon, GetTickCount64() + 5000};
        g_weapon_acquisition_pending.store(true, std::memory_order_release);
        return Text::WeaponAcquisitionWaiting;
    });
}

bool ammo_refill_available() noexcept {
    return native_invoker::ready() &&
        native_invoker::find_handler(kGetPlayerPed) &&
        native_invoker::find_handler(kRefillAmmoInCurrentPedWeapon);
}

bool refill_current_weapon() {
    if (!ammo_refill_available()) {
        g_status.store(Text::AmmoRefillUnavailable, std::memory_order_release);
        return false;
    }
    return queue_player_action("Refill current weapon", Text::AmmoRefillQueued, [](native_invoker::Ped ped) {
        const bool refilled = native_invoker::invoke<bool>(kRefillAmmoInCurrentPedWeapon, ped);
        squirtlesviper_log::write(refilled ? "Weapon ammo refill returned success."
                                     : "Weapon ammo refill returned false. Check the equipped weapon.");
        return refilled ? Text::AmmoRefilled : Text::AmmoRefillFailed;
    });
}

bool invincibility_available() noexcept {
    return invincibility_handlers_available();
}

bool invincibility_enabled() noexcept {
    return g_invincibility_enabled.load(std::memory_order_acquire);
}

bool toggle_invincibility() {
    if (!invincibility_handlers_available()) {
        g_status.store(Text::InvincibilityHandlersUnavailable, std::memory_order_release);
        squirtlesviper_log::write("Invincibility rejected: one or more Native handlers are unavailable.");
        return false;
    }

    bool expected = false;
    if (!g_invincibility_request_pending.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
        g_status.store(Text::InvincibilityAlreadyQueued, std::memory_order_release);
        return false;
    }

    const bool enabled = !g_invincibility_enabled.load(std::memory_order_acquire);
    if (!native_invoker::queue([enabled] {
        const auto ped = native_invoker::invoke<native_invoker::Ped>(
            kGetPlayerPed, std::int32_t{0});
        if (!ped.IsValid()) {
            squirtlesviper_log::write("Invincibility failed: GET_PLAYER_PED(0) returned an invalid GUID.");
            g_status.store(Text::InvincibilityPlayerNotReady, std::memory_order_release);
            g_invincibility_request_pending.store(false, std::memory_order_release);
            return;
        }

        native_invoker::invoke<void>(kSetEntityInvincible, ped, enabled);
        g_invincibility_enabled.store(enabled, std::memory_order_release);
        g_invincibility_request_pending.store(false, std::memory_order_release);
        g_status.store(enabled ? Text::InvincibilityEnabled : Text::InvincibilityDisabled,
            std::memory_order_release);

        char message[176]{};
        sprintf_s(message,
            "Invincibility %s: player index=0 GUID.high=0x%016llX GUID.low=0x%016llX Native=0x%016llX",
            enabled ? "ON" : "OFF",
            static_cast<unsigned long long>(ped.High),
            static_cast<unsigned long long>(ped.Low),
            static_cast<unsigned long long>(kSetEntityInvincible));
        squirtlesviper_log::write(message);
    })) {
        g_invincibility_request_pending.store(false, std::memory_order_release);
        g_status.store(Text::InvincibilityQueueFailed, std::memory_order_release);
        squirtlesviper_log::write("Invincibility request rejected: the script-thread queue is unavailable.");
        return false;
    }

    g_status.store(enabled ? Text::InvincibilityEnabling : Text::InvincibilityDisabling,
        std::memory_order_release);
    return true;
}

bool stamina_available() noexcept {
    return native_invoker::ready() &&
        native_invoker::find_handler(kGetPlayerPed) &&
        native_invoker::find_handler(kSetPedStaminaFullFraction);
}

bool restore_stamina() {
    if (!stamina_available()) {
        g_status.store(Text::StaminaHandlersUnavailable, std::memory_order_release);
        return false;
    }
    return queue_player_action("Restore stamina", Text::StaminaQueued,
        [](native_invoker::Ped ped) {
            native_invoker::invoke<void>(kSetPedStaminaFullFraction, ped, 1.0f);
            return Text::StaminaSent;
        });
}

bool wanted_level_available() noexcept {
    return native_invoker::ready() &&
        native_invoker::find_handler(kGetPlayerPed) &&
        native_invoker::find_handler(kSetPlayerWantedLevel) &&
        native_invoker::find_handler(kSetMaxWantedLevel);
}

bool clear_wanted_level() {
    if (!wanted_level_available()) {
        g_status.store(Text::WantedHandlersUnavailable, std::memory_order_release);
        return false;
    }
    return queue_player_action("Clear wanted level", Text::WantedClearQueued,
        [](native_invoker::Ped ped) {
            native_invoker::invoke<void>(kSetPlayerWantedLevel, ped, std::int32_t{0});
            return Text::WantedClearSent;
        });
}

bool set_wanted_level(int level) {
    if (!native_invoker::ready() || !native_invoker::find_handler(kGetPlayerPed) ||
        !native_invoker::find_handler(kSetPlayerWantedLevel)) {
        g_status.store(Text::WantedHandlersUnavailable, std::memory_order_release);
        return false;
    }
    const auto clamped = static_cast<std::int32_t>((std::clamp)(level, 0, 6));
    return queue_player_action("Set wanted level", Text::WantedSetQueued,
        [clamped](native_invoker::Ped ped) {
            native_invoker::invoke<void>(kSetPlayerWantedLevel, ped, clamped);
            squirtlesviper_log::write("Player wanted level requested: " + std::to_string(clamped) + ".");
            return Text::WantedSetSent;
        });
}

bool set_max_wanted_level(int level) {
    if (!native_invoker::ready() || !native_invoker::find_handler(kSetMaxWantedLevel)) {
        g_status.store(Text::MaxWantedHandlerUnavailable, std::memory_order_release);
        return false;
    }
    const int clamped = (std::clamp)(level, 0, 6);
    if (!native_invoker::queue([clamped] {
        native_invoker::invoke<void>(kSetMaxWantedLevel, static_cast<std::int32_t>(clamped));
        squirtlesviper_log::write("Maximum wanted level set to " + std::to_string(clamped) + ".");
        g_status.store(Text::MaxWantedUpdated, std::memory_order_release);
    })) {
        g_status.store(Text::ActionQueueUnavailable, std::memory_order_release);
        return false;
    }
    g_status.store(Text::MaxWantedQueued, std::memory_order_release);
    return true;
}

bool waypoint_teleport_available() noexcept {
    return trainer_features::teleport_available() &&
        handlers_available({kIsWaypointActive, kGetWaypointCoords, kGetEntityHeading});
}

bool teleport_to_waypoint() {
    if (!waypoint_teleport_available()) return false;
    return queue_player_action("Waypoint teleport", Text::WaypointQueued, [](auto ped) {
        if (!native_invoker::invoke<bool>(kIsWaypointActive)) return Text::WaypointRequired;
        const auto waypoint = native_invoker::invoke<NativeVector3>(kGetWaypointCoords);
        if (!std::isfinite(waypoint.x) || !std::isfinite(waypoint.y) || !std::isfinite(waypoint.z) ||
            (waypoint.x == 0 && waypoint.y == 0)) return Text::WaypointInvalid;
        const auto vehicle = native_invoker::invoke<native_invoker::Entity>(kGetVehiclePedIsIn, ped, false);
        const auto entity = vehicle.IsValid() ? vehicle : ped;
        return trainer_features::begin_teleport(ped, entity, {waypoint.x, waypoint.y, waypoint.z},
            native_invoker::invoke<float>(kGetEntityHeading, entity), true);
    });
}

bool cash_available() noexcept {
    return native_invoker::ready() && cash_functions_available(native_invoker::game_image_base());
}

bool set_cash(std::int64_t amount) {
    if (player_progress::cash_busy()) {
        g_status.store(Text::CashTransactionPending);
        return false;
    }
    if (amount < 0) {
        g_status.store(Text::CashInvalidAmount, std::memory_order_release);
        return false;
    }
    if (!cash_available()) {
        g_status.store(Text::CashUnavailable, std::memory_order_release);
        return false;
    }
    if (g_player_action_pending.exchange(true, std::memory_order_acq_rel)) {
        g_status.store(Text::PlayerActionPending, std::memory_order_release);
        return false;
    }
    g_status.store(Text::CashQueued, std::memory_order_release);
    if (!native_invoker::queue([amount] {
        const auto base = native_invoker::game_image_base();
        std::int64_t previous{};
        std::int64_t actual{};
        const char* error = cash_functions_available(base)
            ? apply_cash(base, amount, previous, actual) : "cash functions are unavailable";
        g_status.store(error ? Text::CashFailed : Text::CashUpdated, std::memory_order_release);
        g_player_action_pending.store(false, std::memory_order_release);
        if (error) {
            squirtlesviper_log::write(std::string("Set cash failed: ") + error);
        } else {
            squirtlesviper_log::write("Cash updated. previous=" + std::to_string(previous) +
                ", requested=" + std::to_string(amount) + ", readback=" + std::to_string(actual));
        }
    })) {
        g_player_action_pending.store(false, std::memory_order_release);
        g_status.store(Text::ActionQueueUnavailable, std::memory_order_release);
        return false;
    }
    return true;
}

i18n::Text status() noexcept {
    const auto value = g_status.load(std::memory_order_acquire);
    // The initial "starting" status was never replaced once the runtime came up (seen in the
    // session journal: the footer kept saying "starting" while every feature was available).
    if (value == Text::RuntimeStarting && native_invoker::ready()) return Text::RuntimeReadyStatus;
    return value;
}

void report_status(Text value) {
    g_status.store(value, std::memory_order_release);
    trace::event(trace::Channel::Status, "status.report", {
        {"status", i18n::utf8(i18n::Language::English, value)}, {"status_id", static_cast<int>(value)}});
    squirtlesviper_log::write(i18n::utf8(i18n::Language::English, value));
}

} // namespace game_features
