#include "moddata.hpp"

#include "game_features.hpp"
#include "i18n.hpp"
#include "logger.hpp"
#include "native_invoker.hpp"
#include "player_progress.hpp"
#include "saved_locations.hpp"
#include "trainer_features.hpp"
#include "vehicle_spawn.hpp"
#include "world_features.hpp"

#include <Windows.h>
#include <TlHelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace moddata {
namespace {

struct WeaponPreset {
    std::uint32_t key;
    const char* name;
    int category;
};

constexpr WeaponPreset kWeapons[]{
#include "weapon_catalog.inc"
};

constexpr const char* kWeaponCategories[]{
    "Pistols", "Revolvers", "Submachine Guns", "Shotguns", "Assault Rifles", "Tactical Rifles",
    "Sniper Rifles", "Machine Guns", "Launchers", "Explosives", "Special", "Melee", "Sports", "Equipment",
};

// Natives used for read-only state snapshots (same hashes as game_features.cpp).
constexpr std::uint64_t kGetPlayerPed = 0x2DFE46C8D8A0DAA1;
constexpr std::uint64_t kDoesEntityExist = 0xD1F0E9882BD42914;
constexpr std::uint64_t kGetVehiclePedIsIn = 0xE5D157829F6B52FE;
constexpr std::uint64_t kGetEntityCoords = 0x6C660BB25792A0F9;
constexpr std::uint64_t kGetEntityHeading = 0x91D0AAF83DCF226A;
constexpr std::uint64_t kGetEntityHealth = 0x158C3F087DC97878;
constexpr std::uint64_t kGetPedMaxHealth = 0x17CDB10CB8FF5BE9;
constexpr std::uint64_t kGetEntityRotation = 0x3CD34B701F635079;

struct NativeInfo {
    std::string name;
    std::string name_space;
    std::string confidence;
    std::string parameters;
    std::string return_type;
    std::string database_rva;
    std::uint64_t ida_rva{};
};

std::mutex g_names_mutex;
std::atomic<bool> g_names_loaded{};
std::unordered_map<std::uint64_t, NativeInfo> g_names;
std::wstring g_names_path;
std::mutex g_dump_mutex;
std::atomic<bool> g_snapshot_pending{};

struct VerifiedNative {
    std::uint64_t hash;
    const char* name;
    const char* signature;
};
constexpr VerifiedNative kVerified[]{
#include "verified_natives.inc"
};

const VerifiedNative* verified(std::uint64_t hash) noexcept {
    for (const auto& item : kVerified) if (item.hash == hash) return &item;
    return nullptr;
}

std::shared_mutex g_user_mutex;
std::unordered_map<std::uint64_t, const char*> g_user_names;
std::deque<std::string> g_user_storage; // never shrinks, so returned pointers stay valid

std::unordered_map<std::uint64_t, NativeSignature> g_signatures;
std::atomic<bool> g_signatures_loaded{};

std::mutex g_snapshot_mutex;
std::vector<std::pair<std::string, std::string>> g_latest_snapshot;

std::filesystem::path user_names_path() {
    return std::filesystem::path(trace::app_root()) / L"data" / L"user_names.tsv";
}

void load_user_names() {
    std::ifstream stream(user_names_path(), std::ios::binary);
    std::string line;
    std::unique_lock lock(g_user_mutex);
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::uint64_t hash{};
        try { hash = std::stoull(line.substr(0, tab), nullptr, 16); } catch (...) { continue; }
        g_user_storage.push_back(line.substr(tab + 1));
        g_user_names[hash] = g_user_storage.back().c_str();
    }
}

void load_signatures(const std::vector<std::filesystem::path>& directories) {
    for (const auto& directory : directories) {
        std::ifstream stream(directory / L"native_signatures.tsv", std::ios::binary);
        if (!stream) continue;
        std::string line;
        while (std::getline(stream, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#' || line.rfind("hash", 0) == 0) continue;
            std::vector<std::string> cols;
            std::size_t start = 0;
            for (;;) {
                const auto tab = line.find('\t', start);
                cols.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
                if (tab == std::string::npos) break;
                start = tab + 1;
            }
            if (cols.size() < 6) continue;
            NativeSignature signature;
            try { signature.rva = static_cast<std::uint32_t>(std::stoul(cols[1], nullptr, 16)); } catch (...) { continue; }
            signature.name_space = cols[2];
            signature.argc = std::atoi(cols[3].c_str());
            std::size_t p = 0;
            while (p < cols[4].size()) {
                const auto comma = cols[4].find(',', p);
                signature.args.push_back(cols[4].substr(p, comma == std::string::npos ? std::string::npos : comma - p));
                if (comma == std::string::npos) break;
                p = comma + 1;
            }
            signature.returns = cols[5];
            try { g_signatures.emplace(std::stoull(cols[0], nullptr, 16), std::move(signature)); } catch (...) {}
        }
        if (!g_signatures.empty()) {
            squirtlesviper_log::write("Native signatures: " + std::to_string(g_signatures.size()) + " entries from " +
                trace::to_utf8((directory / L"native_signatures.tsv").wstring()));
            break;
        }
    }
    g_signatures_loaded.store(true, std::memory_order_release);
}

using trace::hex;

std::string unquote(std::string value) {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '"' && i + 1 < value.size() && value[i + 1] == '"') ++i;
        out.push_back(value[i]);
    }
    return out;
}

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> fields;
    std::size_t start = 0;
    for (;;) {
        const auto tab = line.find('\t', start);
        fields.push_back(unquote(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start)));
        if (tab == std::string::npos) break;
        start = tab + 1;
    }
    return fields;
}

