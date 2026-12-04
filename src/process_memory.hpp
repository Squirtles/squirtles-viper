#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace process_memory {

inline constexpr std::size_t max_transfer_size = 64 * 1024;
inline constexpr std::size_t max_pattern_size = 256;

using Pattern = std::vector<int>;

struct Matches {
    std::size_t count{};
    std::size_t first{};
};

std::optional<Pattern> parse_pattern(std::string_view text);
Matches find_matches(std::span<const std::uint8_t> data, const Pattern& pattern);

const char* read(std::uintptr_t address, std::span<char> bytes) noexcept;
const char* write(std::uintptr_t address, std::span<const char> bytes) noexcept;
const char* find_pattern(std::string_view module, std::string_view section, const Pattern& pattern,
                         const std::atomic<bool>& stopping, std::uintptr_t& result);

} // namespace process_memory
