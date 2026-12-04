#include "world_features.hpp"

#include "game_features.hpp"
#include "native_invoker.hpp"
#include "process_memory.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

namespace world_features {
namespace {

using i18n::Text;
constexpr std::uint64_t kGetHours = 0x3D4E6E6637D30DF7;
constexpr std::uint64_t kGetMinutes = 0x47DC2440B1E9DDCE;
constexpr std::uint64_t kSetClock = 0x04D21127C5AD3A60;
constexpr std::uint64_t kSetTimeScale = 0xAF7AB7A9697D509F;
constexpr std::uint64_t kGetWeather = 0xCBD0EB0DF539864D;
constexpr std::uint64_t kSetWeather = 0x5E2192A205C1C357;

// Globals read by the verified Scarlett clock/weather workers.
constexpr std::uintptr_t kTimeScaleRequestRva = 0x06DD88F4;
constexpr std::uintptr_t kWeatherCountRva = 0x0AB45E80;
constexpr std::uintptr_t kWeatherTableRva = 0x0AB45EB8;
constexpr std::uintptr_t kWeatherFrozenRva = 0x0AB461D0;

struct WeatherState {
    std::uint32_t previous{};
    std::uint32_t next{};
    float blend{};
    std::uint8_t frozen{};
};

std::optional<float> g_original_time_scale;
std::optional<WeatherState> g_original_weather;
std::mutex g_state_mutex;
std::optional<WorldState> g_state;
ULONGLONG g_updated_at{};
std::atomic<bool> g_refresh_pending{};

template<typename T>
bool read_value(std::uintptr_t address, T& value) {
    return !process_memory::read(address, {reinterpret_cast<char*>(&value), sizeof(value)});
}

std::vector<std::uint32_t> loaded_weather_types() {
    const auto base = native_invoker::game_image_base();
    std::uint32_t count{};
    std::uintptr_t table{};
    if (!base || !read_value(base + kWeatherCountRva, count) || count > 512 ||
        !read_value(base + kWeatherTableRva, table) || !table) return {};
    std::vector<std::uint32_t> hashes;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t hash{};
        if (!read_value(table + i * 0x38, hash)) return {};
        if (hash && std::find(hashes.begin(), hashes.end(), hash) == hashes.end()) hashes.push_back(hash);
    }
    return hashes;
}

constexpr std::uint32_t joaat(const char* name) {
    std::uint32_t hash{};
    for (; *name; ++name) {
        hash += static_cast<unsigned char>(*name);
        hash += hash << 10;
        hash ^= hash >> 6;
    }
    hash += hash << 3;
    hash ^= hash >> 11;
    hash += hash << 15;
    return hash;
}

} // namespace

bool clock_available() noexcept {
    return native_invoker::ready() && native_invoker::find_handler(kGetHours) &&
        native_invoker::find_handler(kGetMinutes) && native_invoker::find_handler(kSetClock);
}

bool time_scale_available() noexcept {
    return native_invoker::ready() && native_invoker::find_handler(kSetTimeScale);
}

bool weather_available() noexcept {
    return native_invoker::ready() && native_invoker::find_handler(kGetWeather) &&
        native_invoker::find_handler(kSetWeather);
}

void refresh() {
    if (!native_invoker::ready() || g_refresh_pending.exchange(true)) return;
    if (!native_invoker::queue([] {
        WorldState result;
        if (clock_available()) {
            result.hour = native_invoker::invoke<int>(kGetHours);
            result.minute = native_invoker::invoke<int>(kGetMinutes);
        }
        if (weather_available()) result.weather_types = loaded_weather_types();
        {
            std::lock_guard lock(g_state_mutex);
            g_state = std::move(result);
            g_updated_at = GetTickCount64();
        }
        g_refresh_pending.store(false);
    })) g_refresh_pending.store(false);
}

std::optional<WorldState> state() {
    std::lock_guard lock(g_state_mutex);
    if (!native_invoker::ready() || GetTickCount64() - g_updated_at > 2000) return std::nullopt;
    return g_state;
}