std::uint64_t parse_hex(const std::string& text) {
    try {
        return std::stoull(text, nullptr, 16);
    } catch (...) {
        return 0;
    }
}

std::filesystem::path module_directory() {
    HMODULE self{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&module_directory), &self)) return {};
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return {};
    return std::filesystem::path(std::wstring(path, length)).parent_path();
}

bool readable(std::uintptr_t address, std::size_t length) {
    if (!address) return false;
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info))) return false;
    if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    const auto end = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    return address + length <= end;
}

std::string safe_cstring(std::uintptr_t address, std::size_t limit = 256) {
    std::string out;
    for (std::size_t i = 0; i < limit; ++i) {
        if (!readable(address + i, 1)) break;
        const char c = *reinterpret_cast<const char*>(address + i);
        if (!c) break;
        out.push_back(c);
    }
    return out;
}

const IMAGE_NT_HEADERS64* nt_headers(std::uintptr_t base) {
    if (!readable(base, sizeof(IMAGE_DOS_HEADER))) return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return nullptr;
    const auto address = base + static_cast<std::uintptr_t>(dos->e_lfanew);
    if (!readable(address, sizeof(IMAGE_NT_HEADERS64))) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(address);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt : nullptr;
}

std::string protect_name(DWORD protect) {
    std::string out;
    switch (protect & 0xFF) {
        case PAGE_NOACCESS: out = "---"; break;
        case PAGE_READONLY: out = "R--"; break;
        case PAGE_READWRITE: out = "RW-"; break;
        case PAGE_WRITECOPY: out = "RC-"; break;
        case PAGE_EXECUTE: out = "--X"; break;
        case PAGE_EXECUTE_READ: out = "R-X"; break;
        case PAGE_EXECUTE_READWRITE: out = "RWX"; break;
        case PAGE_EXECUTE_WRITECOPY: out = "RCX"; break;
        default: out = hex(protect); break;
    }
    if (protect & PAGE_GUARD) out += "+guard";
    return out;
}

std::string section_flags(DWORD characteristics) {
    std::string out;
    if (characteristics & IMAGE_SCN_MEM_READ) out += 'R';
    if (characteristics & IMAGE_SCN_MEM_WRITE) out += 'W';
    if (characteristics & IMAGE_SCN_MEM_EXECUTE) out += 'X';
    if (characteristics & IMAGE_SCN_CNT_CODE) out += " code";
    if (characteristics & IMAGE_SCN_CNT_INITIALIZED_DATA) out += " idata";
    if (characteristics & IMAGE_SCN_CNT_UNINITIALIZED_DATA) out += " udata";
    return out;
}

constexpr const char* kDirectoryNames[16]{
    "EXPORT", "IMPORT", "RESOURCE", "EXCEPTION", "SECURITY", "BASERELOC", "DEBUG", "ARCHITECTURE",
    "GLOBALPTR", "TLS", "LOAD_CONFIG", "BOUND_IMPORT", "IAT", "DELAY_IMPORT", "COM_DESCRIPTOR", "RESERVED",
};

std::string game_image_text(std::uintptr_t base) {
    std::ostringstream out;
    out << "Game image\n==========\n";
    out << "base: " << hex(base) << '\n';
    const auto* nt = nt_headers(base);
    if (!nt) {
        out << "PE headers: unreadable\n";
        return out.str();
    }
    const auto& file = nt->FileHeader;
    const auto& opt = nt->OptionalHeader;
    out << "machine: " << hex(file.Machine) << '\n';
    out << "timestamp: " << hex(file.TimeDateStamp) << '\n';
    out << "sections: " << file.NumberOfSections << '\n';
    out << "characteristics: " << hex(file.Characteristics) << '\n';
    out << "image size: " << hex(opt.SizeOfImage) << '\n';
    out << "headers size: " << hex(opt.SizeOfHeaders) << '\n';
    out << "preferred image base: " << hex(opt.ImageBase) << '\n';
    out << "entry point RVA: " << hex(opt.AddressOfEntryPoint) << "  VA: " << hex(base + opt.AddressOfEntryPoint) << '\n';
    out << "code base RVA: " << hex(opt.BaseOfCode) << '\n';
    out << "subsystem: " << opt.Subsystem << "  dll characteristics: " << hex(opt.DllCharacteristics) << '\n';
    out << "linker: " << static_cast<int>(opt.MajorLinkerVersion) << '.' << static_cast<int>(opt.MinorLinkerVersion) << '\n';
    out << "OS version: " << opt.MajorOperatingSystemVersion << '.' << opt.MinorOperatingSystemVersion << '\n';
    out << "checksum: " << hex(opt.CheckSum) << '\n';
    out << "stack reserve/commit: " << hex(opt.SizeOfStackReserve) << " / " << hex(opt.SizeOfStackCommit) << '\n';
    out << "rebase delta (actual - preferred): " << hex(base - opt.ImageBase) << '\n';
    out << "\nData directories\n----------------\n";
    for (DWORD i = 0; i < opt.NumberOfRvaAndSizes && i < 16; ++i) {
        const auto& dir = opt.DataDirectory[i];
        char line[160]{};
        std::snprintf(line, sizeof(line), "%-15s rva=0x%08lX size=0x%08lX\n", kDirectoryNames[i],
            static_cast<unsigned long>(dir.VirtualAddress), static_cast<unsigned long>(dir.Size));
        out << line;
    }
    if (opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size) {
        out << "\nRUNTIME_FUNCTION entries: "
            << opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size / sizeof(RUNTIME_FUNCTION) << '\n';
    }
    return out.str();
}

