#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace saved_locations {

struct Location {
    std::string name;
    float x{};
    float y{};
    float z{};
    float heading{};
};

bool load(std::vector<Location>& locations);
bool save(const Location& location);
bool remove(std::string_view name);

} // namespace saved_locations
