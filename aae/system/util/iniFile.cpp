// Shared master copy: C:\Source2026\shared\inifile\iniFile.cpp. Unified from the per-project copies
// (AAE system/util/iniFile.cpp and mp4_av_player_vs2022/util/iniFile.cpp).
// Shared version 12/6/2026: file order kept, batching, bool-returning setters, log callback
// (no project headers), locale-independent numbers, atomic save with error reporting.
// Local changes in the earlier copy: UTF-8 paths, safe replacement,
// null section/value treated as empty on write.
// New code update 7/17/2026
// Updated 6/22/2025 for secure functions and bugfixes
// Removed dependency on legacy Windows functions.
// Added string functions for other uses.
// Some code below was written with the assistance of ChatGPT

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


#include "iniFile.h"
#include <algorithm>
#include <charconv>
#include <cfloat>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// Everything below is internal. The old per-project copies leaked get_value, LoadIniFile,
// SaveIniFile and update_or_add_entry as global symbols; they now live in this namespace.
namespace {

// One line of a section. Key lines are written back as key=value; every other line
// (comments, blank lines, malformed lines) is kept verbatim in raw.
struct Entry {
    std::string key;
    std::string value;
    std::string raw;
    bool is_key = false;
};

// Sections keep FILE ORDER. The unnamed section "" (lines before the first header),
// when it exists, is always first.
struct Section {
    std::string name;
    std::vector<Entry> entries;
};

std::vector<Section> g_data;
std::string g_path;          // UTF-8
int g_batch_depth = 0;
bool g_dirty = false;        // memory differs from the file (only ever set by writes)
IniLogFn g_log = nullptr;
bool g_case_insensitive = false;   // ini_set_case_insensitive()

// Section and key name comparison. Case-insensitive mode folds ASCII letters only (the
// same rule the old Win32 profile API callers relied on); the spelling in the file is kept.
bool name_eq(const std::string& a, const std::string& b) {
    if (!g_case_insensitive) return a == b;
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

#if defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
void log_error(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_log)
        g_log(buf);
    else
        std::fprintf(stderr, "%s\n", buf);
}

// UTF-8 std::string -> std::filesystem::path without std::filesystem::u8path, which is
// deprecated in C++20.
//
// On Windows, a path that is NOT well-formed UTF-8 is taken as an ANSI-code-page string
// instead. Older callers build their paths with std::filesystem::path::string() (ANSI);
// with a non-ASCII install folder those bytes are not valid UTF-8, and converting them as
// UTF-8 would throw. A conversion that fails either way gives an empty path, so the load
// finds nothing and the save reports an error rather than the program terminating.
#ifdef _WIN32
bool is_valid_utf8(const std::string& s) {
    const size_t n = s.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = (unsigned char)s[i];
        size_t extra;
        if (c < 0x80) extra = 0;
        else if (c >= 0xC2 && c <= 0xDF) extra = 1;
        else if (c >= 0xE0 && c <= 0xEF) extra = 2;
        else if (c >= 0xF0 && c <= 0xF4) extra = 3;
        else return false;
        if (extra && i + extra >= n) return false;   // truncated sequence
        for (size_t k = 1; k <= extra; ++k)
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
        i += extra + 1;
    }
    return true;
}
#endif

std::filesystem::path make_path(const std::string& utf8) {
    try {
#ifdef _WIN32
        if (!is_valid_utf8(utf8)) return std::filesystem::path(utf8);   // ANSI code page
#endif
#if defined(__cpp_lib_char8_t)
        const std::u8string u(utf8.begin(), utf8.end());
        return std::filesystem::path(u);
#else
        return std::filesystem::u8path(utf8);
#endif
    } catch (...) {
        return std::filesystem::path();
    }
}

std::string trim(const std::string& s) {
    // NOTE: the old copies used find_first_not_of("") -- an EMPTY charset -- making it
    // a no-op. On CRLF files the trailing \r then survived into every line,
    // so "[section]\r" never matched the [..] test and whole sections were
    // silently unparsed (reads fell back to defaults, and saves appended
    // duplicate keys instead of updating). Trim real whitespace.
    const char* ws = " \t\r\n";
    size_t start = s.find_first_not_of(ws);
    size_t end = s.find_last_not_of(ws);
    return (start == std::string::npos) ? std::string() : s.substr(start, end - start + 1);
}