std::string sections_tsv(std::uintptr_t base) {
    std::ostringstream out;
    out << "name\trva\tva\tvirtual_size\traw_size\traw_offset\tcharacteristics\tflags\n";
    const auto* nt = nt_headers(base);
    if (!nt) return out.str();
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (!readable(reinterpret_cast<std::uintptr_t>(&sections[i]), sizeof(IMAGE_SECTION_HEADER))) break;
        const auto& s = sections[i];
        char name[9]{};
        std::memcpy(name, s.Name, 8);
        out << name << '\t' << hex(s.VirtualAddress) << '\t' << hex(base + s.VirtualAddress) << '\t'
            << hex(s.Misc.VirtualSize) << '\t' << hex(s.SizeOfRawData) << '\t' << hex(s.PointerToRawData) << '\t'
            << hex(s.Characteristics) << '\t' << section_flags(s.Characteristics) << '\n';
    }
    return out.str();
}

std::string imports_tsv(std::uintptr_t base) {
    std::ostringstream out;
    out << "module\tfunction\tordinal\tiat_rva\tiat_va\tresolved_target\n";
    const auto* nt = nt_headers(base);
    if (!nt) return out.str();
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return out.str();
    std::size_t rows = 0;
    for (auto desc_address = base + dir.VirtualAddress;
         readable(desc_address, sizeof(IMAGE_IMPORT_DESCRIPTOR)) && rows < 50000;
         desc_address += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(desc_address);
        if (!desc->Name && !desc->FirstThunk) break;
        const auto module = safe_cstring(base + desc->Name);
        const auto lookup_rva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
        for (std::size_t index = 0; rows < 50000; ++index, ++rows) {
            const auto lookup = base + lookup_rva + index * sizeof(std::uint64_t);
            const auto iat = base + desc->FirstThunk + index * sizeof(std::uint64_t);
            if (!readable(lookup, 8) || !readable(iat, 8)) break;
            const auto entry = *reinterpret_cast<const std::uint64_t*>(lookup);
            if (!entry) break;
            std::string function;
            std::string ordinal = "-";
            if (entry & IMAGE_ORDINAL_FLAG64) {
                ordinal = std::to_string(IMAGE_ORDINAL64(entry));
            } else if (readable(base + static_cast<std::uintptr_t>(entry & 0x7FFFFFFF), 3)) {
                function = safe_cstring(base + static_cast<std::uintptr_t>(entry & 0x7FFFFFFF) + 2);
            }
            out << module << '\t' << (function.empty() ? "-" : function) << '\t' << ordinal << '\t'
                << hex(iat - base) << '\t' << hex(iat) << '\t' << hex(*reinterpret_cast<const std::uint64_t*>(iat)) << '\n';
        }
    }
    return out.str();
}

std::string exports_tsv(std::uintptr_t base) {
    std::ostringstream out;
    out << "ordinal\tname\trva\tva\n";
    const auto* nt = nt_headers(base);
    if (!nt) return out.str();
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress || !readable(base + dir.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY))) return out.str();
    const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    const auto functions = base + exports->AddressOfFunctions;
    const auto names = base + exports->AddressOfNames;
    const auto ordinals = base + exports->AddressOfNameOrdinals;
    std::unordered_map<DWORD, std::string> named;
    for (DWORD i = 0; i < exports->NumberOfNames && i < 100000; ++i) {
        if (!readable(names + i * 4, 4) || !readable(ordinals + i * 2, 2)) break;
        const auto name_rva = *reinterpret_cast<const DWORD*>(names + i * 4);
        const auto ordinal = *reinterpret_cast<const WORD*>(ordinals + i * 2);
        named[ordinal] = safe_cstring(base + name_rva);
    }
    for (DWORD i = 0; i < exports->NumberOfFunctions && i < 100000; ++i) {
        if (!readable(functions + i * 4, 4)) break;
        const auto rva = *reinterpret_cast<const DWORD*>(functions + i * 4);
        if (!rva) continue;
        const auto found = named.find(i);
        out << exports->Base + i << '\t' << (found == named.end() ? "-" : found->second) << '\t' << hex(rva) << '\t'
            << hex(base + rva) << '\n';
    }
    return out.str();
}

std::string memory_map_tsv(std::uintptr_t base) {
    std::ostringstream out;
    out << "address\trva\tsize\tstate\ttype\tprotect\tallocation_protect\n";
    const auto* nt = nt_headers(base);
    const std::uintptr_t end = base + (nt ? nt->OptionalHeader.SizeOfImage : 0x0B06D000u);
    for (auto address = base; address < end;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) || !info.RegionSize) break;
        const auto region = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
        out << hex(region) << '\t' << hex(region - base) << '\t' << hex(info.RegionSize) << '\t'
            << (info.State == MEM_COMMIT ? "commit" : info.State == MEM_RESERVE ? "reserve" : "free") << '\t'
            << (info.Type == MEM_IMAGE ? "image" : info.Type == MEM_MAPPED ? "mapped" : info.Type == MEM_PRIVATE ? "private" : "-")
            << '\t' << protect_name(info.Protect) << '\t' << protect_name(info.AllocationProtect) << '\n';
        const auto next = region + info.RegionSize;
        if (next <= address) break;
        address = next;
    }
    return out.str();
}

