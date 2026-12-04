#include "process_memory.hpp"

#include "native_invoker.hpp"
#include "trace.hpp"

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <limits>
#include <string>

namespace process_memory {
namespace {

std::uintptr_t range_end(std::uintptr_t address, std::size_t size) noexcept {
    if (address == 0 || size == 0 || size > std::numeric_limits<std::uintptr_t>::max() - address) {
        return 0;
    }
    return address + size;
}

bool query_region(std::uintptr_t address, MEMORY_BASIC_INFORMATION& region,
                  std::uintptr_t& end) noexcept {
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region))) return false;
    end = range_end(reinterpret_cast<std::uintptr_t>(region.BaseAddress), region.RegionSize);
    return end > address;
}

bool is_accessible(const MEMORY_BASIC_INFORMATION& region, bool writing) noexcept {
    if (region.State != MEM_COMMIT || (region.Protect & PAGE_GUARD) != 0) return false;
    switch (region.Protect & 0xff) {
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
            return true;
        case PAGE_READONLY:
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            return !writing;
        default:
            return false;
    }
}

bool check_range(std::uintptr_t address, std::size_t size, bool writing) noexcept {
    const auto end = range_end(address, size);
    if (!end) return false;
    while (address < end) {
        MEMORY_BASIC_INFORMATION region{};
        std::uintptr_t region_end{};
        if (!query_region(address, region, region_end) || !is_accessible(region, writing)) return false;
        address = region_end;
    }
    return true;
}

bool copy_from_process(std::uintptr_t address, void* buffer, std::size_t size) noexcept {
    SIZE_T copied{};
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
        buffer, size, &copied) && copied == size;
}

bool copy_to_process(std::uintptr_t address, const char* buffer, std::size_t size) noexcept {
#if defined(_MSC_VER)
    // Keep the write fault local if the memory mapping changed after validation.
    __try {
        std::memcpy(reinterpret_cast<void*>(address), buffer, size);
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
#else
    SIZE_T copied{};
    return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address),
        buffer, size, &copied) && copied == size;
#endif
}

struct ModuleReference {
    HMODULE handle{};
    ~ModuleReference() { if (handle) FreeLibrary(handle); }
};

const char* section_bounds(std::uintptr_t base, std::string_view name,
                           std::uintptr_t& start, std::uintptr_t& end) noexcept {
    IMAGE_DOS_HEADER dos{};
    if (!copy_from_process(base, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
        dos.e_lfanew < static_cast<LONG>(sizeof(dos)) || dos.e_lfanew > 64 * 1024) {
        return "invalid module DOS header";
    }
    const auto nt_address = range_end(base, static_cast<std::size_t>(dos.e_lfanew));
    IMAGE_NT_HEADERS64 nt{};
    if (!nt_address || !copy_from_process(nt_address, &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt.FileHeader.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64)) {
        return "invalid module PE header";
    }

    const auto image_end = range_end(base, nt.OptionalHeader.SizeOfImage);
    const auto headers_end = range_end(base, nt.OptionalHeader.SizeOfHeaders);
    const auto sections_address = range_end(nt_address, offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
        nt.FileHeader.SizeOfOptionalHeader);
    const auto sections_end = range_end(sections_address,
        nt.FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER));
    if (!image_end || !headers_end || headers_end > image_end || !sections_end || sections_end > headers_end) {
        return "invalid module section table";
    }
    for (auto address = sections_address; address < sections_end; address += sizeof(IMAGE_SECTION_HEADER)) {
        IMAGE_SECTION_HEADER section{};
        if (!copy_from_process(address, &section, sizeof(section))) return "module section table is unreadable";
        const auto* section_name = reinterpret_cast<const char*>(section.Name);
        const auto* name_end = std::find(section_name, section_name + sizeof(section.Name), '\0');
        if (std::string_view(section_name, name_end) != name) continue;
        start = range_end(base, section.VirtualAddress);
        end = range_end(start, section.Misc.VirtualSize ? section.Misc.VirtualSize : section.SizeOfRawData);
        if (!end || end > image_end) return "invalid module section range";
        return nullptr;
    }
    return "module section was not found";
}

} // namespace

std::optional<Pattern> parse_pattern(std::string_view text) {
    Pattern pattern;
    const auto is_space = [](char value) { return std::isspace(static_cast<unsigned char>(value)) != 0; };
    while (!text.empty()) {
        const auto first = std::find_if_not(text.begin(), text.end(), is_space);
        text.remove_prefix(first - text.begin());
        if (text.empty()) break;
        const auto token_end = std::find_if(text.begin(), text.end(), is_space);
        const auto token = text.substr(0, token_end - text.begin());
        if (token.size() != 2 || pattern.size() == max_pattern_size) return std::nullopt;

        int byte = -1;
        if (token != "??") {
            unsigned value{};
            const auto parsed = std::from_chars(token.data(), token.data() + token.size(), value, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size()) return std::nullopt;
            byte = static_cast<int>(value);
        }
        pattern.push_back(byte);
        text.remove_prefix(token.size());
    }
    if (pattern.empty()) return std::nullopt;
    return pattern;
}

