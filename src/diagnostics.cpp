#include "diagnostics.hpp"

#include "game_features.hpp"
#include "logger.hpp"
#include "native_invoker.hpp"

#include <Windows.h>
#include <TlHelp32.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace diagnostics {
namespace {

std::string to_utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                        result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring local_app_data() {
    DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!size || size > 32768) return {};
    std::wstring value(size, L'\0');
    size = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), size);
    if (!size) return {};
    value.resize(size);
    return value;
}

std::string hex(std::uint64_t value) {
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "0x%llX", static_cast<unsigned long long>(value));
    return buffer;
}

const char* yes_no(bool value) { return value ? "yes" : "no"; }

bool readable(const void* address, std::size_t length) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info))) return false;
    if (info.State != MEM_COMMIT) return false;
    if (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const auto begin = reinterpret_cast<std::uintptr_t>(address);
    const auto region_end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    return begin + length <= region_end;
}

void append_pe_info(std::ostringstream& out, std::uintptr_t base) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!readable(dos, sizeof(IMAGE_DOS_HEADER)) || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        out << "PE header: unreadable\n";
        return;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
    if (!readable(nt, sizeof(IMAGE_NT_HEADERS64)) || nt->Signature != IMAGE_NT_SIGNATURE) {
        out << "PE header: invalid\n";
        return;
    }
    out << "PE timestamp: " << hex(nt->FileHeader.TimeDateStamp) << '\n';
    out << "PE image size: " << hex(nt->OptionalHeader.SizeOfImage) << '\n';
    out << "PE entry point RVA: " << hex(nt->OptionalHeader.AddressOfEntryPoint) << '\n';
}

void append_modules(std::ostringstream& out) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) {
        out << "(module snapshot failed, error " << GetLastError() << ")\n";
        return;
    }
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::size_t count = 0;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            out << "  " << hex(reinterpret_cast<std::uintptr_t>(entry.modBaseAddr)) << "  "
                << hex(entry.modBaseSize) << "  " << to_utf8(entry.szModule) << '\n';
            ++count;
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    out << "(" << count << " modules)\n";
}

void append_file(std::ostringstream& out, const std::filesystem::path& path, std::size_t limit) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        out << "(not found: " << to_utf8(path.wstring()) << ")\n";
        return;
    }
    std::string data((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (data.size() > limit) data.resize(limit);
    out << data;
    if (!data.empty() && data.back() != '\n') out << '\n';
}

std::string timestamp_for_name() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char buffer[40]{};
    std::snprintf(buffer, sizeof(buffer), "%04u%02u%02u-%02u%02u%02u",
                  static_cast<unsigned>(time.wYear), static_cast<unsigned>(time.wMonth), static_cast<unsigned>(time.wDay),
                  static_cast<unsigned>(time.wHour), static_cast<unsigned>(time.wMinute), static_cast<unsigned>(time.wSecond));
    return buffer;
}

} // namespace

std::string build_report() {
    std::ostringstream out;
    const auto local = local_app_data();
    const std::filesystem::path root = std::filesystem::path(local) / L"squirtlesviper";

    out << "=== Squirtles VIper diagnostic report ===\n";
    out << "Generated: " << timestamp_for_name() << " (local time)\n";
    out << "Built: " << __DATE__ << ' ' << __TIME__ << '\n';
    out << "Process ID: " << GetCurrentProcessId() << '\n';
    {
        wchar_t exe[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        out << "Process image: " << to_utf8(std::wstring(exe, length)) << '\n';
    }

    out << "\n--- Game image ---\n";
    const auto base = native_invoker::game_image_base();
    out << "Native runtime ready: " << yes_no(native_invoker::ready()) << '\n';
    out << "Native handlers found: " << native_invoker::handler_count() << '\n';
    out << "Native runtime status: " << to_utf8(native_invoker::status()) << '\n';
    out << "Game image base: " << hex(base) << '\n';
    if (base) append_pe_info(out, base);

    out << "\n--- Feature availability ---\n";
    out << "health: " << yes_no(game_features::health_available()) << '\n';
    out << "invincibility: " << yes_no(game_features::invincibility_available()) << '\n';
    out << "stamina: " << yes_no(game_features::stamina_available()) << '\n';
    out << "stamina modifiers: " << yes_no(game_features::stamina_modifiers_available()) << '\n';
    out << "wanted level: " << yes_no(game_features::wanted_level_available()) << '\n';
    out << "cash: " << yes_no(game_features::cash_available()) << '\n';
    out << "waypoint teleport: " << yes_no(game_features::waypoint_teleport_available()) << '\n';
    out << "saved locations: " << yes_no(game_features::location_controls_available()) << '\n';
    out << "vehicle controls: " << yes_no(game_features::vehicle_controls_available()) << '\n';
    out << "vehicle repair: " << yes_no(game_features::vehicle_repair_available()) << '\n';
    out << "ammo refill: " << yes_no(game_features::ammo_refill_available()) << '\n';
    out << "infinite ammo: " << yes_no(game_features::infinite_ammo_available()) << '\n';
    out << "weapon acquisition: " << yes_no(game_features::weapon_acquisition_available()) << '\n';
    if (const auto health = game_features::player_health()) {
        out << "player health: " << health->current << " / " << health->maximum << '\n';
        if (health->stamina && health->maximum_stamina)
            out << "player stamina: " << *health->stamina << " / " << *health->maximum_stamina << '\n';
    }

    out << "\n--- Loaded modules ---\n";
    append_modules(out);

    out << "\n--- Saved locations ---\n";
    append_file(out, root / L"locations.txt", 64 * 1024);

    out << "\n--- Lua scripts ---\n";
    {
        std::error_code error;
        const auto scripts = root / L"scripts";
        bool any = false;
        for (std::filesystem::directory_iterator it(scripts, error), end; !error && it != end; it.increment(error)) {
            if (it->path().extension() == L".lua") {
                out << "  " << to_utf8(it->path().filename().wstring()) << '\n';
                any = true;
            }
        }
        if (!any) out << "(none)\n";
    }

    out << "\n--- Log ---\n";
    for (const auto& line : squirtlesviper_log::recent(100000)) out << line;
    return out.str();
}

std::wstring export_report(std::string* report_out) {
    const auto local = local_app_data();
    if (local.empty()) return {};
    std::string report = build_report();

    std::error_code error;
    const auto directory = std::filesystem::path(local) / L"squirtlesviper" / L"exports";
    std::filesystem::create_directories(directory, error);
    if (error) return {};

    const std::string stamp = timestamp_for_name();
    const auto path = directory / (std::wstring(L"squirtlesviper-report-") +
        std::wstring(stamp.begin(), stamp.end()) + L".txt");
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) return {};
    stream << report;
    stream.close();
    if (!stream) return {};
    if (report_out) *report_out = std::move(report);
    return path.wstring();
}

} // namespace diagnostics