std::string runtime_text(const native_invoker::RuntimeInfo& info) {
    const auto rva = [&](std::uintptr_t value) { return value && info.image_base ? hex(value - info.image_base) : std::string("-"); };
    std::ostringstream out;
    out << "Native runtime (resolved by signature at startup)\n"
           "=================================================\n";
    out << "ready: " << (info.ready ? "yes" : "no") << '\n';
    out << "status: " << trace::to_utf8(native_invoker::status()) << '\n';
    out << "image base: " << hex(info.image_base) << '\n';
    out << ".text: " << hex(info.text_start) << " - " << hex(info.text_end) << "  (rva " << rva(info.text_start)
        << " - " << rva(info.text_end) << ")\n";
    out << "script UpdateAll: " << hex(info.update_all) << "  rva " << rva(info.update_all) << '\n';
    out << "  signature: 41 57 41 56 56 57 55 53 48 83 EC 28 48 8D B1 10 07 00 00\n";
    out << "  hook installed: " << (info.hook_installed ? "yes" : "no") << "  trampoline: " << hex(info.original_update_all) << '\n';
    out << "TLS holder offset: " << hex(info.tls_holder_offset) << "  (expected 0x1478)\n";
    out << "  signature: 48 8B 00 48 8B 90 ?? ?? ?? ?? 31 C0 48 85 D2 75 03 89 01 C3\n";
    out << "thread hash count: " << hex(info.thread_hash_count) << "  rva " << rva(info.thread_hash_count)
        << "  value " << info.thread_hash_count_value << '\n';
    out << "  signature: 44 8B 05 ?? ?? ?? ?? 45 85 C0 0F 84 ?? ?? ?? ?? 89 F0 41 FF C8 C1 E8 10 31 F0 69 C0 6B CA EB 85\n";
    out << "thread hash table: " << hex(info.thread_hash_table) << "  rva " << rva(info.thread_hash_table)
        << "  -> " << hex(info.thread_hash_table_value) << '\n';
    out << "  signature: 48 8B 15 ?? ?? ?? ?? 44 21 C0 49 89 C1 49 C1 E1 04 (within 0x80 of the count match)\n";
    out << "Native handlers: " << info.handler_count << '\n';
    out << "  resolved by scanning every RUNTIME_FUNCTION for `cmp dword [rcx+10h],0; js` and the\n"
           "  `mov r64, imm64` hash literal at the branch target.\n";
    out << "Native queue depth now: " << native_invoker::queue_depth() << '\n';
    out << "\nCalling convention for handlers: void handler(CallContext*)\n"
           "  CallContext { u64* args; void* ret; i32 argc; u32 reserved; u64 arg_slots[32]; u64 ret_slots[4]; }\n"
           "  args are 8-byte slots; 16-byte values (GUID/Vector3) take two slots; bool is 0/1.\n";
    return out.str();
}

std::string natives_tsv(std::uintptr_t base, const std::vector<std::pair<std::uint64_t, std::uintptr_t>>& handlers,
                        std::size_t& named, std::size_t& rva_mismatch) {
    std::ostringstream out;
    out << "hash\tname\tname_source\tnamespace\thandler_va\trva\tdatabase_rva\trva_match\tparameters\treturn_type\tconfidence"
           "\tsig_namespace\tsig_argc\tsig_arg_slots\tsig_return\tverified_signature\n";
    named = 0;
    rva_mismatch = 0;
    for (const auto& [hash, handler] : handlers) {
        const auto rva = base ? handler - base : 0;
        const auto found = g_names.find(hash);
        const NativeInfo* info = found == g_names.end() ? nullptr : &found->second;
        if (native_name(hash)) ++named;
        std::string match = "-";
        if (info && info->ida_rva) {
            match = info->ida_rva == rva ? "yes" : "NO";
            if (info->ida_rva != rva) ++rva_mismatch;
        }
        static constexpr const char* sources[]{"none", "database", "verified", "user"};
        const char* best = native_name(hash);
        const auto* sig = native_signature(hash);
        std::string slots;
        if (sig) for (const auto& a : sig->args) slots += (slots.empty() ? "" : ",") + a;
        const char* verified_sig = native_verified_signature(hash);
        out << hex(hash, 16) << '\t' << (best ? best : "?") << '\t' << sources[static_cast<int>(native_name_source(hash))] << '\t'
            << (info ? info->name_space : "?") << '\t'
            << hex(handler) << '\t' << hex(rva) << '\t' << (info && info->ida_rva ? hex(info->ida_rva) : "-") << '\t'
            << match << '\t' << (info ? info->parameters : "") << '\t' << (info ? info->return_type : "") << '\t'
            << (info ? info->confidence : "") << '\t' << (sig ? sig->name_space : "-") << '\t' << (sig ? sig->argc : -1)
            << '\t' << slots << '\t' << (sig ? sig->returns : "-") << '\t' << (verified_sig ? verified_sig : "") << '\n';
    }
    return out.str();
}

std::string natives_missing_tsv(const std::vector<std::pair<std::uint64_t, std::uintptr_t>>& handlers) {
    std::unordered_set<std::uint64_t> present;
    for (const auto& item : handlers) present.insert(item.first);
    std::ostringstream out;
    out << "hash\tname\tnamespace\tdatabase_rva\n";
    for (const auto& [hash, info] : g_names) {
        if (present.count(hash)) continue;
        out << hex(hash, 16) << '\t' << info.name << '\t' << info.name_space << '\t'
            << (info.ida_rva ? hex(info.ida_rva) : "-") << '\n';
    }
    return out.str();
}

std::string native_stats_tsv() {
    const auto base = native_invoker::cached_image_base();
    std::ostringstream out;
    out << "hash\tname\trva\tcalls\tavg_us\tmax_us\torigins\tlast_args\tlast_return\n";
    for (const auto& stat : trace::native_stats()) {
        const char* name = native_name(stat.hash);
        out << hex(stat.hash, 16) << '\t' << (name ? name : "?") << '\t'
            << hex(stat.handler && base ? stat.handler - base : 0) << '\t' << stat.calls << '\t'
            << (stat.calls ? stat.total_ns / stat.calls / 1000.0 : 0.0) << '\t' << stat.max_ns / 1000.0 << '\t'
            << stat.origins << '\t' << stat.last_args << '\t' << stat.last_return << '\n';
    }
    return out.str();
}