bool set_clock(int hour, int minute) {
    if (!clock_available() || hour < 0 || hour > 23 || minute < 0 || minute > 59) return false;
    return game_features::queue_action(Text::ActionQueued, [hour, minute] {
        native_invoker::invoke<void>(kSetClock, hour, minute, 0, true);
        const auto actual_hour = native_invoker::invoke<int>(kGetHours);
        const auto actual_minute = native_invoker::invoke<int>(kGetMinutes);
        return actual_hour == hour && actual_minute == minute ? Text::ClockApplied : Text::ActionFailed;
    });
}

bool set_time_scale(float scale) {
    if (!time_scale_available() || !std::isfinite(scale) || scale < 0.1f || scale > 1.0f) return false;
    return game_features::queue_action(Text::ActionQueued, [scale] {
        if (!g_original_time_scale) {
            float original{};
            if (!read_value(native_invoker::game_image_base() + kTimeScaleRequestRva, original) ||
                !std::isfinite(original) || original <= 0) return Text::ActionFailed;
            g_original_time_scale = original;
        }
        native_invoker::invoke<void>(kSetTimeScale, scale);
        return Text::ModifiersApplied;
    });
}

bool restore_time_scale() {
    if (!time_scale_available()) return false;
    return game_features::queue_action(Text::ActionQueued, [] {
        if (g_original_time_scale) native_invoker::invoke<void>(kSetTimeScale, *g_original_time_scale);
        g_original_time_scale.reset();
        return Text::ModifiersRestored;
    });
}

bool set_weather(std::uint32_t hash) {
    if (!weather_available()) return false;
    return game_features::queue_action(Text::ActionQueued, [hash] {
        const auto types = loaded_weather_types();
        if (std::find(types.begin(), types.end(), hash) == types.end()) return Text::WeatherUnavailable;
        if (!g_original_weather) {
            WeatherState original;
            native_invoker::invoke<void>(kGetWeather, &original.previous, &original.next, &original.blend);
            if (!std::isfinite(original.blend) ||
                !read_value(native_invoker::game_image_base() + kWeatherFrozenRva, original.frozen)) return Text::ActionFailed;
            g_original_weather = original;
        }
        native_invoker::invoke<void>(kSetWeather, hash, hash, 0.0f, true);
        return Text::WeatherApplied;
    });
}

bool restore_weather() {
    if (!weather_available()) return false;
    return game_features::queue_action(Text::ActionQueued, [] {
        if (g_original_weather) {
            const auto& original = *g_original_weather;
            native_invoker::invoke<void>(kSetWeather, original.previous, original.next, original.blend, original.frozen != 0);
        }
        g_original_weather.reset();
        return Text::ModifiersRestored;
    });
}

Text weather_name(std::uint32_t hash) noexcept {
    switch (hash) {
        case joaat("sunny"): case joaat("clear"): case joaat("extrasunny"): return Text::WeatherClear;
        case joaat("clouds"): case joaat("cloudy"): return Text::WeatherClouds;
        case joaat("overcast"): return Text::WeatherOvercast;
        case joaat("rain"): case joaat("drizzle"): return Text::WeatherRain;
        case joaat("thunder"): case joaat("thunderstorm"): return Text::WeatherThunder;
        case joaat("fog"): case joaat("foggy"): case joaat("misty"): return Text::WeatherFog;
        case joaat("snow"): case joaat("snowlight"): case joaat("blizzard"): case joaat("xmas"): return Text::WeatherSnow;
        case joaat("hurricane"): return Text::WeatherHurricane;
        default: return Text::WeatherOther;
    }
}

void restore_temporary_settings() {
    if (g_original_time_scale) native_invoker::invoke<void>(kSetTimeScale, *g_original_time_scale);
    if (g_original_weather) {
        const auto& original = *g_original_weather;
        native_invoker::invoke<void>(kSetWeather, original.previous, original.next, original.blend, original.frozen != 0);
    }
    g_original_time_scale.reset();
    g_original_weather.reset();
}

} // namespace world_features