// Values are trimmed of spaces and tabs only (a reload would give back exactly that).
std::string trim_blank(const std::string& s) {
    const char* ws = " \t";
    size_t start = s.find_first_not_of(ws);
    size_t end = s.find_last_not_of(ws);
    return (start == std::string::npos) ? std::string() : s.substr(start, end - start + 1);
}

bool is_blank_line(const std::string& raw) { return trim(raw).empty(); }

Section* find_section(const std::string& name) {
    for (auto& s : g_data)
        if (name_eq(s.name, name)) return &s;
    return nullptr;
}

Section& get_or_create_section(const std::string& name) {
    if (Section* s = find_section(name)) return *s;
    if (name.empty()) {
        // The unnamed section is always first.
        g_data.insert(g_data.begin(), Section{ name, {} });
        return g_data.front();
    }
    g_data.push_back(Section{ name, {} });
    return g_data.back();
}

Entry* find_entry(Section& sec, const std::string& key) {
    for (auto& e : sec.entries)
        if (e.is_key && name_eq(e.key, key)) return &e;
    return nullptr;
}

void add_raw(Section& sec, const std::string& line) {
    Entry e;
    e.raw = line;
    sec.entries.push_back(e);
}

void load_file() {
    g_data.clear();
    if (g_path.empty()) return;
    std::ifstream file(make_path(g_path), std::ios::binary);
    if (!file.is_open()) return;   // missing file: empty data, not an error

    std::string line, current;
    bool first = true;
    while (std::getline(file, line)) {
        if (first) {
            first = false;
            // UTF-8 BOM: skip it; it is not written back.
            if (line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
                (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
                line.erase(0, 3);
        }
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
            line.pop_back();

        const std::string trimmed = trim(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
            add_raw(get_or_create_section(current), line);
        } else if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
            current = trimmed.substr(1, trimmed.size() - 2);
            get_or_create_section(current); // Ensure section exists
        } else {
            const size_t eq = line.find('=');
            if (eq == std::string::npos) {
                add_raw(get_or_create_section(current), line);
                continue;
            }
            // Trim both (includes \r so CRLF files parse identically)
            const std::string key = trim(line.substr(0, eq));
            const std::string value = trim(line.substr(eq + 1));

            // NOTE (2026-07-17): inline comment stripping REMOVED.
            // Comments are FULL-LINE only (';' or '#' at line start).
            // Both characters are legal in Windows paths and in device
            // identity strings; stripping them here silently corrupted
            // values on every reload (device-path assignments came back
            // truncated as "\\?\HID" and never matched again). Numeric
            // values carrying a legacy inline comment still parse fine:
            // the number parsers stop at the first non-numeric character.
            //
            // Values MAY contain spaces (Windows paths do). Keys must
            // not -- a key with spaces or tabs is ambiguous and unreadable.
            Section& sec = get_or_create_section(current);
            if (key.empty() || key.find_first_of(" \t") != std::string::npos) {
                add_raw(sec, line); // treat as invalid, keep verbatim
                continue;
            }
            // Duplicate keys within a section: LAST occurrence wins
            // (standard ini semantics), stored in the first occurrence's slot.
            // This also self-heals files that accumulated duplicate blocks while
            // the CRLF bug above kept appending instead of updating -- the stale
            // first copy is dropped, the user's latest value is kept,
            // and the next save writes the section back clean.
            if (Entry* e = find_entry(sec, key)) {
                e->value = value;
            } else {
                Entry e2;
                e2.key = key;
                e2.value = value;
                e2.raw = line;
                e2.is_key = true;
                sec.entries.push_back(e2);
            }
        }
    }
}

bool save_file() {
    if (g_path.empty()) {
        log_error("ini: save failed: no ini file has been set (SetIniFile)");
        return false;
    }

    // Build the whole file in memory first.
    std::string out;
    bool last_was_comment = false;
    bool prev_had_trailing_blank = false;
    for (const auto& sec : g_data) {
        if (!sec.name.empty()) {
            // Exactly one blank line before a header, unless the file starts here or the
            // last line written is a comment with no blank line after it (a comment block
            // right above a header stays attached to that header; a comment block that was
            // followed by a blank line keeps that blank line).
            if (!out.empty() && (!last_was_comment || prev_had_trailing_blank)) out += '\n';
            out += '[';
            out += sec.name;
            out += "]\n";
            last_was_comment = false;
        }

        // Drop TRAILING blank lines from the section body -- the single canonical blank
        // is written before the next header. Without this, the separator would be
        // re-read as section content on the next load and every save+load
        // cycle would grow the file by one blank line per section.
        // Blank lines in the middle of a section are preserved.
        size_t last = sec.entries.size();
        while (last > 0) {
            const Entry& e = sec.entries[last - 1];
            if (!e.is_key && is_blank_line(e.raw))
                --last;
            else
                break;
        }
        prev_had_trailing_blank = last < sec.entries.size();

        for (size_t i = 0; i < last; ++i) {
            const Entry& e = sec.entries[i];
            if (e.is_key) {
                out += e.key;
                out += '=';
                out += e.value;
                out += '\n';
                last_was_comment = false;
            } else {
                out += e.raw;
                out += '\n';
                const std::string t = trim(e.raw);
                last_was_comment = !t.empty() && (t[0] == ';' || t[0] == '#');
            }
        }
    }

    // Atomic save: write to a temp file, then swap it in. An in-place rewrite
    // truncates the target first -- a crash, power loss, or full disk mid-write
    // would leave a gutted config and silently reset every setting to defaults.
    const std::string tmpname = g_path + ".tmp";
    const std::filesystem::path tmp = make_path(tmpname);
    const std::filesystem::path target = make_path(g_path);
    std::error_code ignored;
    {
        // Text mode: CRLF on Windows is intended.
        std::ofstream file(tmp, std::ios::trunc);
        if (!file.is_open()) {
            log_error("ini: cannot open temp file '%s' for writing", tmpname.c_str());
            return false;
        }
        file.write(out.data(), (std::streamsize)out.size());
        file.flush();
        bool ok = file.good();
        file.close();
        ok = ok && !file.fail();
        if (!ok) {
            log_error("ini: write to '%s' failed (disk full?); keeping existing '%s'",
                tmpname.c_str(), g_path.c_str());
            std::filesystem::remove(tmp, ignored);
            return false;
        }
    }

    // Never delete the previous settings before replacement succeeds.
#ifdef _WIN32
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const unsigned long err = (unsigned long)GetLastError();
        log_error("ini: replace '%s' failed (Windows error %lu)", g_path.c_str(), err);
        std::filesystem::remove(tmp, ignored);
        return false;
    }
#else
    std::error_code ec;
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        log_error("ini: replace '%s' failed: %s", g_path.c_str(), ec.message().c_str());
        std::filesystem::remove(tmp, ignored);
        return false;
    }