Matches find_matches(std::span<const std::uint8_t> data, const Pattern& pattern) {
    Matches matches;
    if (pattern.empty() || data.size() < pattern.size()) return matches;
    const auto anchor = std::find_if(pattern.begin(), pattern.end(), [](int byte) { return byte >= 0; });
    const auto anchor_offset = static_cast<std::size_t>(anchor - pattern.begin());
    const auto limit = data.size() - pattern.size() + 1;
    for (std::size_t offset = 0; offset < limit; ++offset) {
        if (anchor != pattern.end()) {
            const auto* found = static_cast<const std::uint8_t*>(
                std::memchr(data.data() + offset + anchor_offset, *anchor, limit - offset));
            if (!found) break;
            offset = found - data.data() - anchor_offset;
        }
        const auto* candidate = data.data() + offset;
        const auto mismatched = std::mismatch(pattern.begin(), pattern.end(), candidate,
            [](int expected, std::uint8_t actual) { return expected < 0 || expected == actual; });
        if (mismatched.first == pattern.end()) {
            if (++matches.count == 2) break;
            matches.first = offset;
        }
    }
    return matches;
}

namespace {
void trace_transfer(const char* name, std::uintptr_t address, const void* data, std::size_t size,
                    const char* error) noexcept {
    try {
        const auto base = native_invoker::cached_image_base();
        const auto image_rva = base && address >= base && address < base + 0x0B06D000ull
            ? trace::hex(address - base) : std::string("-");
        trace::event(trace::Channel::Memory, name, {
            {"address", trace::hex(address)},
            {"game_rva", image_rva},
            {"size", static_cast<unsigned long long>(size)},
            {"result", error ? error : "ok"},
            {"bytes", error ? std::string("-") : trace::hex_bytes(data, size, 64)},
        });
    } catch (...) {
    }
}
} // namespace

const char* read(std::uintptr_t address, std::span<char> bytes) noexcept {
    const char* error = !check_range(address, bytes.size(), false) ? "memory range is not readable"
        : copy_from_process(address, bytes.data(), bytes.size()) ? nullptr : "memory read failed";
    trace_transfer("memory.read", address, bytes.data(), bytes.size(), error);
    return error;
}

const char* write(std::uintptr_t address, std::span<const char> bytes) noexcept {
    const char* error = !check_range(address, bytes.size(), true) ? "memory range is not writable data"
        : copy_to_process(address, bytes.data(), bytes.size()) ? nullptr : "memory write failed";
    trace_transfer("memory.write", address, bytes.data(), bytes.size(), error);
    return error;
}

namespace {
const char* find_pattern_impl(std::string_view module, std::string_view section, const Pattern& pattern,
                              const std::atomic<bool>& stopping, std::uintptr_t& result);
}

const char* find_pattern(std::string_view module, std::string_view section, const Pattern& pattern,
                         const std::atomic<bool>& stopping, std::uintptr_t& result) {
    const auto started = trace::session_ms();
    const char* error = find_pattern_impl(module, section, pattern, stopping, result);
    try {
        std::string text;
        for (const int byte : pattern) {
            if (!text.empty()) text += ' ';
            if (byte < 0) text += "??";
            else text += trace::hex_bytes(&byte, 1, 1);
        }
        const auto base = native_invoker::cached_image_base();
        trace::event(trace::Channel::Memory, "memory.find_pattern", {
            {"module", std::string(module)},
            {"section", std::string(section)},
            {"pattern", text},
            {"result", error ? error : "ok"},
            {"address", trace::hex(error ? 0 : result)},
            {"game_rva", !error && base && module == "game" ? trace::hex(result - base) : std::string("-")},
            {"ms", static_cast<unsigned long long>(trace::session_ms() - started)},
        });
    } catch (...) {
    }
    return error;
}

namespace {
const char* find_pattern_impl(std::string_view module, std::string_view section, const Pattern& pattern,
                              const std::atomic<bool>& stopping, std::uintptr_t& result) {
    ModuleReference reference;
    std::uintptr_t base{};
    if (module == "game") {
        base = native_invoker::game_image_base();
        if (!base) return "game image is unavailable";
    } else if (module == "self") {
        base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    } else {
        const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, module.data(),
            static_cast<int>(module.size()), nullptr, 0);
        if (!size) return "module name must be UTF-8";
        std::wstring name(size, L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, module.data(), static_cast<int>(module.size()),
            name.data(), size);
        if (!GetModuleHandleExW(0, name.c_str(), &reference.handle)) return "module was not found";
        base = reinterpret_cast<std::uintptr_t>(reference.handle);
    }

    std::uintptr_t start{}, end{};
    if (const char* error = section_bounds(base, section, start, end)) return error;
    std::vector<std::uint8_t> buffer(max_transfer_size + pattern.size() - 1);
    std::size_t carry{};
    result = 0;
    for (auto address = start; address < end;) {
        if (stopping.load(std::memory_order_acquire)) return "memory scanner stopped";
        MEMORY_BASIC_INFORMATION region{};
        std::uintptr_t region_end{};
        if (!query_region(address, region, region_end)) return "module section query failed";
        if (!is_accessible(region, false)) {
            address = region_end;
            carry = 0;
            continue;
        }

        const auto size = std::min({max_transfer_size, end - address, region_end - address});
        if (!copy_from_process(address, buffer.data() + carry, size)) return "module section read failed";
        const auto filled = carry + size;
        const auto matches = find_matches({buffer.data(), filled}, pattern);
        if (matches.count == 2 || (matches.count == 1 && result)) return "pattern matched multiple addresses";
        if (matches.count == 1) result = address - carry + matches.first;

        carry = std::min(pattern.size() - 1, filled);
        std::memmove(buffer.data(), buffer.data() + filled - carry, carry);
        address += size;
    }
    return result ? nullptr : "pattern was not found";
}
} // namespace

} // namespace process_memory
