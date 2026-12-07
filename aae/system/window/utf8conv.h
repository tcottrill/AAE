// Shared master copy: C:\Source2026\shared\utf8conv\utf8conv.h. Programs vendor a copy of this
// header and keep it in sync with the master.
//
// Portable UTF-8 / UTF-16 / UTF-32 / wide-string conversion. Header-only, C++17, standard library
// only (no <windows.h>, no <codecvt>, no <locale>). The conversions never throw by themselves
// (apart from std::bad_alloc from the output string) and never assert.
//
// Invalid input is never dropped silently: each maximal invalid subpart becomes one U+FFFD.
//
// Notes for Windows callers:
//   * The result of Utf8ToWide can be passed to Win32 W APIs through .c_str().
//   * The functions take string_view types, so a std::string, std::wstring or a literal converts
//     implicitly. A null `const char*` must not be passed (std::string_view from nullptr is
//     undefined behavior).

/*
This is free and unencumbered software released into the public domain.

Anyone is free to copy, modify, publish, use, compile, sell, or
distribute this software, either in source code form or as a compiled
binary, for any purpose, commercial or non - commercial, and by any
means.

In jurisdictions that recognize copyright laws, the author or authors
of this software dedicate any and all copyright interest in the
software to the public domain.We make this dedication for the benefit
of the public at large and to the detriment of our heirs and
successors.We intend this dedication to be an overt act of
relinquishment in perpetuity of all present and future rights to this
software under copyright law.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR
OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.

For more information, please refer to < https://unlicense.org/>
*/

#ifndef SHARED_UTF8CONV_H
#define SHARED_UTF8CONV_H

#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>

namespace utf8conv {

namespace detail {

constexpr char32_t kReplacement = 0xFFFD;

// Decodes one code point starting at s[i] and advances i past the bytes consumed (at least one).
// On invalid input returns U+FFFD, sets valid = false and consumes the maximal invalid subpart.
inline char32_t DecodeOne(std::string_view s, std::size_t& i, bool& valid) {
    const std::size_t n = s.size();
    const unsigned b0 = static_cast<unsigned char>(s[i]);
    valid = true;
    if (b0 < 0x80u) {
        ++i;
        return static_cast<char32_t>(b0);
    }

    unsigned need = 0;       // continuation bytes still required
    unsigned lo = 0x80u;     // allowed range of the first continuation byte
    unsigned hi = 0xBFu;
    char32_t cp = 0;
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        need = 1;
        cp = b0 & 0x1Fu;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
        need = 2;
        cp = b0 & 0x0Fu;
        if (b0 == 0xE0u) lo = 0xA0u;        // no overlong 3-byte forms
        else if (b0 == 0xEDu) hi = 0x9Fu;   // no surrogates
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
        need = 3;
        cp = b0 & 0x07u;
        if (b0 == 0xF0u) lo = 0x90u;        // no overlong 4-byte forms
        else if (b0 == 0xF4u) hi = 0x8Fu;   // nothing above U+10FFFF
    } else {
        // 80..BF stray continuation, C0/C1 overlong leads, F5..FF.
        ++i;
        valid = false;
        return kReplacement;
    }

    std::size_t j = i + 1;
    for (unsigned k = 0; k < need; ++k, ++j) {
        if (j >= n) {                       // truncated at end of input
            i = j;
            valid = false;
            return kReplacement;
        }
        const unsigned b = static_cast<unsigned char>(s[j]);
        if (b < lo || b > hi) {             // bad continuation: do not consume it
            i = j;
            valid = false;
            return kReplacement;
        }
        cp = (cp << 6) | (b & 0x3Fu);
        lo = 0x80u;
        hi = 0xBFu;
    }
    i = j;
    return cp;
}

inline void AppendUtf8(std::string& out, char32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// UTF-8 to a string of 16-bit units (UTF-16) or 32-bit units (UTF-32), chosen by sizeof(CharT).
template <class Str>
inline Str Utf8ToUnits(std::string_view s) {
    using CharT = typename Str::value_type;
    static_assert(sizeof(CharT) == 2 || sizeof(CharT) == 4, "unsupported character width");
    Str out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        bool valid = true;
        const char32_t cp = DecodeOne(s, i, valid);
        if constexpr (sizeof(CharT) == 2) {
            if (cp >= 0x10000u) {
                const char32_t v = cp - 0x10000u;
                out.push_back(static_cast<CharT>(0xD800u + (v >> 10)));
                out.push_back(static_cast<CharT>(0xDC00u + (v & 0x3FFu)));
            } else {
                out.push_back(static_cast<CharT>(cp));
            }
        } else {
            out.push_back(static_cast<CharT>(cp));
        }
    }
    return out;
}

// A string of 16-bit (UTF-16) or 32-bit (UTF-32) units to UTF-8.
template <class View>
inline std::string UnitsToUtf8(View s) {
    using CharT = typename View::value_type;
    using U = std::make_unsigned_t<CharT>;
    static_assert(sizeof(CharT) == 2 || sizeof(CharT) == 4, "unsupported character width");
    std::string out;
    out.reserve(s.size() * 3);
    const std::size_t n = s.size();
    for (std::size_t i = 0; i < n; ++i) {
        const char32_t u = static_cast<char32_t>(static_cast<U>(s[i]));
        if constexpr (sizeof(CharT) == 2) {
            if (u >= 0xD800u && u <= 0xDBFFu) {
                if (i + 1 < n) {
                    const char32_t u2 = static_cast<char32_t>(static_cast<U>(s[i + 1]));
                    if (u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                        AppendUtf8(out, 0x10000u + ((u - 0xD800u) << 10) + (u2 - 0xDC00u));
                        ++i;
                        continue;
                    }
                }
                AppendUtf8(out, kReplacement);      // lone high surrogate
            } else if (u >= 0xDC00u && u <= 0xDFFFu) {
                AppendUtf8(out, kReplacement);      // lone low surrogate
            } else {
                AppendUtf8(out, u);
            }
        } else {
            if ((u >= 0xD800u && u <= 0xDFFFu) || u > 0x10FFFFu) AppendUtf8(out, kReplacement);
            else AppendUtf8(out, u);
        }
    }
    return out;
}

}  // namespace detail

// True if the whole string is well-formed UTF-8 (no overlongs, surrogates, values above U+10FFFF,
// truncated sequences or stray continuation bytes). Embedded NULs are valid. Empty is valid.
inline bool IsValidUtf8(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        bool valid = true;
        detail::DecodeOne(s, i, valid);
        if (!valid) return false;
    }
    return true;
}

inline std::u16string Utf8ToUtf16(std::string_view s) { return detail::Utf8ToUnits<std::u16string>(s); }
inline std::string Utf16ToUtf8(std::u16string_view s) { return detail::UnitsToUtf8(s); }
inline std::u32string Utf8ToUtf32(std::string_view s) { return detail::Utf8ToUnits<std::u32string>(s); }
inline std::string Utf32ToUtf8(std::u32string_view s) { return detail::UnitsToUtf8(s); }

// wchar_t is UTF-16 where it is 16 bits wide (Windows) and UTF-32 where it is 32 bits wide (Linux).
inline std::wstring Utf8ToWide(std::string_view s) { return detail::Utf8ToUnits<std::wstring>(s); }
inline std::string WideToUtf8(std::wstring_view s) { return detail::UnitsToUtf8(s); }

}  // namespace utf8conv

#endif  // SHARED_UTF8CONV_H
