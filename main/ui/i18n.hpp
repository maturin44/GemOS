#pragma once

#include <cstdint>
#include <string>

namespace gamebub::i18n {

enum class Lang : uint8_t {
    English    = 0,
    German     = 1,
    Spanish    = 2,
    French     = 3,
    Italian    = 4,
    Portuguese = 5,
    Chinese    = 6,
    Japanese   = 7,
    Korean     = 8,
    Hindi      = 9,
    Count      = 10
};

void        set_language(Lang lang);
Lang        language();

// Translation of `en` in the active language (UTF-8, with pre-shaped Devanagari PUA glyphs),
// or `en` itself when English or untranslated. Returned pointer is static flash data (valid forever).
const char* tr(const char* en);
inline std::string tr(const std::string& en) { return tr(en.c_str()); }

// Translate a printf-style English format string, then format it (translations preserve conversion
// specifiers in the same order; enforced by tools/i18n/gen_i18n.py).
std::string trf(const char* en_fmt, ...) __attribute__((format(printf, 1, 2)));

// Lookup for an explicit language.
const char* tr_in(Lang lang, const char* en);

// Native language name in its own script (UTF-8; Hindi pre-shaped PUA), e.g. "Deutsch", "简体中文", "हिन्दी".
const char* language_native_name(Lang lang);

// Short 2-letter ISO code ("EN", "DE", "ES", "FR", "IT", "PT", "ZH", "JA", "KO", "HI").
const char* language_code(Lang lang);

// UTF-8 Latin-1 aware uppercasing (ASCII + accented Latin-1 + ß -> SS; leaves CJK/Hangul/Indic untouched).
std::string upper_utf8(const std::string& s);
void        upper_utf8_inplace(std::string& s);

} // namespace gamebub::i18n

#define TR(s)             (::gamebub::i18n::tr(s))
#define TRF(fmt, ...)     (::gamebub::i18n::trf(fmt, __VA_ARGS__))
// Marks a literal for extraction without translating here (static tables translated at display time).
#define TRN(s)            (s)
// Same as TR / TRN, plus maximum width in 8 px columns (pixel budget = max_chars * 8).
// tools/i18n/gen_i18n.py enforces exact rendered pixel width <= max_chars * 8 across all languages.
#define TRW(s, max_chars)  (::gamebub::i18n::tr(s))
#define TRNW(s, max_chars) (s)
