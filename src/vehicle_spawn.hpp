#pragma once
#include "i18n.hpp"
#include <cstddef>
#include <string_view>

namespace vehicle_spawn {
bool available() noexcept;
bool busy() noexcept;
std::size_t preset_count() noexcept;
// Index 0 copies the occupied model; indices 1..N use the embedded catalog.
const char* preset_name(std::size_t index, i18n::Language language) noexcept;
const char* preset_internal_name(std::size_t index) noexcept;
std::size_t preset_category(std::size_t index) noexcept;
bool preset_matches(std::size_t index, std::string_view search) noexcept;
std::size_t category_count() noexcept;
i18n::Text category_name(std::size_t category) noexcept;
bool spawn(std::size_t preset, float distance);
bool cancel();
void tick(); // Script thread only.
void shutdown(); // Script thread only; submitted requests remain owned by the game.
}