#endif
    return true;
}

// Save unsaved batched changes to the current file (used before switching or reloading).
void flush_pending() {
    if (g_dirty) {
        if (!g_path.empty()) save_file();
        g_dirty = false;
    }
}

const std::string* find_value(const std::string& section, const std::string& key) {
    for (const auto& sec : g_data) {
        if (!name_eq(sec.name, section)) continue;
        for (const auto& e : sec.entries)
            if (e.is_key && name_eq(e.key, key)) return &e.value;
        break;
    }
    return nullptr;
}

std::string s_of(const char* p) { return p ? std::string(p) : std::string(); }

// Write-time guard: reject anything that would be unreadable or corrupting
// on the NEXT load. Failing loudly here beats the old failure mode, where
// the write succeeded and the value silently came back wrong at startup
// (that's how device-path assignments vanished across restarts).
bool write_ok(const std::string& section, const char* key, const std::string& value) {
    if (!key || !key[0]) {
        log_error("ini: rejected write to [%s]: empty key", section.c_str());
        return false;
    }
    if (key[0] == ';' || key[0] == '#' || key[0] == '[') {
        log_error("ini: rejected key '%s' in [%s]: would parse as comment/section", key, section.c_str());
        return false;
    }
    if (std::strpbrk(key, " \t=\r\n")) {
        log_error("ini: rejected key '%s' in [%s]: contains space/tab/'='/newline", key, section.c_str());
        return false;
    }
    if (value.find_first_of("\r\n") != std::string::npos) {
        log_error("ini: rejected value for [%s] %s: embedded newline would break the file", section.c_str(), key);
        return false;
    }
    if (section.find_first_of("\r\n") != std::string::npos) {
        log_error("ini: rejected section name for key '%s': embedded newline would break the file", key);
        return false;
    }
    return true;
}

