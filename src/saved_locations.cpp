#include "saved_locations.hpp"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>

namespace saved_locations {
namespace {

class FileLock {
public:
    FileLock() : handle_(CreateMutexW(nullptr, FALSE, L"Local\\squirtlesviper.saved-locations")) {
        if (handle_) {
            const auto result = WaitForSingleObject(handle_, 1000);
            locked_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
        }
    }
    ~FileLock() {
        if (locked_) ReleaseMutex(handle_);
        if (handle_) CloseHandle(handle_);
    }
    explicit operator bool() const { return locked_; }
private:
    HANDLE handle_{};
    bool locked_{};
};

std::filesystem::path file_path() {
    const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!size || size > 32768) return {};
    std::wstring directory(size, L'\0');
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", directory.data(), size);
    if (!length || length >= size) return {};
    directory.resize(length);
    return std::filesystem::path(directory) / L"squirtlesviper" / L"locations.txt";
}

bool valid(const Location& location) {
    return !location.name.empty() && location.name.size() < 128 &&
        location.name.find_first_of("\r\n\0", 0, 3) == std::string::npos &&
        std::isfinite(location.x) && std::isfinite(location.y) &&
        std::isfinite(location.z) && std::isfinite(location.heading);
}

bool read_file(const std::filesystem::path& path, std::vector<Location>& locations) {
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error) return false;
    if (!exists) { locations.clear(); return true; }
    std::ifstream stream(path, std::ios::binary);
    stream.imbue(std::locale::classic());
    std::string header;
    if (!std::getline(stream, header) || header != "SQUIRTLESVIPER_LOCATIONS 1") return false;
    std::vector<Location> loaded;
    while (stream >> std::ws && stream.peek() != std::char_traits<char>::eof()) {
        Location location;
        if (!(stream >> std::quoted(location.name) >> location.x >> location.y >> location.z >> location.heading) ||
            !valid(location) || std::any_of(loaded.begin(), loaded.end(), [&](const auto& existing) {
                return existing.name == location.name;
            })) return false;
        loaded.push_back(std::move(location));
    }
    if (stream.bad()) return false;
    locations = std::move(loaded);
    return true;
}

bool write_file(const std::filesystem::path& path, const std::vector<Location>& locations) {
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) return false;
    auto temporary = path;
    temporary += L".tmp." + std::to_wstring(GetCurrentProcessId());
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        stream.imbue(std::locale::classic());
        stream << "SQUIRTLESVIPER_LOCATIONS 1\n" << std::setprecision(std::numeric_limits<float>::max_digits10);
        for (const auto& location : locations) {
            stream << std::quoted(location.name) << ' ' << location.x << ' ' << location.y << ' '
                << location.z << ' ' << location.heading << '\n';
        }
        stream.flush();
        stream.close();
        if (!stream) return false;
    }
    if (MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    std::filesystem::remove(temporary, error);
    return false;
}

} // namespace

bool load(std::vector<Location>& locations) {
    const auto path = file_path();
    FileLock lock;
    return !path.empty() && lock && read_file(path, locations);
}

bool save(const Location& location) {
    if (!valid(location)) return false;
    const auto path = file_path();
    FileLock lock;
    std::vector<Location> locations;
    if (path.empty() || !lock || !read_file(path, locations)) return false;
    const auto existing = std::find_if(locations.begin(), locations.end(), [&](const auto& item) {
        return item.name == location.name;
    });
    if (existing == locations.end()) locations.push_back(location);
    else *existing = location;
    return write_file(path, locations);
}

bool remove(std::string_view name) {
    const auto path = file_path();
    FileLock lock;
    std::vector<Location> locations;
    if (path.empty() || !lock || !read_file(path, locations)) return false;
    std::erase_if(locations, [&](const auto& location) { return location.name == name; });
    return write_file(path, locations);
}

} // namespace saved_locations