std::string modules_tsv() {
    std::ostringstream out;
    out << "base\tsize\tname\tpath\n";
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) return out.str();
    MODULEENTRY32W entry{sizeof(entry)};
    if (Module32FirstW(snapshot, &entry)) {
        do {
            out << hex(reinterpret_cast<std::uintptr_t>(entry.modBaseAddr)) << '\t' << hex(entry.modBaseSize) << '\t'
                << trace::to_utf8(entry.szModule) << '\t' << trace::to_utf8(entry.szExePath) << '\n';
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return out.str();
}

std::string threads_tsv() {
    std::ostringstream out;
    out << "thread_id\tbase_priority\tis_current\n";
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return out.str();
    THREADENTRY32 entry{sizeof(entry)};
    const auto pid = GetCurrentProcessId();
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != pid) continue;
            out << entry.th32ThreadID << '\t' << entry.tpBasePri << '\t'
                << (entry.th32ThreadID == GetCurrentThreadId() ? "yes" : "no") << '\n';
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return out.str();
}

std::string weapons_tsv() {
    std::ostringstream out;
    out << "key\tkey_decimal\tname\tcategory_id\tcategory\n";
    for (const auto& weapon : kWeapons) {
        const auto category = weapon.category >= 0 && weapon.category < static_cast<int>(std::size(kWeaponCategories))
            ? kWeaponCategories[weapon.category] : "?";
        out << hex(weapon.key, 8) << '\t' << weapon.key << '\t' << weapon.name << '\t' << weapon.category << '\t'
            << category << '\n';
    }
    return out.str();
}

std::string vehicles_tsv() {
    std::ostringstream out;
    out << "index\tdisplay_name\tinternal_name\tcategory_id\tcategory\n";
    for (std::size_t i = 1; i < vehicle_spawn::preset_count(); ++i) {
        const auto category = vehicle_spawn::preset_category(i);
        out << i << '\t' << vehicle_spawn::preset_name(i, i18n::Language::English) << '\t'
            << vehicle_spawn::preset_internal_name(i) << '\t' << category << '\t'
            << i18n::utf8(i18n::Language::English, vehicle_spawn::category_name(category)) << '\n';
    }
    return out.str();
}

std::string weather_tsv() {
    std::ostringstream out;
    out << "hash\tname\n";
    world_features::refresh();
    // The refresh runs on the next script tick; give it a moment on the first dump.
    auto state = world_features::state();
    for (int attempt = 0; attempt < 20 && (!state || state->weather_types.empty()); ++attempt) {
        Sleep(100);
        world_features::refresh();
        state = world_features::state();
    }
    if (state) {
        for (const auto hash : state->weather_types) {
            out << hex(hash, 8) << '\t' << i18n::utf8(i18n::Language::English, world_features::weather_name(hash)) << '\n';
        }
    }
    return out.str();
}

std::string locations_tsv() {
    std::ostringstream out;
    out << "name\tx\ty\tz\theading\n";
    std::vector<saved_locations::Location> locations;
    if (saved_locations::load(locations)) {
        for (const auto& l : locations) out << l.name << '\t' << l.x << '\t' << l.y << '\t' << l.z << '\t' << l.heading << '\n';
    }
    return out.str();
}

std::string features_tsv() {
    std::ostringstream out;
    const auto row = [&](const char* name, bool available, const char* state = "-") {
        out << name << '\t' << (available ? "yes" : "no") << '\t' << state << '\n';
    };
    using T = trainer_features::Toggle;
    out << "feature\tavailable\tstate\n";
    row("health", game_features::health_available());
    row("invincibility", game_features::invincibility_available(), game_features::invincibility_enabled() ? "on" : "off");
    row("stamina", game_features::stamina_available());
    row("stamina_modifiers", game_features::stamina_modifiers_available());
    row("wanted_level", game_features::wanted_level_available());
    row("cash_set", game_features::cash_available());
    row("cash_add", player_progress::cash_transactions_available());
    row("attributes", player_progress::attributes_available());
    row("criminal_record", player_progress::criminal_record_available());
    row("relationship", player_progress::relationship_available());
    row("waypoint_teleport", game_features::waypoint_teleport_available());
    row("saved_locations", game_features::location_controls_available());
    row("vehicle_controls", game_features::vehicle_controls_available());
    row("vehicle_repair", game_features::vehicle_repair_available());
    row("vehicle_spawn", vehicle_spawn::available());
    row("fuel_refill", trainer_features::fuel_available());
    row("armour_refill", trainer_features::armour_available());
    row("ammo_refill", game_features::ammo_refill_available());
    row("infinite_ammo", game_features::infinite_ammo_available(), game_features::infinite_ammo_enabled() ? "on" : "off");
    row("weapon_acquisition", game_features::weapon_acquisition_available());
    row("clock", world_features::clock_available());
    row("time_scale", world_features::time_scale_available());
    row("weather", world_features::weather_available());
    const std::pair<T, const char*> toggles[]{
        {T::NoRagdoll, "no_ragdoll"}, {T::Invisible, "invisible"}, {T::LongBreath, "long_breath"},
        {T::BulletproofTyres, "bulletproof_tyres"}, {T::VehicleInvincible, "vehicle_invincible"},
        {T::Noclip, "noclip"}, {T::Nitro, "nitro"},
    };
    for (const auto& [toggle, name] : toggles) {
        row(name, trainer_features::available(toggle), trainer_features::enabled(toggle) ? "on" : "off");
    }
    return out.str();
}

