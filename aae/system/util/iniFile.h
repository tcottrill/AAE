#ifndef SHARED_INIFILE_H
#define SHARED_INIFILE_H

// Shared ini-file library (master copy: C:\Source2026\shared\inifile).
// Programs vendor a copy of iniFile.h / iniFile.cpp and keep it in sync with the master.
//
// Rules that apply to every function below:
//  * Paths are UTF-8 (std::string / const char*). On Windows convert a
//    std::filesystem::path with u8string(). For older callers that still pass string()
//    (ANSI code page), a path that is not well-formed UTF-8 is read as ANSI on Windows.
//  * There is ONE global current file (SetIniFile). Not thread-safe: call from one
//    thread, or serialize calls yourself.
//  * Section and key names are CASE-SENSITIVE unless ini_set_case_insensitive(true)
//    has been called.
//  * Null section => "", null default string => "", null key => treated as "" on read
//    (so it never matches) and rejected on write.
//  * Comments are full-line only (';' or '#' at the start of a line). Values may contain
//    ';', '#', '=' and spaces.
//  * The library has no dependency on any project header. Errors go to the callback set
//    with ini_set_log_callback(), or to stderr when none is set.

#include <string>

void SetIniFile(const char* szFileName);
// Reload the current file, e.g. to pick up changes written by another instance.
// Both SetIniFile() and ReloadIniFile() first save any unsaved batched changes to the
// CURRENT file, then (re)load. The batch depth is not affected.
void ReloadIniFile();

// True if the currently loaded ini declares [szSection] at all, whether or not
// that section holds any keys. Lets a caller tell "this file says nothing about
// this game" apart from "every key happened to read back its default".
bool  has_config_section(const char* szSection);
bool  has_config_section(const std::string& section);

// A missing key returns the caller's default unchanged. A key that is present but not
// numeric reads as 0. Numbers are parsed locale-independently and anything after the
// numeric prefix is ignored ("5 ; note" reads as 5). Bool: "true", "1", "yes", "on"
// (any case) are true; any other present value is false. Like the numbers, a bool reads
// only its first word, so "true   ; note" is true.
int   get_config_int(const char* szSection, const char* szKey, int iDefaultValue);
float get_config_float(const char* szSection, const char* szKey, float fltDefaultValue);
bool  get_config_bool(const char* szSection, const char* szKey, bool bolDefaultValue);
char* get_config_string(const char* szSection, const char* szKey, const char* szDefaultValue); // Caller must delete[] (allocated with new[])

// All setters return true if the value was accepted and, when a save happened, the save
// succeeded. They return false for a rejected write (empty key, key starting with ; # [
// or containing space, tab, '=' or a newline, value or section containing a newline) and
// for a failed save. Setting a key to the value it already has does nothing and returns
// true. Inside a batch (below) the file is not written until the outermost ini_end_batch().
bool set_config_int(const char* szSection, const char* szKey, int iValue);
bool set_config_float(const char* szSection, const char* szKey, float fltValue);
bool set_config_bool(const char* szSection, const char* szKey, bool bolValue);
bool set_config_string(const char* szSection, const char* szKey, const char* szValue);

// std string overloads

int   get_config_int(const std::string& section, const std::string& key, int defaultValue);
float get_config_float(const std::string& section, const std::string& key, float defaultValue);
bool  get_config_bool(const std::string& section, const std::string& key, bool defaultValue);
std::string get_config_string(const std::string& section, const std::string& key, const std::string& defaultValue);

bool set_config_int(const std::string& section, const std::string& key, int value);
bool set_config_float(const std::string& section, const std::string& key, float value);
bool set_config_bool(const std::string& section, const std::string& key, bool value);
bool set_config_string(const std::string& section, const std::string& key, const std::string& value);

// Batching: inside begin/end the set_config_* calls only change memory and mark the data
// dirty. The outermost ini_end_batch() writes the file once if anything changed and
// returns whether that succeeded (true if there was nothing to write). Batches nest.
void ini_begin_batch();
bool ini_end_batch();

struct IniBatch {
    IniBatch() { ini_begin_batch(); }
    ~IniBatch() { ini_end_batch(); }
    IniBatch(const IniBatch&) = delete;
    IniBatch& operator=(const IniBatch&) = delete;
};

// Case-insensitive section and key names (off by default). When on, "[Video]" and
// "[video]" are the same section and "Width" and "width" the same key; ASCII letters only.
// The spelling already in the file is kept when a value is updated; a new section or key
// is written with the spelling of the call that created it. Values are never case-folded.
// The setting is global and stays on across SetIniFile() calls. Changing it saves any
// unsaved batched changes and reloads the current file; normally call it once at startup,
// before SetIniFile().
void ini_set_case_insensitive(bool enabled);

// Error reporting. The message has no trailing newline. nullptr restores the stderr default.
typedef void (*IniLogFn)(const char* message);
void ini_set_log_callback(IniLogFn fn);

#endif // SHARED_INIFILE_H
