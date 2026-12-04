#pragma once

namespace i18n {

enum class Preference { System, English, SimplifiedChinese };
enum class Language { English, SimplifiedChinese };

enum class Text {
#define MESSAGE(key, en, zh) key,
#include "translations.inc"
#undef MESSAGE
};

[[nodiscard]] const char* utf8(Language language, Text key) noexcept;
[[nodiscard]] const wchar_t* wide(Language language, Text key) noexcept;

[[nodiscard]] Preference load_preference() noexcept;
[[nodiscard]] bool save_preference(Preference preference) noexcept;
[[nodiscard]] Language resolve(Preference preference) noexcept;

} // namespace i18n
