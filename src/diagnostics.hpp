#pragma once

#include <string>

namespace diagnostics {

// Builds a plain-text report of the trainer's runtime state: build info, game image,
// loaded modules, feature availability, saved locations, installed Lua scripts and the log.
[[nodiscard]] std::string build_report();

// Writes build_report() to %LOCALAPPDATA%\squirtlesviper\exports and returns the file path,
// or an empty string on failure. When report_out is non-null it receives the report text.
[[nodiscard]] std::wstring export_report(std::string* report_out = nullptr);

} // namespace diagnostics
