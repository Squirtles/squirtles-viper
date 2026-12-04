#pragma once

#include "i18n.hpp"

#include <string_view>

namespace lua_scripts {

bool initialize();
void shutdown();
void draw_manager_tab(i18n::Language language);
void draw_registered_tabs();
void emit_event(std::string_view name);

} // namespace lua_scripts