constexpr const char* kLuaApi = R"(Squirtles VIper Lua API reference (Lua 5.4, sandboxed: no io/os/package/require/debug/dofile)
==========================================================================================
Scripts live in %LOCALAPPDATA%\squirtlesviper\scripts\*.lua. Reload from the Scripts page.

squirtlesviper.log(message)
squirtlesviper.register_tab(title, function(ui) ... end)     -- draws every frame while the page is open
squirtlesviper.on_tick(interval_ms, callback)                 -- 16..60000 ms, runs while the menu is hidden too
squirtlesviper.on_event(name, callback(name))                 -- "menu.open", "menu.close"

ui.text(string)
ui.button(label) -> clicked
ui.checkbox(label, value) -> changed, value
ui.slider_int(label, value, min, max) -> changed, value
ui.separator()

squirtlesviper.native.name(hash) -> name or nil   (your names > trainer-verified > database)
squirtlesviper.native.signature(hash) -> { namespace, rva, argc, slots = {...}, returns, available } or nil
  slot types: i32 i64 x xh (x+xh = one 16-byte GUID/Vector3) b f s ?   returns: void b i32 u32 i64 f v128

squirtlesviper.native.invoke(hash, signature, args, callback) -> true, request_id | nil, error
  hash:      Lua integer, decimal string or "0x..." string (64-bit)
  signature: { args = { "ped", "bool", ... }, returns = "void" | type }
  types:     bool int8 uint8 int16 uint16 int32 uint32 int64 uint64 float double pointer string guid ped entity vector3
  guid/ped/entity = { low, high }; vector3 = { x, y, z }; up to 32 argument slots
  callback(ok, result_or_error)

squirtlesviper.memory.find_pattern(module, section, pattern, callback)  -- module "game" | "self" | "<file>.dll"
squirtlesviper.memory.read(address, type, callback)
squirtlesviper.memory.read(address, "bytes", length, callback)          -- 1..65536 bytes
squirtlesviper.memory.write(address, type, value, callback)
squirtlesviper.memory.write(address, "bytes", data, callback)
  callbacks receive (true, value) or (false, error). Writes need writable, non-executable pages.

Every Native call, memory access, script load/error and Lua UI interaction is journaled
under %LOCALAPPDATA%\squirtlesviper\trace\<session>\ (native.log, memory.log, lua.log, ui.log).
Use moddata\natives.tsv to find hashes and names, moddata\runtime.txt for resolved addresses.
)";

constexpr const char* kReadme = R"(Squirtles VIper mod data
=====================
Generated by the trainer from the running game. Regenerate from Developer > Dump mod data.

game_image.txt         PE header fields, data directories, rebase delta
sections.tsv           section table with VAs and flags
imports.tsv            every import with IAT slot and the resolved target
exports.tsv            exports of the game image (often empty)
memory_map.tsv         VirtualQuery map of the whole game image (state/type/protection)
runtime.txt            signatures and addresses the trainer resolved (UpdateAll, TLS, thread table)
natives.tsv            every Native handler found at runtime: hash, best name and its source (user / verified /
                       database), VA, RVA, database params, plus the signature (namespace, argument slots, return)
natives_missing.tsv    database Natives without a handler in this build
natives_called.tsv     Natives the trainer and Lua scripts have called this session, with timing and last args
modules.tsv            loaded modules
threads.tsv            threads of this process
weapons.tsv            weapon catalog (32-bit keys)
vehicles.tsv           vehicle spawn catalog (display/internal names, categories)
weather.tsv            weather types loaded by the game
locations.tsv          saved locations
features.tsv           feature availability and current toggle states
lua_api.txt            Lua scripting reference
summary.txt            counts and where everything came from
)";

void write_both(const std::wstring& name, const std::string& content) {
    trace::write_root_file(L"moddata\\" + name, content);
    trace::write_session_file(L"moddata\\" + name, content);
}

} // namespace