bool set_value(const char* section_in, const char* key_in, const char* value_in) {
    // Callers may pass library strings that can be null (e.g. a monitor name);
    // std::string cannot be built from nullptr, so store them as empty.
    const std::string section = s_of(section_in);
    const std::string value = trim_blank(s_of(value_in));   // what a reload would give back
    if (!write_ok(section, key_in, value)) return false;
    const std::string key = key_in;

    if (const std::string* cur = find_value(section, key)) {
        if (*cur == value) return true;   // nothing to do
    }

    Section& sec = get_or_create_section(section);
    if (Entry* existing = find_entry(sec, key)) {
        existing->value = value;
    } else {
        // Insert right after the last key line. With no keys yet: after the leading run of
        // non-blank lines, so a new key cannot land below a comment block that belongs to
        // the NEXT section header.
        size_t pos = 0;
        bool have_key = false;
        for (size_t i = 0; i < sec.entries.size(); ++i) {
            if (sec.entries[i].is_key) { pos = i + 1; have_key = true; }
        }
        if (!have_key) {
            pos = 0;
            while (pos < sec.entries.size() && !is_blank_line(sec.entries[pos].raw)) ++pos;
        }
        Entry e;
        e.key = key;
        e.value = value;
        e.raw = key + "=" + value;
        e.is_key = true;
        sec.entries.insert(sec.entries.begin() + (std::ptrdiff_t)pos, e);
    }

    g_dirty = true;
    if (g_batch_depth > 0) return true;
    const bool ok = save_file();
    if (ok) g_dirty = false;
    return ok;
}

// Numbers are parsed with std::from_chars: locale-independent (an atof under a comma-decimal
// locale truncates "0.5" to 0). Leading blanks and one '+' are skipped, the longest numeric
// prefix is used and the rest ignored (legacy files carry inline comments like "5 ; note").
bool skip_lead(const std::string& s, const char*& p, const char*& e) {
    p = s.data();
    e = p + s.size();
    while (p < e && (*p == ' ' || *p == '\t')) ++p;
    if (p < e && *p == '+') {
        ++p;
        if (p < e && (*p == '-' || *p == '+')) return false;   // "+-5" is not a number
    }
    return true;
}

int parse_int(const std::string& s) {
    const char* p; const char* e;
    if (!skip_lead(s, p, e)) return 0;
    int v = 0;
    const std::from_chars_result r = std::from_chars(p, e, v);
    if (r.ec == std::errc()) return v;
    if (r.ec == std::errc::result_out_of_range) return (p < e && *p == '-') ? INT_MIN : INT_MAX;
    return 0;
}

float parse_float(const std::string& s) {
    const char* p; const char* e;
    if (!skip_lead(s, p, e)) return 0.0f;
    double v = 0.0;
    const std::from_chars_result r = std::from_chars(p, e, v);
    if (r.ec != std::errc()) return 0.0f;
    if (v > (double)FLT_MAX) return FLT_MAX;
    if (v < -(double)FLT_MAX) return -FLT_MAX;
    return (float)v;
}

// Like the number parsers, only the first word counts, so a hand-edited line with a
// trailing note ("fullscreen = true   ; windowed if false") still reads as true.
bool is_true_text(const std::string& s) {
    std::string t = s.substr(0, s.find_first_of(" \t"));
    for (auto& c : t)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return t == "true" || t == "1" || t == "yes" || t == "on";
}

// Shortest round-trip fixed notation, locale-independent: 0.5f -> "0.5", 100.0f -> "100".
bool set_float(const char* section, const char* key, float val) {
    char buf[128];
    const std::to_chars_result r = std::to_chars(buf, buf + sizeof buf, val, std::chars_format::fixed);
    if (r.ec != std::errc()) {
        log_error("ini: cannot format float for [%s] %s", section ? section : "", key ? key : "");
        return false;
    }
    const std::string text(buf, r.ptr);
    return set_value(section, key, text.c_str());
}

} // namespace

