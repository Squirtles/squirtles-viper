#pragma once

#include "i18n.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace world_features {

struct WorldState {
    int hour{-1};
    int minute{-1};
    std::vector<std::uint32_t> weather_types;
};

bool clock_available() noexcept;
bool time_scale_available() noexcept;
bool weather_available() noexcept;
void refresh();
std::optional<WorldState> state();
bool set_clock(int hour, int minute);
bool set_time_scale(float scale);
bool restore_time_scale();
bool set_weather(std::uint32_t hash);
bool restore_weather();
i18n::Text weather_name(std::uint32_t hash) noexcept;
void restore_temporary_settings();

} // namespace world_features
