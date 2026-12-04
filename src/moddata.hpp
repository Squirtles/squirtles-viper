#pragma once

// Mod-making data dump. Writes everything a mod author needs to build on top of
// the trainer into plain text files:
//   %LOCALAPPDATA%\squirtlesviper\moddata\            (latest, overwritten)
//   %LOCALAPPDATA%\squirtlesviper\trace\<session>\moddata\  (per session copy)
//
// Contents: game image PE header, sections, data directories, imports, exports,
// memory map, resolved runtime signatures, the full Native handler table joined
// with the bundled Native name database, Natives missing from this build, call
// statistics, loaded modules, threads, weapon/vehicle/weather catalogs, saved
// locations, feature availability and the Lua API reference.

#include "trace.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace moddata {

// Loads the bundled Native name database (analysis/native-handlers-scarlett-1.0.2.1.tsv
// or data/natives.tsv next to the DLL, or %LOCALAPPDATA%\squirtlesviper\data\natives.tsv).
bool load_native_names();
// Name priority: your own renames > names verified by the trainer > bundled database.
[[nodiscard]] const char* native_name(std::uint64_t hash) noexcept;

enum class NameSource { None, Database, Verified, User };
[[nodiscard]] NameSource native_name_source(std::uint64_t hash) noexcept;
// Human signature for natives the trainer calls itself ("float (Ped)"), else nullptr.
[[nodiscard]] const char* native_verified_signature(std::uint64_t hash) noexcept;
// Saves a name to %LOCALAPPDATA%\squirtlesviper\data\user_names.tsv (empty name removes it).
bool set_user_name(std::uint64_t hash, std::string name);

// Static signature from data/native_signatures.tsv (generated from the 1.0.2.1 handler analysis).
// Slot types: i32 i64 x xh (an x/xh pair is one 16-byte GUID or Vector3) b f s ?.
struct NativeSignature {
    std::string name_space;
    std::uint32_t rva{};
    int argc{};
    std::vector<std::string> args;
    std::string returns;
};
[[nodiscard]] const NativeSignature* native_signature(std::uint64_t hash) noexcept;
[[nodiscard]] std::size_t native_signature_count() noexcept;

// Latest state snapshot (key, value) pairs, for the live state card.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> latest_snapshot();
[[nodiscard]] std::size_t native_name_count() noexcept;
[[nodiscard]] std::wstring native_database_path();

// Writes the full dump. Returns the latest-dump directory, empty on failure.
std::wstring dump_all(std::string* summary = nullptr);
[[nodiscard]] std::wstring latest_directory();

// Queues a read-only snapshot on the game script thread (player, vehicle, position,
// health) and writes it, with the supplied UI-side fields, to state/latest.txt and
// the State channel. Safe to call from any thread; skipped when the runtime is not ready.
void request_state_snapshot(std::string cause, std::vector<trace::Field> ui_fields = {});

} // namespace moddata
