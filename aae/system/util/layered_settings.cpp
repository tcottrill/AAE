//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// layered_settings: see layered_settings.h.
#include "layered_settings.h"

#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace layset {

namespace {

const size_t kMaxLine = 4096;

std::string Trim(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    return s.substr(b, e - b);
}

// Control characters (including CR and LF) become spaces, then the ends are trimmed.
std::string Clean(const std::string& s)
{
    std::string r = s;
    for (char& c : r)
        if ((unsigned char)c < 0x20) c = ' ';
    return Trim(r);
}

}  // namespace

const Store::Section* Store::FindSection(const std::string& name) const
{
    for (const Section& s : sections_)
        if (s.name == name) return &s;
    return nullptr;
}

Store::Section* Store::FindSection(const std::string& name)
{
    for (Section& s : sections_)
        if (s.name == name) return &s;
    return nullptr;
}

const Store::Entry* Store::FindEntry(const std::string& section, const std::string& key) const
{
    const Section* s = FindSection(section);
    if (!s) return nullptr;
    for (const Entry& e : s->entries)
        if (!e.comment && e.key == key) return &e;
    return nullptr;
}

bool Store::Load(const std::string& path)
{
    preamble_.clear();
    sections_.clear();
    malformed_ = 0;

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return true;   // missing file is normal
    if (ec || !std::filesystem::is_regular_file(path, ec)) return false;

    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    if (f.bad()) return false;
    const std::string data = ss.str();

    Section* cur = nullptr;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t nl = data.find('\n', pos);
        if (nl == std::string::npos) nl = data.size();
        std::string raw = data.substr(pos, nl - pos);
        pos = nl + 1;
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();

        if (raw.size() > kMaxLine) { ++malformed_; continue; }
        std::string line = Trim(raw);
        if (line.empty()) continue;

        if (line[0] == ';' || line[0] == '#') {
            if (cur) {
                Entry e;
                e.comment = true;
                e.text = line;
                cur->entries.push_back(e);
            } else {
                preamble_.push_back(line);
            }
            continue;
        }

        if (line[0] == '[') {
            size_t close = line.rfind(']');
            if (close == std::string::npos) { ++malformed_; continue; }
            std::string name = line.substr(1, close - 1);
            cur = FindSection(name);
            if (!cur) {
                sections_.push_back(Section());
                cur = &sections_.back();
                cur->name = name;
            }
            continue;
        }

        size_t eq = line.find('=');
        if (eq == std::string::npos || !cur) { ++malformed_; continue; }
        std::string key = Trim(line.substr(0, eq));
        if (key.empty()) { ++malformed_; continue; }
        std::string value = Trim(line.substr(eq + 1));
        bool found = false;
        for (Entry& e : cur->entries) {
            if (!e.comment && e.key == key) { e.value = value; found = true; break; }
        }
        if (!found) {
            Entry e;
            e.key = key;
            e.value = value;
            cur->entries.push_back(e);
        }
    }
    return true;
}

bool Store::Save(const std::string& path) const
{
    const std::string tmpPath = path + ".tmp";
    {
        std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        for (const std::string& c : preamble_) f << c << '\n';
        for (const Section& s : sections_) {
            bool any = false;
            for (const Entry& e : s.entries)
                if (!e.comment) { any = true; break; }
            if (!any) continue;                     // empty sections are not written
            f << '[' << s.name << "]\n";
            for (const Entry& e : s.entries) {
                if (e.comment) f << e.text << '\n';
                else f << e.key << '=' << e.value << '\n';
            }
        }
        f.flush();
        if (!f) {
            f.close();
            std::error_code ec;
            std::filesystem::remove(tmpPath, ec);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, path, ec);
    if (ec) {
        std::error_code ec2;
        std::filesystem::remove(tmpPath, ec2);
        return false;
    }
    return true;
}

bool Store::HasSection(const std::string& section) const
{
    return FindSection(section) != nullptr;
}

bool Store::Has(const std::string& section, const std::string& key) const
{
    return FindEntry(section, key) != nullptr;
}

std::string Store::GetString(const std::string& section, const std::string& key, const std::string& def) const
{
    const Entry* e = FindEntry(section, key);
    return e ? e->value : def;
}

int Store::GetInt(const std::string& section, const std::string& key, int def) const
{
    const Entry* e = FindEntry(section, key);
    if (!e || e->value.empty()) return def;
    const char* b = e->value.c_str();
    char* end = nullptr;
    errno = 0;
    long v = std::strtol(b, &end, 10);
    if (end == b || *end != '\0' || errno == ERANGE) return def;
    if (v < (long)INT_MIN || v > (long)INT_MAX) return def;
    return (int)v;
}

float Store::GetFloat(const std::string& section, const std::string& key, float def) const
{
    const Entry* e = FindEntry(section, key);
    if (!e || e->value.empty()) return def;
    const char* b = e->value.c_str();
    char* end = nullptr;
    float v = std::strtof(b, &end);
    if (end == b || *end != '\0' || !std::isfinite(v)) return def;
    return v;
}

void Store::Set(const std::string& sectionIn, const std::string& keyIn, const std::string& valueIn)
{
    const std::string section = Clean(sectionIn);
    std::string key = keyIn;
    for (char& c : key)
        if (c == '=') c = '_';
    key = Clean(key);
    if (section.empty() || key.empty()) return;
    if (key[0] == ';' || key[0] == '#' || key[0] == '[') key.insert(key.begin(), '_');
    const std::string value = Clean(valueIn);

    Section* s = FindSection(section);
    if (!s) {
        sections_.push_back(Section());
        s = &sections_.back();
        s->name = section;
    }
    for (Entry& e : s->entries) {
        if (!e.comment && e.key == key) { e.value = value; return; }
    }
    Entry e;
    e.key = key;
    e.value = value;
    s->entries.push_back(e);
}

void Store::SetInt(const std::string& section, const std::string& key, int value)
{
    Set(section, key, std::to_string(value));
}

void Store::Erase(const std::string& section, const std::string& key)
{
    Section* s = FindSection(section);
    if (!s) return;
    for (size_t i = 0; i < s->entries.size(); ++i) {
        if (!s->entries[i].comment && s->entries[i].key == key) {
            s->entries.erase(s->entries.begin() + (std::ptrdiff_t)i);
            return;
        }
    }
}

void Store::EraseSection(const std::string& section)
{
    for (size_t i = 0; i < sections_.size(); ++i) {
        if (sections_[i].name == section) {
            sections_.erase(sections_.begin() + (std::ptrdiff_t)i);
            return;
        }
    }
}

bool Store::Resolve(const std::string& key, const std::vector<std::string>& chain, std::string* out) const
{
    for (const std::string& sec : chain) {
        const Entry* e = FindEntry(sec, key);
        if (e) {
            if (out) *out = e->value;
            return true;
        }
    }
    return false;
}

std::vector<std::string> Store::Sections() const
{
    std::vector<std::string> names;
    names.reserve(sections_.size());
    for (const Section& s : sections_) names.push_back(s.name);
    return names;
}

std::vector<std::string> Store::Keys(const std::string& section) const
{
    std::vector<std::string> keys;
    const Section* s = FindSection(section);
    if (!s) return keys;
    for (const Entry& e : s->entries)
        if (!e.comment) keys.push_back(e.key);
    return keys;
}

}  // namespace layset
