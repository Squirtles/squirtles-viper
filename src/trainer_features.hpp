#pragma once

#include "i18n.hpp"
#include "native_invoker.hpp"
#include <cstdint>

namespace trainer_features {

enum class Toggle { NoRagdoll, Invisible, LongBreath, BulletproofTyres, VehicleInvincible, Noclip, Nitro, Count };
struct alignas(16) Vector3 { float x{}, y{}, z{}, reserved{}; };

bool available(Toggle feature) noexcept;
bool enabled(Toggle feature) noexcept;
bool set_enabled(Toggle feature, bool value);
bool armour_available() noexcept;
bool refill_armour();
bool fuel_available() noexcept;
bool refill_fuel();
void set_menu_window(void* window) noexcept;
void set_noclip_speed(float speed) noexcept;
void tick(); // Game script thread only.
void restore(); // Game script thread only.

bool teleport_available() noexcept;
bool teleport_busy() noexcept;
i18n::Text begin_teleport(native_invoker::Ped ped, native_invoker::Entity entity,
    Vector3 position, float heading, bool ground);
bool cancel_teleport();

} // namespace trainer_features
