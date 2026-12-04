#pragma once
#include <cstdint>

namespace player_progress {
bool attributes_available() noexcept;
bool set_attributes(int character, const int* ranks); // character: 0 Lucia, 1 Jason; four ranks.
bool relationship_available() noexcept;
bool set_relationship(int points);
bool criminal_record_available() noexcept;
bool set_criminal_record(int character, int level);
bool cash_transactions_available() noexcept;
bool add_cash(std::int64_t amount);
bool cash_busy() noexcept;
void tick();
void shutdown();
}
