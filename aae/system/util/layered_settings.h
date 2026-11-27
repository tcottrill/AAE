//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// layered_settings: portable, dependency-free ini store for layered settings.
// Master copy: C:\Source2026\shared\layered_settings\ (vendored byte-identical).
//
// Usage:
//   layset::Store s;
//   s.Load(path);                                   // missing file: true, empty store
//   s.Set("device X", "deadzone", "20");            // new sections and keys append
//   int dz = s.GetInt("device X", "deadzone", 10);  // bad number -> default
//   std::string v;
//   if (s.Resolve("deadzone", {"game g gamepad", "device X"}, &v)) ...  // first section wins
//   std::vector<std::string> ks = s.Keys("device X");   // keys of one section, file order
//   s.Save(path);                                  // writes path.tmp, then renames over path
// Format: [name] runs from the first '[' to the LAST ']' on the line; key=value
// splits at the first '='; keys and values are trimmed of spaces and tabs; whole
// line comments (';' or '#' first) are kept and written back; there are no inline
// comments. Order is file order, so unknown sections and keys survive a Save.
// Lines over 4096 bytes and lines that are neither [..] nor key=value are skipped
// and counted in MalformedLines().
// No globals. Not thread safe: use from one thread.
#pragma once
#include <string>
#include <vector>

namespace layset {

class Store {
public:
    // Missing file: true, store emptied. False only when an existing file cannot be read.
    bool Load(const std::string& path);
    // Writes path + ".tmp", then std::filesystem::rename over path. False on any
    // failure; the old file is left untouched.
    bool Save(const std::string& path) const;

    bool HasSection(const std::string& section) const;
    bool Has(const std::string& section, const std::string& key) const;
    std::string GetString(const std::string& section, const std::string& key,
                          const std::string& def = std::string()) const;
    int   GetInt(const std::string& section, const std::string& key, int def) const;      // non-numeric -> def
    float GetFloat(const std::string& section, const std::string& key, float def) const;  // non-numeric, NaN, inf -> def

    // Set normalises what it stores so a Save can never forge lines: control
    // characters become spaces, ends are trimmed, '=' in a key becomes '_', a key
    // starting with ';', '#' or '[' gets a '_' prefix, and an empty section or key
    // makes Set do nothing. Lookups (Has/Get*/Erase*/Resolve) use the names exactly
    // as passed, so callers should use printable names.
    void Set(const std::string& section, const std::string& key, const std::string& value);
    void SetInt(const std::string& section, const std::string& key, int value);
    void Erase(const std::string& section, const std::string& key);
    void EraseSection(const std::string& section);

    // First section in `chain` that has `key` wins. False = none has it.
    bool Resolve(const std::string& key, const std::vector<std::string>& chain, std::string* out) const;

    std::vector<std::string> Sections() const;   // file order
    // Keys of the key=value entries of a section, file order; comments skipped;
    // empty for a missing section.
    std::vector<std::string> Keys(const std::string& section) const;
    int  MalformedLines() const { return malformed_; }   // from the last Load
    bool Empty() const { return sections_.empty(); }

private:
    struct Entry {
        bool comment = false;       // whole-line comment: text holds the raw line
        std::string key, value;     // key=value entry
        std::string text;           // comment text
    };
    struct Section {
        std::string name;
        std::vector<Entry> entries;
    };
    const Section* FindSection(const std::string& name) const;
    Section* FindSection(const std::string& name);
    const Entry* FindEntry(const std::string& section, const std::string& key) const;

    std::vector<std::string> preamble_;   // whole-line comments before the first section
    std::vector<Section> sections_;
    int malformed_ = 0;
};

}  // namespace layset
