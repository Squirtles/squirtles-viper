#include "player_progress.hpp"
#include "game_features.hpp"
#include "native_invoker.hpp"
#include "process_memory.hpp"
#include "logger.hpp"
#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <string>

namespace player_progress {
namespace {
using namespace native_invoker;
using i18n::Text;
constexpr std::uint32_t characters[]{0x2FE5AF54, 0x257E5BAC};
constexpr std::uint32_t scopes[]{0xB3634B85, 0x25350E5C};
constexpr std::uint32_t attribute_items[]{0x9DCAFF51, 0xBCE54899, 0x5370CE85, 0x3FCF821A};
constexpr std::uint64_t rank_set = 0xC9441974E6FA0BD7, stat_set = 0x6A19A1115B220A20;
constexpr std::uint64_t relation_set = 0xE511D254B392363D, relation_grade = 0x3F29BC097139E9E0;
constexpr std::uint64_t relation_get = 0x90E741FD01D39097;
constexpr std::uint64_t criminal_score = 0x4FA3A918D3A62600, criminal_level = 0x6FD083FFCF8D1155;
constexpr std::uint64_t criminal_state = 0x8E7E5529D775CC9F, criminal_reset = 0xB99BA0E3611EFFBB;
constexpr std::uint64_t criminal_transition = 0x708516B9C4A33070;
constexpr std::uint64_t get_player = 0x2DFE46C8D8A0DAA1;
std::atomic<bool> cash_active{};
struct Cash {
    Ped ped{};
    void* inventory{};
    std::int64_t remaining{}, expected{};
    ULONGLONG submitted{};
    std::uint32_t transaction{};
} cash;
int pending_relation{-1};
ULONGLONG relation_due{};
std::uintptr_t relation_owner{};
struct Record {
    bool active{};
    int target{}, steps{};
    bool fallback{};
    ULONGLONG started{}, due{};
} records[2];
struct alignas(16) NativeVector { float x{}, y{}, z{}, padding{}; };

template<class T> bool read(std::uintptr_t at, T& value) noexcept {
    return at && !process_memory::read(at, {reinterpret_cast<char*>(&value), sizeof(value)});
}
bool executable(std::uintptr_t rva) noexcept {
    const auto base = game_image_base();
    MEMORY_BASIC_INFORMATION info{};
    return base && VirtualQuery(reinterpret_cast<void*>(base + rva), &info, sizeof(info)) &&
        info.State == MEM_COMMIT && info.AllocationBase == reinterpret_cast<void*>(base) &&
        !(info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
        (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}
bool handlers(std::initializer_list<std::uint64_t> values) noexcept {
    return ready() && std::all_of(values.begin(), values.end(), [](auto value) { return find_handler(value) != nullptr; });
}
std::uintptr_t relationship() {
    std::uintptr_t result{};
    read(game_image_base() + 0x0A94B7A8, result); // Used by the three relationship workers.
    return result;
}
// Restore temporary bounds even if a worker fails. The requested relationship value persists.
bool submit_relationship(int points, std::uintptr_t object) noexcept {
    int high{}, low{};
    std::uint8_t blocked{};
    if (!read(object + 0x188, high) || !read(object + 0x18C, low) || !read(object + 0x191, blocked)) return false;
    __try {
        __try {
            *reinterpret_cast<int*>(object + 0x188) = std::max(high, points);
            *reinterpret_cast<int*>(object + 0x18C) = std::min(low, points);
            *reinterpret_cast<std::uint8_t*>(object + 0x191) = 0;
            invoke<void>(relation_set, points, std::uint32_t{0});
        } __finally {
            *reinterpret_cast<int*>(object + 0x188) = high;
            *reinterpret_cast<int*>(object + 0x18C) = low;
            *reinterpret_cast<std::uint8_t*>(object + 0x191) = blocked;
        }
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool submit_grade(int grade, std::uintptr_t object) noexcept {
    std::uint8_t blocked{};
    if (!read(object + 0x191, blocked)) return false;
    __try {
        __try {
            *reinterpret_cast<std::uint8_t*>(object + 0x191) = 0;
            invoke<void>(relation_grade, grade);
        } __finally {
            *reinterpret_cast<std::uint8_t*>(object + 0x191) = blocked;
        }
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void* inventory() noexcept {
    __try { return reinterpret_cast<void* (*)()>(game_image_base() + 0x02EDE700)(); }
    __except(EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
bool cash_balance(void* owner, std::int64_t& result) noexcept {
    __try {
        result = reinterpret_cast<std::int64_t (*)(void*, std::uint32_t, std::uint32_t)>(
            game_image_base() + 0x00B1EF00)(owner, 0x7C407083, 0x96F2DE61);
        return result >= 0;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
struct CashReward { std::uint32_t hash; float amount; std::uint32_t flags; };
struct RewardRequest {
    std::uintptr_t vtable; // Inventory grant request; constructor at the caller 0x0333C930.
    std::uint64_t context;
    std::uint32_t type;
    std::uint32_t flags;
    std::uint32_t reason;
    std::uint32_t reserved;
    std::uint32_t capacity, count;
    CashReward* rewards;
    std::uint32_t extra_capacity, extra_count;
    void* extra;
};
static_assert(sizeof(CashReward) == 12);
static_assert(sizeof(RewardRequest) == 0x40 && offsetof(RewardRequest, rewards) == 0x28);
bool grant_cash(void* owner, std::int64_t amount, std::uint32_t& transaction) noexcept {
    CashReward reward{0x64C35A35, static_cast<float>(amount), 0};
    RewardRequest request{game_image_base() + 0x0670ED20, 0, 0xBC9403C8, 0, 0xE9458527,
        0, 1, 1, &reward, 0, 0, nullptr};
    __try {
        // The worker deep-copies both arrays before enqueueing its owned transaction object.
        reinterpret_cast<void (*)(void*, std::uint32_t*, const RewardRequest*, std::uint8_t)>(
            game_image_base() + 0x01BDFAB0)(owner, &transaction, &request, 2);
        std::uint32_t invalid{};
        return read(game_image_base() + 0x0AB3CD80, invalid) && transaction != invalid;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void finish_cash(Text result) {
    cash_active.store(false);
    cash = {};
    game_features::report_status(result);
}
bool submit_cash_batch() {
    std::int64_t before{};
    if (!cash_balance(cash.inventory, before)) return false;
    const auto amount = std::min<std::int64_t>(cash.remaining, 100000);
    if (before > INT64_MAX - amount) return false;
    cash.expected = before + amount;
    if (!grant_cash(cash.inventory, amount, cash.transaction)) return false;
    cash.remaining -= amount;
    cash.submitted = GetTickCount64();
    squirtlesviper_log::write("Cash reward transaction " + std::to_string(cash.transaction) +
        " submitted; awaiting balance " + std::to_string(cash.expected));
    return true;
}
} // namespace

bool attributes_available() noexcept { return handlers({rank_set, stat_set}); }
bool set_attributes(int character, const int* ranks) {
    if (!attributes_available() || character < 0 || character > 1 || !ranks) return false;
    std::array<int, 4> values{};
    for (int i = 0; i < 4; ++i) values[i] = std::clamp(ranks[i], 0, 100);
    return game_features::queue_action(Text::ActionQueued, [character, values] {
        for (int attribute = 0; attribute < 4; ++attribute) {
            invoke<void>(rank_set, characters[character], attribute, values[attribute]);
            invoke<void>(rank_set, characters[character], attribute + 30, values[attribute]);
            struct StatId { std::uint32_t kind, item, scope; std::int32_t index; };
            for (auto kind : {0xE118B47Eu, 0x87F41B44u}) {
                StatId id{kind, attribute_items[attribute], scopes[character], -1};
                if (!invoke<bool>(stat_set, &id, values[attribute])) return Text::ProgressFailed;
            }
        }
        return Text::AttributesSent;
    });
}
bool relationship_available() noexcept { return handlers({relation_set, relation_grade, relation_get}); }
bool set_relationship(int points) {
    if (!relationship_available()) return false;
    points = std::clamp(points, 0, 100);
    return game_features::queue_action(Text::ActionQueued, [points] {
        const auto object = relationship();
        if (!object || !submit_relationship(points, object)) return Text::ProgressFailed;
        pending_relation = points;
        relation_due = GetTickCount64() + 250;
        relation_owner = object;
        return Text::ProgressPending;
    });
}
bool criminal_record_available() noexcept {
    return handlers({criminal_score, criminal_level, criminal_state, criminal_reset, criminal_transition});
}
bool set_criminal_record(int character, int level) {
    if (!criminal_record_available() || character < 0 || character > 1 || level < 0 || level > 3) return false;
    return game_features::queue_action(Text::ActionQueued, [character, level] {
        if (records[character].active) return Text::ProgressPending;
        const auto now = GetTickCount64();
        records[character] = {true, level, 0, false, now, now};
        return Text::ProgressPending;
    });
}
bool cash_transactions_available() noexcept {
    return handlers({get_player}) && executable(0x02EDE700) && executable(0x00B1EF00) && executable(0x01BDFAB0);
}
bool add_cash(std::int64_t amount) {
    if (!cash_transactions_available() || amount <= 0 || amount > 10000000 || cash_active.load()) return false;
    return game_features::queue_action(Text::ActionQueued, [amount] {
        if (cash_active.load()) return Text::PlayerActionAlreadyQueued;
        const auto ped = invoke<Ped>(get_player, 0);
        auto* owner = inventory();
        if (!ped.IsValid() || !owner) return Text::LocalPlayerNotReady;
        cash = {ped, owner, amount};
        if (!submit_cash_batch()) { cash = {}; return Text::CashTransactionFailed; }
        cash_active.store(true);
        return Text::CashTransactionPending;
    });
}
bool cash_busy() noexcept { return cash_active.load(); }
void tick() {
    if (pending_relation >= 0 && GetTickCount64() >= relation_due) {
        const auto points = pending_relation;
        pending_relation = -1;
        const int grade = points < 21 ? 0 : points < 61 ? 1 : points < 86 ? 2 : 3;
        if (relationship() != relation_owner || !submit_grade(grade, relation_owner)) {
            game_features::report_status(Text::ProgressFailed);
        } else {
            const auto actual = invoke<float>(relation_get);
            game_features::report_status(std::isfinite(actual) && std::abs(actual - points) < 0.5f ?
                Text::RelationshipApplied : Text::ProgressFailed);
        }
    }
    for (int character = 0; character < 2; ++character) {
        auto& record = records[character];
        if (!record.active) continue;
        const auto now = GetTickCount64();
        if (now < record.due) continue;
        const int actual = invoke<int>(criminal_level, characters[character]);
        // The menu maps game values 2,4,5,7 to its four record levels.
        const int mapped = actual == 2 ? 0 : actual == 4 ? 1 : actual == 5 ? 2 : actual == 7 ? 3 : -1;
        if (mapped == record.target) {
            record.active = false;
            game_features::report_status(Text::CriminalRecordApplied);
        } else if (mapped < 0 || record.fallback || now - record.started > 20000) {
            record.active = false;
            squirtlesviper_log::write("Criminal record change unconfirmed: character=" + std::to_string(character) +
                ", requested=" + std::to_string(record.target) + ", game enum=" + std::to_string(actual));
            game_features::report_status(Text::ProgressFailed);
        } else if (record.steps >= 6) {
            constexpr float scores[]{-85.0f, -56.0f, -26.0f, 0.0f};
            invoke<void>(criminal_score, characters[character], scores[record.target]);
            record.fallback = true;
            record.due = now + 1500;
        } else {
            // Same incremental event path as PS5, with time-based waits instead of frame counts.
            if (invoke<int>(criminal_state, characters[character]) == 3)
                invoke<void>(criminal_reset, characters[character], 0);
            const std::uint32_t action = mapped < record.target ? 0xA03E7082u :
                (actual == 4 ? 0x6D9937B9u : 0x5BF31C91u);
            invoke<void>(criminal_transition, characters[character], action, NativeVector{});
            ++record.steps;
            record.due = now + 1500;
        }
    }
    if (!cash_active.load()) return;
    if (!(invoke<Ped>(get_player, 0) == cash.ped) || inventory() != cash.inventory) {
        finish_cash(Text::CashTransactionInterrupted); return;
    }
    std::int64_t balance{};
    if (!cash_balance(cash.inventory, balance)) { finish_cash(Text::CashTransactionInterrupted); return; }
    if (balance == cash.expected) {
        if (cash.remaining == 0) finish_cash(Text::CashTransactionComplete);
        else if (!submit_cash_batch()) finish_cash(Text::CashTransactionFailed);
    } else if (GetTickCount64() - cash.submitted > 10000) finish_cash(Text::CashTransactionUnconfirmed);
}
void shutdown() {
    pending_relation = -1;
    for (auto& record : records) record.active = false;
    if (cash_active.load()) finish_cash(Text::CashTransactionInterrupted);
}
} // namespace player_progress