bool load_native_names() {
    std::lock_guard lock(g_names_mutex);
    if (g_names_loaded.load()) return true;
    const auto dll = module_directory();
    std::vector<std::filesystem::path> candidates;
    if (!dll.empty()) {
        candidates.push_back(dll / L"data" / L"natives.tsv");
        candidates.push_back(dll / L"analysis" / L"native-handlers-scarlett-1.0.2.1.tsv");
        candidates.push_back(dll / L"native-handlers-scarlett-1.0.2.1.tsv");
    }
    const auto root = trace::app_root();
    if (!root.empty()) candidates.push_back(std::filesystem::path(root) / L"data" / L"natives.tsv");
    for (const auto& path : candidates) {
        std::ifstream stream(path, std::ios::binary);
        if (!stream) continue;
        std::string line;
        std::getline(stream, line);
        const auto header = split_tabs(line);
        const auto column = [&](const char* name) -> int {
            for (std::size_t i = 0; i < header.size(); ++i) if (header[i] == name) return static_cast<int>(i);
            return -1;
        };
        const int c_hash = column("hash"), c_name = column("name"), c_ns = column("namespace"),
            c_conf = column("database_confidence"), c_params = column("parameters"), c_ret = column("return_type"),
            c_rva = column("image_rva"), c_db_rva = column("database_handler_rva");
        if (c_hash < 0) continue;
        const auto get = [](const std::vector<std::string>& row, int index) {
            return index >= 0 && index < static_cast<int>(row.size()) ? row[index] : std::string();
        };
        while (std::getline(stream, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            const auto row = split_tabs(line);
            const auto hash = parse_hex(get(row, c_hash));
            if (!hash) continue;
            NativeInfo info;
            info.name = get(row, c_name);
            info.name_space = get(row, c_ns);
            info.confidence = get(row, c_conf);
            info.parameters = get(row, c_params);
            info.return_type = get(row, c_ret);
            info.database_rva = get(row, c_db_rva);
            info.ida_rva = parse_hex(get(row, c_rva));
            g_names.emplace(hash, std::move(info));
        }
        g_names_path = path.wstring();
        break;
    }
    {
        std::vector<std::filesystem::path> directories;
        if (!dll.empty()) {
            directories.push_back(dll / L"data");
            directories.push_back(dll);
        }
        if (!root.empty()) directories.push_back(std::filesystem::path(root) / L"data");
        load_signatures(directories);
    }
    load_user_names();
    g_names_loaded.store(true);
    squirtlesviper_log::write("Native name database: " + std::to_string(g_names.size()) + " entries" +
        (g_names_path.empty() ? " (not found next to the DLL)." : " from " + trace::to_utf8(g_names_path)));
    return !g_names.empty();
}

const char* native_name(std::uint64_t hash) noexcept {
    {
        std::shared_lock lock(g_user_mutex);
        const auto user = g_user_names.find(hash);
        if (user != g_user_names.end()) return user->second;
    }
    if (const auto* item = verified(hash)) return item->name;
    if (!g_names_loaded.load(std::memory_order_acquire)) return nullptr;
    const auto found = g_names.find(hash);
    if (found == g_names.end() || found->second.name.empty() || found->second.name.rfind("_0x", 0) == 0) return nullptr;
    return found->second.name.c_str();
}

NameSource native_name_source(std::uint64_t hash) noexcept {
    {
        std::shared_lock lock(g_user_mutex);
        if (g_user_names.count(hash)) return NameSource::User;
    }
    if (verified(hash)) return NameSource::Verified;
    if (!g_names_loaded.load(std::memory_order_acquire)) return NameSource::None;
    const auto found = g_names.find(hash);
    return found == g_names.end() || found->second.name.empty() || found->second.name.rfind("_0x", 0) == 0
        ? NameSource::None : NameSource::Database;
}

const char* native_verified_signature(std::uint64_t hash) noexcept {
    const auto* item = verified(hash);
    return item ? item->signature : nullptr;
}

bool set_user_name(std::uint64_t hash, std::string name) {
    for (auto& c : name) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    std::string text = "# Your own Native names (hash<TAB>name). Edited from the Natives page.\n";
    {
        std::unique_lock lock(g_user_mutex);
        if (name.empty()) {
            g_user_names.erase(hash);
        } else {
            g_user_storage.push_back(std::move(name));
            g_user_names[hash] = g_user_storage.back().c_str();
        }
        std::vector<std::pair<std::uint64_t, const char*>> rows(g_user_names.begin(), g_user_names.end());
        std::sort(rows.begin(), rows.end());
        for (const auto& [h, n] : rows) text += hex(h, 16) + "\t" + n + "\n";
    }
    trace::event(trace::Channel::Action, "native.rename", {{"hash", hex(hash, 16)}, {"name", native_name(hash) ? native_name(hash) : ""}});
    return trace::write_root_file(L"data\\user_names.tsv", text);
}

const NativeSignature* native_signature(std::uint64_t hash) noexcept {
    if (!g_signatures_loaded.load(std::memory_order_acquire)) return nullptr;
    const auto found = g_signatures.find(hash);
    return found == g_signatures.end() ? nullptr : &found->second;
}

std::size_t native_signature_count() noexcept {
    return g_signatures_loaded.load(std::memory_order_acquire) ? g_signatures.size() : 0;
}

std::vector<std::pair<std::string, std::string>> latest_snapshot() {
    std::lock_guard lock(g_snapshot_mutex);
    return g_latest_snapshot;
}

std::size_t native_name_count() noexcept {
    return g_names_loaded.load(std::memory_order_acquire) ? g_names.size() : 0;
}

std::wstring native_database_path() {
    std::lock_guard lock(g_names_mutex);
    return g_names_path;
}

std::wstring latest_directory() {
    const auto root = trace::app_root();
    return root.empty() ? std::wstring{} : root + L"\\moddata";
}

std::wstring dump_all(std::string* summary_out) {
    std::lock_guard lock(g_dump_mutex);
    load_native_names();
    const auto started = trace::session_ms();
    const auto base = native_invoker::cached_image_base() ? native_invoker::cached_image_base()
                                                          : native_invoker::game_image_base();
    const auto info = native_invoker::runtime_info();
    const auto handlers = native_invoker::handlers_snapshot();
    std::size_t named{}, mismatch{};

    write_both(L"README.txt", kReadme);
    if (base) {
        write_both(L"game_image.txt", game_image_text(base));
        write_both(L"sections.tsv", sections_tsv(base));
        write_both(L"imports.tsv", imports_tsv(base));
        write_both(L"exports.tsv", exports_tsv(base));
        write_both(L"memory_map.tsv", memory_map_tsv(base));
    } else {
        write_both(L"game_image.txt", "Game image not found (unsupported build or not mapped yet).\n");
    }
    write_both(L"runtime.txt", runtime_text(info));
    write_both(L"natives.tsv", natives_tsv(base, handlers, named, mismatch));
    write_both(L"natives_missing.tsv", natives_missing_tsv(handlers));
    write_both(L"natives_called.tsv", native_stats_tsv());
    write_both(L"modules.tsv", modules_tsv());
    write_both(L"threads.tsv", threads_tsv());
    write_both(L"weapons.tsv", weapons_tsv());
    write_both(L"vehicles.tsv", vehicles_tsv());
    write_both(L"weather.tsv", weather_tsv());
    write_both(L"locations.tsv", locations_tsv());
    write_both(L"features.tsv", features_tsv());
    write_both(L"lua_api.txt", kLuaApi);

    std::ostringstream summary;
    summary << "Mod data dump\n";
    summary << "session: " << trace::session_name() << '\n';
    summary << "game image base: " << hex(base) << '\n';
    summary << "runtime ready: " << (info.ready ? "yes" : "no") << '\n';
    summary << "native handlers: " << handlers.size() << '\n';
    summary << "  with names from database: " << named << '\n';
    summary << "  RVA differs from database: " << mismatch << '\n';
    summary << "native signatures: " << g_signatures.size() << " (namespace, argument slots, return type)\n";
    std::size_t user_count{};
    {
        std::shared_lock lock(g_user_mutex);
        user_count = g_user_names.size();
    }
    summary << "names: " << std::size(kVerified) << " verified by the trainer, " << user_count << " your own\n";
    summary << "native database: " << g_names.size() << " entries from "
            << (g_names_path.empty() ? std::string("(not found)") : trace::to_utf8(g_names_path)) << '\n';
    summary << "natives called this session: " << trace::native_stats().size() << '\n';
    summary << "weapons: " << std::size(kWeapons) << "  vehicles: " << (vehicle_spawn::preset_count() - 1) << '\n';
    summary << "took: " << trace::session_ms() - started << " ms\n";
    write_both(L"summary.txt", summary.str());

    trace::event(trace::Channel::Lifecycle, "moddata.dump", {
        {"handlers", static_cast<unsigned long long>(handlers.size())},
        {"named", static_cast<unsigned long long>(named)},
        {"rva_mismatch", static_cast<unsigned long long>(mismatch)},
        {"base", hex(base)},
        {"ms", static_cast<unsigned long long>(trace::session_ms() - started)},
    });
    if (summary_out) *summary_out = summary.str();
    return latest_directory();
}

void request_state_snapshot(std::string cause, std::vector<trace::Field> ui_fields) {
    if (!native_invoker::ready()) {
        ui_fields.emplace_back("cause", cause);
        ui_fields.emplace_back("runtime", "not ready");
        trace::event(trace::Channel::State, "state.ui_only", ui_fields);
        return;
    }
    if (g_snapshot_pending.exchange(true)) return; // one in flight at a time
    const bool queued = native_invoker::queue([cause = std::move(cause), ui_fields = std::move(ui_fields)]() mutable {
      try {
        using native_invoker::invoke;
        struct alignas(16) Vec { float x{}, y{}, z{}, w{}; };
        std::vector<trace::Field> fields = std::move(ui_fields);
        fields.emplace_back("cause", cause);
        const auto ped = invoke<native_invoker::Ped>(kGetPlayerPed, std::int32_t{0});
        fields.emplace_back("ped", hex(ped.High, 16) + ":" + hex(ped.Low, 16));
        const bool exists = ped.IsValid() && invoke<bool>(kDoesEntityExist, ped);
        fields.emplace_back("ped_exists", exists);
        if (exists) {
            const auto health = invoke<std::int32_t>(kGetEntityHealth, ped);
            const auto max_health = invoke<std::int32_t>(kGetPedMaxHealth, ped);
            const auto coords = invoke<Vec>(kGetEntityCoords, ped, true);
            const auto heading = invoke<float>(kGetEntityHeading, ped);
            const auto vehicle = invoke<native_invoker::Entity>(kGetVehiclePedIsIn, ped, false);
            fields.emplace_back("health", static_cast<int>(health));
            fields.emplace_back("max_health", static_cast<int>(max_health));
            char position[96]{};
            std::snprintf(position, sizeof(position), "%.3f, %.3f, %.3f", coords.x, coords.y, coords.z);
            fields.emplace_back("position", std::string(position));
            fields.emplace_back("heading", heading);
            fields.emplace_back("in_vehicle", vehicle.IsValid());
            if (vehicle.IsValid()) {
                const auto rotation = invoke<Vec>(kGetEntityRotation, vehicle, std::int32_t{2});
                const auto vehicle_coords = invoke<Vec>(kGetEntityCoords, vehicle, true);
                fields.emplace_back("vehicle", hex(vehicle.High, 16) + ":" + hex(vehicle.Low, 16));
                std::snprintf(position, sizeof(position), "%.3f, %.3f, %.3f", vehicle_coords.x, vehicle_coords.y,
                    vehicle_coords.z);
                fields.emplace_back("vehicle_position", std::string(position));
                std::snprintf(position, sizeof(position), "%.2f, %.2f, %.2f", rotation.x, rotation.y, rotation.z);
                fields.emplace_back("vehicle_rotation", std::string(position));
            }
        }
        trace::event(trace::Channel::State, "state.snapshot", fields);
        {
            std::lock_guard lock(g_snapshot_mutex);
            g_latest_snapshot.clear();
            for (const auto& field : fields) g_latest_snapshot.emplace_back(std::string(field.key), field.value);
        }
        std::ostringstream text;
        text << "State snapshot (session +" << trace::session_ms() << " ms)\n";
        for (const auto& field : fields) text << field.key << ": " << field.value << '\n';
        trace::write_session_file(L"state\\latest.txt", text.str());
      } catch (...) {
      }
        g_snapshot_pending.store(false);
    });
    if (!queued) g_snapshot_pending.store(false);
}

} // namespace moddata
