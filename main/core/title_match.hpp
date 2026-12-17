#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace gamebub::core::title_match {

inline bool contains_ci_raw(const char* hay, size_t hlen, const char* needle) {
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || hlen < nlen) return false;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        bool ok = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (std::tolower(static_cast<unsigned char>(hay[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

inline bool contains_ci(const std::string& hay, const char* needle) {
    return contains_ci_raw(hay.data(), hay.size(), needle);
}

inline bool equals_ci_raw(const char* a, const char* b, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

struct TokSlice {
    const char* ptr;
    uint8_t     len;
};

inline constexpr size_t MAX_TOKENS = 24;

struct StackTokens {
    char     buf[200];
    char     compact[200];
    TokSlice toks[MAX_TOKENS];
    size_t   count{0};
    size_t   compact_len{0};
};

// Map lowercase Roman numeral tokens ("ii".."x") to digits so e.g. "II" matches "2".
inline const char* map_roman_literal(const char* p, size_t len, uint8_t& out_len) {
    if (len == 1 && p[0] == 'v') { out_len = 1; return "5"; }
    if (len == 1 && p[0] == 'x') { out_len = 2; return "10"; }
    if (len == 2) {
        if (std::memcmp(p, "ii", 2) == 0) { out_len = 1; return "2"; }
        if (std::memcmp(p, "iv", 2) == 0) { out_len = 1; return "4"; }
        if (std::memcmp(p, "vi", 2) == 0) { out_len = 1; return "6"; }
        if (std::memcmp(p, "ix", 2) == 0) { out_len = 1; return "9"; }
    } else if (len == 3) {
        if (std::memcmp(p, "iii", 3) == 0) { out_len = 1; return "3"; }
        if (std::memcmp(p, "vii", 3) == 0) { out_len = 1; return "7"; }
    } else if (len == 4 && std::memcmp(p, "viii", 4) == 0) {
        out_len = 1;
        return "8";
    }
    return nullptr;
}

// Fold 2-byte UTF-8 Latin-1 Supplement (0xC3 0x80..0xBF) to lowercase ASCII (e.g. "Pokémon" -> "pokemon").
inline char fold_utf8_latin1(unsigned char b1) {
    if ((b1 >= 0x80 && b1 <= 0x85) || (b1 >= 0xA0 && b1 <= 0xA5)) return 'a';
    if (b1 == 0x87 || b1 == 0xA7) return 'c';
    if ((b1 >= 0x88 && b1 <= 0x8B) || (b1 >= 0xA8 && b1 <= 0xAB)) return 'e';
    if ((b1 >= 0x8C && b1 <= 0x8F) || (b1 >= 0xAC && b1 <= 0xAF)) return 'i';
    if (b1 == 0x91 || b1 == 0xB1) return 'n';
    if ((b1 >= 0x92 && b1 <= 0x96) || b1 == 0x98 ||
        (b1 >= 0xB2 && b1 <= 0xB6) || b1 == 0xB8) return 'o';
    if ((b1 >= 0x99 && b1 <= 0x9C) || (b1 >= 0xB9 && b1 <= 0xBC)) return 'u';
    if (b1 == 0x9D || b1 == 0xBD || b1 == 0xBF) return 'y';
    return 0;
}

// Detect dotted version tokens ("2.1.1", "v4.0.2", "1.2b", "0.95") while preserving "dr.mario" / "mr.driller".
inline bool is_dotted_version(const char* p, size_t len) {
    size_t i = 0;
    if (i < len && p[i] == 'v') ++i;
    size_t d0 = i;
    while (i < len && std::isdigit(static_cast<unsigned char>(p[i]))) ++i;
    if (i == d0 || i >= len || p[i] != '.') return false;
    int dots = 0;
    while (i < len && p[i] == '.') {
        ++i;
        size_t dn = i;
        while (i < len && std::isdigit(static_cast<unsigned char>(p[i]))) ++i;
        if (i == dn) return false;
        ++dots;
    }
    if (dots == 0) return false;
    size_t tail = 0;
    while (i < len && std::isalpha(static_cast<unsigned char>(p[i]))) { ++i; ++tail; }
    return (i == len && tail <= 2);
}

// Detect prefixed version tokens ("v1", "v2", "v12b", "rev1", "rc2") without catching sequel numbers ("2", "x2").
inline bool is_prefixed_version(const char* p, size_t len) {
    size_t i = 0;
    if (len >= 2 && p[0] == 'v' && std::isdigit(static_cast<unsigned char>(p[1]))) {
        i = 1;
    } else if (len >= 4 && std::memcmp(p, "rev", 3) == 0 && std::isdigit(static_cast<unsigned char>(p[3]))) {
        i = 3;
    } else if (len >= 3 && std::memcmp(p, "rc", 2) == 0 && std::isdigit(static_cast<unsigned char>(p[2]))) {
        i = 2;
    } else {
        return false;
    }
    while (i < len && std::isdigit(static_cast<unsigned char>(p[i]))) ++i;
    size_t tail = 0;
    while (i < len && std::isalpha(static_cast<unsigned char>(p[i]))) { ++i; ++tail; }
    return (i == len && tail <= 1);
}

inline bool is_version_keyword(const TokSlice& t) {
    return (t.len == 3 && (std::memcmp(t.ptr, "ver", 3) == 0 || std::memcmp(t.ptr, "rev", 3) == 0)) ||
           (t.len == 5 && std::memcmp(t.ptr, "build", 5) == 0) ||
           (t.len == 7 && std::memcmp(t.ptr, "version", 7) == 0) ||
           (t.len == 8 && std::memcmp(t.ptr, "revision", 8) == 0);
}

inline bool is_filename_noise_word(const char* p, size_t len) {
    return (len == 8 && std::memcmp(p, "modretro", 8) == 0) ||
           (len == 7 && std::memcmp(p, "romhack", 7) == 0) ||
           (len == 8 && std::memcmp(p, "homebrew", 8) == 0);
}

// Zero-allocation single-pass tokenizer: strips (...) / [...], folds UTF-8 Latin accents,
// strips dotted/prefixed ROM version suffixes (e.g. "2.1.1", "v4.0.2", "rev 2") while preserving
// sequel numbers ("X2", "2", "3"), drops English articles & ModRetro/homebrew noise words,
// normalizes Roman numerals, and builds compact joined form.
inline void tokenize_title_stack(const char* src, size_t len, StackTokens& out) {
    out.count = 0;
    out.compact_len = 0;

    char clean[220];
    size_t clean_len = 0;
    int depth_p = 0;
    int depth_b = 0;

    for (size_t i = 0; i < len && clean_len + 1 < sizeof(clean); ++i) {
        unsigned char uc = static_cast<unsigned char>(src[i]);
        if (uc == '(') { ++depth_p; clean[clean_len++] = ' '; continue; }
        if (uc == ')') { if (depth_p > 0) --depth_p; continue; }
        if (uc == '[') { ++depth_b; clean[clean_len++] = ' '; continue; }
        if (uc == ']') { if (depth_b > 0) --depth_b; continue; }
        if (depth_p > 0 || depth_b > 0) continue;

        if (std::isalnum(uc)) {
            clean[clean_len++] = static_cast<char>(std::tolower(uc));
        } else if (uc == '.') {
            clean[clean_len++] = '.';
        } else if (uc == '\'') {
            continue; // Join apostrophes ("Link's" -> "links")
        } else if (uc == 0xC3 && i + 1 < len) {
            const unsigned char b1 = static_cast<unsigned char>(src[i + 1]);
            ++i;
            if (b1 == 0x9F) { // ß -> ss
                clean[clean_len++] = 's';
                if (clean_len + 1 < sizeof(clean)) clean[clean_len++] = 's';
            } else if (b1 == 0x86 || b1 == 0xA6) { // Æ / æ -> ae
                clean[clean_len++] = 'a';
                if (clean_len + 1 < sizeof(clean)) clean[clean_len++] = 'e';
            } else {
                char folded = fold_utf8_latin1(b1);
                clean[clean_len++] = folded ? folded : ' ';
            }
        } else if (uc == 0xC5 && i + 1 < len) {
            const unsigned char b1 = static_cast<unsigned char>(src[i + 1]);
            ++i;
            if (b1 == 0x92 || b1 == 0x93) { // Œ / œ -> oe
                clean[clean_len++] = 'o';
                if (clean_len + 1 < sizeof(clean)) clean[clean_len++] = 'e';
            } else {
                clean[clean_len++] = ' ';
            }
        } else if ((uc == 0xCC || uc == 0xCD) && i + 1 < len) {
            // Skip UTF-8 Combining Diacritical Marks (U+0300..U+036F) from macOS NFD filenames
            // (e.g. "Poke\xCC\x81mon" -> "pokemon", "Ko\xCC\x88nig" -> "konig")
            ++i;
            continue;
        } else if (uc == 0xC2 && i + 1 < len) {
            ++i; // Strip ® / © / NBSP etc.
            clean[clean_len++] = ' ';
        } else if (uc == 0xE2 && i + 2 < len &&
                   static_cast<unsigned char>(src[i + 1]) == 0x80 &&
                   (static_cast<unsigned char>(src[i + 2]) == 0x99 ||
                    static_cast<unsigned char>(src[i + 2]) == 0x98)) {
            i += 2; // Join UTF-8 curly apostrophes
            continue;
        } else if (uc == 0xE2 && i + 2 < len &&
                   static_cast<unsigned char>(src[i + 1]) == 0x84 &&
                   static_cast<unsigned char>(src[i + 2]) == 0xA2) {
            i += 2; // Strip ™
            clean[clean_len++] = ' ';
        } else {
            clean[clean_len++] = ' ';
        }
    }

    size_t buf_pos = 0;

    auto emit_subtok = [&](const char* p, size_t tlen) {
        if (tlen == 0 || out.count >= MAX_TOKENS) return;
        if ((tlen == 3 && (std::memcmp(p, "the", 3) == 0 || std::memcmp(p, "and", 3) == 0)) ||
            (tlen == 1 && p[0] == 'a') ||
            (tlen == 2 && std::memcmp(p, "an", 2) == 0)) {
            return;
        }
        if (is_filename_noise_word(p, tlen)) {
            return;
        }
        if (out.count > 0 && is_prefixed_version(p, tlen)) {
            return;
        }
        if (out.count > 0 && std::isdigit(static_cast<unsigned char>(p[0])) &&
            is_version_keyword(out.toks[out.count - 1])) {
            --out.count;
            return;
        }
        uint8_t rlen = 0;
        if (const char* r = map_roman_literal(p, tlen, rlen)) {
            out.toks[out.count++] = { r, rlen };
            return;
        }
        size_t copy_n = std::min(tlen, sizeof(out.buf) - buf_pos);
        if (copy_n == 0) return;
        char* dst = out.buf + buf_pos;
        std::memcpy(dst, p, copy_n);
        buf_pos += copy_n;
        out.toks[out.count++] = { dst, static_cast<uint8_t>(std::min<size_t>(copy_n, 255)) };
    };

    size_t i = 0;
    while (i < clean_len) {
        while (i < clean_len && clean[i] == ' ') ++i;
        if (i >= clean_len) break;
        size_t c_start = i;
        while (i < clean_len && clean[i] != ' ') ++i;
        const char* cp = clean + c_start;
        size_t clen    = i - c_start;

        while (clen > 0 && cp[0] == '.') { ++cp; --clen; }
        while (clen > 0 && cp[clen - 1] == '.') { --clen; }
        if (clen == 0) continue;

        if (out.count > 0 && is_dotted_version(cp, clen)) {
            if (is_version_keyword(out.toks[out.count - 1])) {
                --out.count;
            }
            continue;
        }

        size_t s = 0;
        while (s < clen) {
            while (s < clen && cp[s] == '.') ++s;
            size_t st = s;
            while (s < clen && cp[s] != '.') ++s;
            if (s > st) {
                emit_subtok(cp + st, s - st);
            }
        }
    }

    if (out.count == 0) {
        buf_pos = 0;
        for (size_t k = 0; k < clean_len && buf_pos < sizeof(out.buf); ++k) {
            if (std::isalnum(static_cast<unsigned char>(clean[k]))) {
                out.buf[buf_pos++] = clean[k];
            }
        }
        if (buf_pos > 0) {
            out.toks[out.count++] = { out.buf, static_cast<uint8_t>(std::min<size_t>(buf_pos, 255)) };
        }
    }

    out.compact_len = 0;
    for (size_t k = 0; k < out.count; ++k) {
        size_t copy_n = std::min<size_t>(out.toks[k].len, sizeof(out.compact) - 1 - out.compact_len);
        if (copy_n > 0) {
            std::memcpy(out.compact + out.compact_len, out.toks[k].ptr, copy_n);
            out.compact_len += copy_n;
        }
    }
    out.compact[out.compact_len] = '\0';
}

inline bool tok_equal(const TokSlice& a, const TokSlice& b) {
    return a.len == b.len && std::memcmp(a.ptr, b.ptr, a.len) == 0;
}

inline bool mem_contains(const char* hay, size_t hlen, const char* needle, size_t nlen) {
    if (nlen == 0 || hlen < nlen) return false;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        if (hay[i] == needle[0] && std::memcmp(hay + i, needle, nlen) == 0) return true;
    }
    return false;
}

} // namespace gamebub::core::title_match