void SetIniFile(const char* szFileName) {
    flush_pending();
    // Keep the full UTF-8 path, including portable installations with Unicode names.
    g_path = szFileName ? szFileName : "";
    load_file();
}

void ReloadIniFile() {
    flush_pending();
    load_file();
}

void ini_begin_batch() { ++g_batch_depth; }

bool ini_end_batch() {
    if (g_batch_depth > 0) --g_batch_depth;
    if (g_batch_depth > 0 || !g_dirty) return true;
    const bool ok = save_file();
    if (ok) g_dirty = false;
    return ok;
}

void ini_set_log_callback(IniLogFn fn) { g_log = fn; }

void ini_set_case_insensitive(bool enabled) {
    if (enabled == g_case_insensitive) return;
    // Save pending changes under the old rule, then reload so sections and keys that
    // differ only in case are merged (or separated again) consistently.
    flush_pending();
    g_case_insensitive = enabled;
    load_file();
}

bool has_config_section(const char* section) {
    // A [header] line creates the section in load_file even when no keys
    // follow it, so plain membership - not "has entries" - is the question.
    return find_section(s_of(section)) != nullptr;
}

int get_config_int(const char* section, const char* key, int defval) {
    const std::string* v = find_value(s_of(section), s_of(key));
    return v ? parse_int(*v) : defval;
}

float get_config_float(const char* section, const char* key, float defval) {
    const std::string* v = find_value(s_of(section), s_of(key));
    return v ? parse_float(*v) : defval;
}

bool get_config_bool(const char* section, const char* key, bool defval) {
    const std::string* v = find_value(s_of(section), s_of(key));
    return v ? is_true_text(*v) : defval;
}

char* get_config_string(const char* section, const char* key, const char* defval) {
    const std::string* v = find_value(s_of(section), s_of(key));
    const std::string val = v ? *v : s_of(defval);
    char* res = new char[val.size() + 1];
    // memcpy with the exact length, rather than MSVC's strcpy_s: the buffer is
    // sized from val.size() a line above, so there is nothing to check.
    std::memcpy(res, val.c_str(), val.size() + 1);

    // Caller must delete[] the returned pointer!
    return res;
}

bool set_config_string(const char* section, const char* key, const char* val) {
    return set_value(section, key, val);
}

bool set_config_int(const char* section, const char* key, int val) {
    char buf[32];
    const std::to_chars_result r = std::to_chars(buf, buf + sizeof buf, val);
    *r.ptr = '\0';
    return set_value(section, key, buf);
}

bool set_config_float(const char* section, const char* key, float val) {
    return set_float(section, key, val);
}

bool set_config_bool(const char* section, const char* key, bool val) {
    return set_value(section, key, val ? "True" : "False");
}


// std::string overloads
int get_config_int(const std::string& section, const std::string& key, int defaultValue) {
    return get_config_int(section.c_str(), key.c_str(), defaultValue);
}

float get_config_float(const std::string& section, const std::string& key, float defaultValue) {
    return get_config_float(section.c_str(), key.c_str(), defaultValue);
}

bool get_config_bool(const std::string& section, const std::string& key, bool defaultValue) {
    return get_config_bool(section.c_str(), key.c_str(), defaultValue);
}

bool has_config_section(const std::string& section) {
    return has_config_section(section.c_str());
}

std::string get_config_string(const std::string& section, const std::string& key, const std::string& defaultValue) {
    char* result = get_config_string(section.c_str(), key.c_str(), defaultValue.c_str());
    std::string value(result);
    delete[] result;
    return value;
}

bool set_config_int(const std::string& section, const std::string& key, int value) {
    return set_config_int(section.c_str(), key.c_str(), value);
}

bool set_config_float(const std::string& section, const std::string& key, float value) {
    return set_float(section.c_str(), key.c_str(), value);
}

bool set_config_bool(const std::string& section, const std::string& key, bool value) {
    return set_config_bool(section.c_str(), key.c_str(), value);
}

bool set_config_string(const std::string& section, const std::string& key, const std::string& value) {
    return set_config_string(section.c_str(), key.c_str(), value.c_str());
}
