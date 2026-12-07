// -----------------------------------------------------------------------------
// AAE - ROM set and sample file I/O
// Loads and verifies a game's ROM set from its zip archives (own archive, then
// the parent's), validates the driver's ROM table, and loads the per-game sample
// archive into the mixer. Also holds the hiscore / NVRAM load and save helpers.
//
// License:
//   This program is free software: you can redistribute it and/or modify
//   it under the terms of the GNU General Public License as published by
//   the Free Software Foundation, either version 3 of the License, or
//   (at your option) any later version.
//
//   This program is distributed in the hope that it will be useful,
//   but WITHOUT ANY WARRANTY; without even the implied warranty of
//   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
//   GNU General Public License for more details.
//
//   You should have received a copy of the GNU General Public License
//   along with this program. If not, see <https://www.gnu.org/licenses/>.
//
// -----------------------------------------------------------------------------

#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <memory>
#include <filesystem>
#include <cstring>
#include <cstdarg>
#include <cstdint>

#include "aae_fileio.h"
#include "sys_log.h"
#include "zip_reader.h"
#include "aae_mame_driver.h"
#include "memory.h"
#include "path_helper.h"
#include "sha-1.h"
#include "iniFile.h"
#include "mixer.h"
#include "process_result.h"
#include <set>
#include <vector>

// Verbose ROM-loader logging (DLOG lines); uncomment this define to turn it back on.
//#define DEBUG_LOG 1

#ifdef DEBUG_LOG
#define DLOG(msg, ...) LOG_INFO(msg, ##__VA_ARGS__)
#else
#define DLOG(msg, ...)
#endif

CSHA1 sha1;

// Wrapper for std::filesystem or sys_fileio check
bool file_exists(const std::string& filename)
{
    // You could also just call fileExistsReadable(filename.c_str());
    // error_code overloads: no throw on a bad path or an access error.
    std::error_code ec;
    const bool exists = std::filesystem::exists(filename, ec);
    if (ec || !exists) return false;
    const bool regular = std::filesystem::is_regular_file(filename, ec);
    return !ec && regular;
}

bool file_exists(const char* filename)
{
    if (!filename) return false;
    return file_exists(std::string(filename));
}

// Wrapper for text saving
int save_file_char(const char* filename, const char* buf, int size) {
    // Cast char* to unsigned char* and let sys_fileio handle it
    return saveFile(filename, (const unsigned char*)buf, size) ? 1 : 0;
}

int load_hi_aae(int start, int size, int image)
{
    std::string fullpath = getpathM("hi", 0) + "/";
    fullpath.append(Machine->gamedrv->name);
    fullpath.append(".aae");

    // Use sys_fileio to check existence
    if (!fileExistsReadable(fullpath.c_str())) {
        LOG_INFO("Hiscore / nvram file not found: %s", fullpath.c_str());
        return 1;
    }

    // Use sys_fileio to load
    uint8_t* data = loadFile(fullpath.c_str());
    if (!data) {
        LOG_INFO("Failed to load Hiscore file");
        return 1;
    }

    // Safety check size
    size_t fileSize = getLastFileSize();
    if (fileSize < (size_t)size) {
        LOG_INFO("Hiscore file too small");
        free(data);
        return 1;
    }

    LOG_INFO("Loading Hiscore table / nvram from %s", fullpath.c_str());
    std::memcpy(Machine->memory_region[CPU0] + start, data, size);
    free(data);
    return 0;
}

int save_hi_aae(int start, int size, int image)
{
    std::string fullpath = getpathM("hi", 0) + "/";
    fullpath.append(Machine->gamedrv->name);
    fullpath.append(".aae");

    LOG_INFO("Saving Hiscore table / nvram to %s", fullpath.c_str());

    // We can copy to buffer or just cast memory pointer if we are careful, 
    // but saving safely implies using the buffer.
    // Machine->memory_region is likely valid memory.

    return saveFile(fullpath.c_str(), Machine->memory_region[CPU0] + start, size) ? 0 : 1;
}

// -----------------------------------------------------------------------------
// Generic NVRAM persistence (MAME generic_0fill / generic_1fill equivalent)
//
// A driver calls nvram_set_region(buf, size, fill) in its init() to register its
// battery-backed RAM region, then uses AAE_DRIVER_NVRAM(generic_nvram_handler).
// The emulator opens the per-game NVRAM file (osd_fopen / OSD_FILETYPE_NVRAM) on
// game start/stop and calls the handler: read_or_write==0 loads it (or fills with
// `fill` on a first boot with no file), ==1 saves it. `fill` defaults to 0x00
// (MAME generic_0fill); pass 0xFF for chips that power up all-ones. Pass a
// negative `fill` when the driver's init() already lays down factory defaults:
// first boot then keeps whatever init() wrote instead of clearing the region.
// -----------------------------------------------------------------------------
static unsigned char* s_nvram_region = nullptr;
static int            s_nvram_region_size = 0;
static int            s_nvram_fill = 0x00;

void nvram_set_region(void* ptr, int size, int fill)
{
    s_nvram_region      = (unsigned char*)ptr;
    s_nvram_region_size = size;
    s_nvram_fill        = fill;   // <0 => no fill: keep init()'s contents on first boot
}

void generic_nvram_handler(void* file, int read_or_write)
{
    if (!s_nvram_region || s_nvram_region_size <= 0)
    {
        LOG_INFO("generic_nvram_handler: no region registered (call nvram_set_region in init)");
        return;
    }

    if (read_or_write)
    {
        osd_fwrite(file, s_nvram_region, s_nvram_region_size);
        LOG_INFO("Saved %d bytes of NVRAM", s_nvram_region_size);
    }
    else if (file)
    {
        osd_fread(file, s_nvram_region, s_nvram_region_size);
        LOG_INFO("Loaded %d bytes of NVRAM", s_nvram_region_size);
    }
    else if (s_nvram_fill >= 0)
    {
        memset(s_nvram_region, s_nvram_fill & 0xff, s_nvram_region_size);   // first boot: no file yet
        LOG_INFO("Initialized %d bytes of NVRAM (fill 0x%02X)", s_nvram_region_size, s_nvram_fill & 0xff);
    }
    else
    {
        LOG_INFO("First-boot NVRAM: kept driver factory defaults (%d bytes)", s_nvram_region_size);
    }
}

// -----------------------------------------------------------------------------
// find_file_by_crc
// Linear scan of an open zip's directory for an entry whose CRC32
// matches `crc`. Used as the fallback lookup when a ROM file was renamed
// (or the set only differs from its parent by filename) but the content is
// identical to what the RomModule table expects. `crc` == 0 is treated as
// "unknown" and never matches, matching the RomModule convention elsewhere
// in this file (crc == 0 skips the CRC check).
// -----------------------------------------------------------------------------
static const ZipEntry* find_file_by_crc(const ZipArchive& zip, unsigned int crc)
{
    if (!crc) return nullptr;
    return zip.findCrc(crc);
}

// The one rule for locating a ROM archive "<name>.zip": when config.exrompath is
// non-null and non-empty, try "<exrompath>/<name>.zip" (trailing slashes and
// backslashes of exrompath removed); if that file does not exist, or exrompath
// is null/empty, use "<getpathM("roms")>/<name>.zip". Returns the path chosen;
// `usedFallback` (optional) is set when the exrompath candidate was not used.
static std::string locate_rom_zip(const char* name, bool* usedFallback = nullptr)
{
    if (usedFallback) *usedFallback = false;
    if (config.exrompath && config.exrompath[0])
    {
        std::string ex = config.exrompath;
        while (ex.size() > 1 && (ex.back() == '/' || ex.back() == '\\')) ex.pop_back();
        std::string path = ex + "/" + name + ".zip";
        if (file_exists(path)) return path;
    }
    if (usedFallback) *usedFallback = true;
    return getpathM("roms", 0) + "/" + name + ".zip";
}

// Resolves the on-disk zip path for a ROM archive base name (see
// locate_rom_zip). Returns true and fills `outPath` if the zip exists.
static bool resolve_rom_zip_path(const char* archname, std::string& outPath)
{
    outPath = locate_rom_zip(archname);
    return file_exists(outPath);
}

// -----------------------------------------------------------------------------
// verify_rom
// Looks up ROM romnum in archname's zip, falling back to a CRC scan of the
// same zip, then to parentname's zip (by filename, then CRC) when the own
// zip doesn't have it. `parentname` may be nullptr for parent/standalone
// sets. Both archives (whichever were opened) are closed on every exit path.
// -----------------------------------------------------------------------------
int verify_rom(const char* archname, const char* parentname, const struct RomModule* p, int romnum)
{
    if (!archname || !p) return 4;

    const auto& rom = p[romnum];

    if (!rom.filename || rom.filename == (char*)-1 || rom.filename == (char*)-2)
        return 4;
    if (rom.loadAddr == ROM_REGION_START || rom.loadAddr == 0x999)
        return 4;

    LOG_INFO("Trying to verify ROM %s", rom.filename);

    std::string ownPath;
    bool ownExists = resolve_rom_zip_path(archname, ownPath);

    ZipArchive ownZip;
    bool ownOpen = ownExists && ownZip.open(ownPath);
    if (ownExists && !ownOpen)
        LOG_INFO("ROM ZIP unreadable: %s (%s)", ownPath.c_str(), ownZip.errorText().c_str());

    ZipArchive parentZip;
    bool parentOpen = false;
    std::string parentPath;

    if (!ownOpen && !parentname) {
        LOG_INFO("ROM ZIP not found: %s", ownPath.c_str());
        return 5; // NOZIP
    }

    ZipArchive* srcZip = nullptr;
    const ZipEntry* entry = nullptr;
    int method = 0; // 0 = own by name, 1 = own by CRC, 2 = parent by name, 3 = parent by CRC

    if (ownOpen) {
        entry = ownZip.find(rom.filename);
        if (!entry) {
            entry = find_file_by_crc(ownZip, rom.crc);
            method = 1;
        }
        if (entry) srcZip = &ownZip;
    }

    if (!entry && parentname) {
        if (resolve_rom_zip_path(parentname, parentPath)) {
            parentOpen = parentZip.open(parentPath);
            if (!parentOpen)
                LOG_INFO("ROM ZIP unreadable: %s (%s)", parentPath.c_str(), parentZip.errorText().c_str());
        }

        if (parentOpen) {
            entry = parentZip.find(rom.filename);
            method = 2;
            if (!entry) {
                entry = find_file_by_crc(parentZip, rom.crc);
                method = 3;
            }
            if (entry) srcZip = &parentZip;
        }
    }

    int result;
    if (!entry || !srcZip) {
        if (!ownOpen && !parentOpen) {
            LOG_INFO("ROM ZIP not found: %s", ownPath.c_str());
            result = 5; // NOZIP
        } else {
            LOG_INFO("ROM file not found in zip: %s", rom.filename);
            result = 4; // NOFILE
        }
    }
    else {
        if (method != 0) {
            LOG_INFO("ROM %s found in %s archive via %s", rom.filename,
                (method == 2 || method == 3) ? "parent" : "own",
                (method == 1 || method == 3) ? "CRC" : "name");
        }

        {
            // The real entry size is used for the read and the hashes below. A ROM
            // followed by a ROM_CONTINUE legitimately differs from this entry's
            // romSize (same exemption as load_roms and validate_rom_set).
            unsigned int actualSize = (unsigned int)entry->size;
            const bool followedByContinue = (p[romnum + 1].filename == (char*)-2);
            if (actualSize != static_cast<unsigned int>(rom.romSize) && !followedByContinue) {
                LOG_INFO("ROM size mismatch: %s expected %d, got %u", rom.filename, rom.romSize, actualSize);
                result = 3; // BADSIZE
            }
            else {
                std::vector<uint8_t> buf;
                if (!srcZip->read(*entry, buf)) {   // also checks the zip's CRC
                    LOG_INFO("ROM file failed to extract from zip: %s", rom.filename);
                    result = 4;
                }
                else {
                    result = 1; // OK

                    if (rom.sha) {
                        const char* calcSha = sha1.CalculateHash(buf.data(), actualSize);
                        if (strcmp(calcSha, rom.sha) != 0) {
                            LOG_INFO("ROM SHA1 mismatch: %s expected %s", rom.filename, rom.sha);
                            result = 0; // BAD?
                        }
                    }

                    // A CRC-fallback lookup (method 1/3) already matched the
                    // expected CRC by construction; only re-check it for
                    // ROMs found by name, same as before this fallback existed.
                    if (result == 1 && rom.crc && (method == 0 || method == 2)) {
                        unsigned int fileCrc = entry->crc;
                        if (fileCrc != rom.crc) {
                            LOG_INFO("ROM CRC mismatch: %s expected %08X, got %08X", rom.filename, rom.crc, fileCrc);
                            result = 0; // BAD?
                        }
                    }
                }
            }
        }
    }

    return result;   // the archives close as ownZip/parentZip go out of scope
}

int verify_sample(const char** samples, int num)
{
    if (!samples || !samples[0] || !samples[num]) return 4;

    // samples[0] is the archive name as load_samples_batch uses it, normally
    // already "<game>.zip"; append the extension only when it is missing.
    std::string archiveName = samples[0];
    {
        const size_t n = archiveName.size();
        const bool hasZip = n >= 4 &&
            (archiveName[n - 4] == '.') &&
            (archiveName[n - 3] == 'z' || archiveName[n - 3] == 'Z') &&
            (archiveName[n - 2] == 'i' || archiveName[n - 2] == 'I') &&
            (archiveName[n - 1] == 'p' || archiveName[n - 1] == 'P');
        if (!hasZip) archiveName += ".zip";
    }
    std::string sampleZip = getpathM("samples", 0) + std::string("/") + archiveName;
    if (!file_exists(sampleZip)) {
        LOG_INFO("Sample ZIP not found: %s", sampleZip.c_str());
        return 5; // NOZIP
    }

    const char* filename = samples[num];
    unsigned char* buf = loadZip(sampleZip.c_str(), filename);
    if (!buf) {
        LOG_INFO("Sample file not found in zip: %s", filename);
        return 4; // NOFILE
    }

    free(buf);
    return 1; // OK
}

// -----------------------------------------------------------------------------
// ROM set validation (read-only pre-pass for load_roms)
//
// Walks the same entries load_roms will, locates each ROM with the SAME rules
// (own zip by name, own by CRC, parent by name, parent by CRC), and records
// every problem instead of stopping at the first. Nothing is allocated or
// copied, so a bad set is reported completely before any region exists.
// CRC / SHA-1 mismatches are not problems here: load_roms only logs those.
// -----------------------------------------------------------------------------
namespace
{
    struct RomZipProbe
    {
        std::string    name;          // "foo.zip"
        bool           exists = false;
        bool           open = false;
        ZipArchive     zip;
        std::string    openError;     // why an existing archive could not be opened
    };

    void probe_rom_zip(const char* base, RomZipProbe& p)
    {
        p.name = std::string(base) + ".zip";

        // Same two places load_roms opens from.
        std::string path = locate_rom_zip(base);

        p.exists = file_exists(path);
        if (p.exists)
        {
            p.open = p.zip.open(path);
            if (!p.open) p.openError = p.zip.errorText();
        }
    }

    void close_rom_zip(RomZipProbe& p)
    {
        p.zip.close();
        p.open = false;
    }

    // Human text for where an archive is looked for.
    std::string rom_search_places()
    {
        std::string ex = config.exrompath ? config.exrompath : "";
        while (!ex.empty() && (ex.back() == '/' || ex.back() == '\\')) ex.pop_back();
        if (ex.empty() || ex == "roms")
            return "roms/";
        return ex + "/ and roms/";
    }

    // "foo.zip NOT FOUND (searched ...)" or "foo.zip: unreadable or corrupt archive"
    std::string describe_bad_archive(const RomZipProbe& p)
    {
        if (p.exists)
            return p.name + ": unreadable or corrupt archive" +
                (p.openError.empty() ? std::string() : " (" + p.openError + ")");
        return p.name + " NOT FOUND (searched " + rom_search_places() + ")";
    }

    const char* rom_game_name(const char* archname)
    {
        if (Machine && Machine->gamedrv && Machine->gamedrv->name)
            return Machine->gamedrv->name;
        return archname ? archname : "?";
    }
}

// Returns true when every required ROM can be found with the right size.
// Otherwise fills `problems` (one line each, decisive file name first).
static bool validate_rom_set(const char* archname, const char* parentname,
                             const struct RomModule* p, std::vector<std::string>& problems)
{
    RomZipProbe own, parent;
    probe_rom_zip(archname, own);

    bool parentProbed = false;
    auto ensure_parent = [&]() -> bool {
        if (!parentProbed)
        {
            parentProbed = true;
            if (parentname) probe_rom_zip(parentname, parent);
        }
        return parent.open;
    };

    bool ok = true;
    std::set<std::string> seen;
    auto add_problem = [&](const std::string& line) {
        ok = false;
        if (seen.insert(line).second) problems.push_back(line);
    };

    // Whole-archive failures, exactly where load_roms would give up.
    if (!own.open && !(parentname && ensure_parent()))
    {
        add_problem(describe_bad_archive(own));
        if (parentname)
            add_problem(describe_bad_archive(parent));
        close_rom_zip(own);
        close_rom_zip(parent);
        return false;
    }

    for (int i = 0; p[i].romSize > 0; ++i)
    {
        if (p[i].loadAddr == ROM_REGION_START) continue;           // region header
        if (p[i].filename == (char*)-1) continue;                  // ROM_RELOAD
        if (p[i].filename == (char*)-2) continue;                  // ROM_CONTINUE
        if (!p[i].filename) continue;

        const char* fname = p[i].filename;
        const ZipEntry* ent = nullptr;
        const char* srcName = nullptr;

        // Same calls, same order as load_roms: own by name, own by CRC (when
        // crc != 0), parent by name, parent by CRC.
        if (own.open)
        {
            ent = own.zip.find(fname);
            if (!ent && p[i].crc) ent = own.zip.findCrc(p[i].crc);
            if (ent) srcName = own.name.c_str();
        }
        if (!ent && parentname && ensure_parent())
        {
            ent = parent.zip.find(fname);
            if (!ent && p[i].crc) ent = parent.zip.findCrc(p[i].crc);
            if (ent) srcName = parent.name.c_str();
        }

        if (!ent)
        {
            std::string where;
            if (own.open) where = own.name;
            if (parentname && parent.open)
                where += (where.empty() ? "" : ", ") + parent.name;
            std::string line = std::string(fname) + " NOT FOUND (searched " + where + " by name and CRC";
            if (!own.open)
                line += "; " + own.name + (own.exists ? " unreadable" : " not found");
            if (parentname && !parent.open)
                line += "; " + parent.name + (parent.exists ? " unreadable" : " not found");
            line += ")";
            add_problem(line);
            continue;
        }

        // Same size rule as the load loop: a ROM_CONTINUE entry after this one
        // means the file legitimately differs from this entry's size.
        if ((uint64_t)p[i].romSize != ent->size && p[i + 1].filename != (char*)-2)
        {
            add_problem(std::string(fname) + " WRONG SIZE: expected " + std::to_string(p[i].romSize) +
                " bytes, found " + std::to_string((unsigned long long)ent->size) + " in " + srcName);
        }
    }

    close_rom_zip(own);
    close_rom_zip(parent);
    return ok;
}

// -----------------------------------------------------------------------------
// load_roms
// Needs more than sys_fileio's loadZip (one named file out of one archive): it
// keeps the own and parent archives open for the whole table, finds each ROM by
// name then by CRC (own archive first, then the parent's), and re-reads the
// same entry for ROM_RELOAD. Uses ZipArchive (zip_reader.h) directly.
// -----------------------------------------------------------------------------

// printf into a std::string (error detail lines).
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
static std::string strf(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return std::string(buf);
}

// <exrompath>/<name>.zip, else <roms>/<name>.zip
static std::string rom_zip_path(const char* name, bool log_fallback = false)
{
    bool usedFallback = false;
    std::string path = locate_rom_zip(name, &usedFallback);
    if (usedFallback && log_fallback)
    {
        DLOG("Rom not found in external path, looking in rom folder");
    }
    return path;
}

int load_roms(const char* archname, const char* parentname, const struct RomModule* p)
{
    // Read-only pre-pass: report EVERY unusable ROM before anything is loaded.
    {
        std::vector<std::string> problems;
        if (!validate_rom_set(archname, parentname, p, problems))
        {
            procres_fatal(AAE_EXIT_MISSING_FILES,
                "AAE: unable to start game \"%s\": required ROM files unavailable.", rom_game_name(archname));
            for (const std::string& line : problems)
            {
                LOG_ERROR("ROM check: %s", line.c_str());
                procres_detail("%s", line.c_str());
            }
            return EXIT_FAILURE;
        }
    }

    ZipArchive own, parent;
    bool own_open = false, parent_open = false, parent_attempted = false;

    const std::string ownpath = rom_zip_path(archname, true);
    DLOG("ROM Path: %s", ownpath.c_str());
    const bool own_exists = file_exists(ownpath.c_str());
    if (own_exists)
    {
        own_open = own.open(ownpath);
        if (!own_open) LOG_ERROR("%s: %s", ownpath.c_str(), own.errorText().c_str());
    }

    // Opens the parent archive on first use only (merged sets keep clone ROMs
    // in the parent zip; also the fallback when the own zip is missing).
    auto open_parent_if_needed = [&]() -> bool {
        if (parent_attempted) return parent_open;
        parent_attempted = true;
        if (!parentname) return false;
        const std::string parentpath = rom_zip_path(parentname);
        if (!file_exists(parentpath.c_str())) return false;
        parent_open = parent.open(parentpath);
        if (parent_open) LOG_INFO("Opened parent archive: %s.zip", parentname);
        else LOG_ERROR("%s: %s", parentpath.c_str(), parent.errorText().c_str());
        return parent_open;
    };

    if (!own_open)
    {
        if (!open_parent_if_needed())
        {
            LOG_ERROR("Zip File %s failed to open. Archive missing?", archname);
            procres_fatal(AAE_EXIT_MISSING_FILES,
                "AAE: unable to start game \"%s\": required ROM files unavailable.", rom_game_name(archname));
            procres_detail("%s.zip NOT FOUND or unreadable (searched %s)", archname, rom_search_places().c_str());
            return EXIT_FAILURE;
        }
        if (own_exists)
            LOG_INFO("Archive %s.zip could not be read; loading from parent archive %s.zip instead", archname, parentname);
        else
            LOG_INFO("Archive %s.zip not found; loading from parent archive %s.zip instead", archname, parentname);
    }

    std::vector<uint8_t> zipdata;                 // kept for the ROM_CONTINUE entries that follow
    ZipArchive* src_zip = nullptr;                // archive the current entry came from
    const ZipEntry* entry = nullptr;
    ZipArchive* last_source_zip = nullptr;        // what supplied the preceding real ROM (ROM_RELOAD)
    const ZipEntry* last_source_entry = nullptr;
    const char* last_reload_filename = nullptr;
    int cpunum = 0, region = 0;

    // Every failure after the archives are open ends here: the same three
    // headlines as before, one detail line, and the closing log line the old
    // "goto end" path printed.
    enum FailKind { FAIL_UNAVAILABLE, FAIL_UNUSABLE, FAIL_DRIVER };
    auto fail = [&](FailKind kind, const std::string& detail) -> int {
        switch (kind)
        {
        case FAIL_UNAVAILABLE:
            procres_fatal(AAE_EXIT_MISSING_FILES,
                "AAE: unable to start game \"%s\": required ROM files unavailable.", rom_game_name(archname));
            break;
        case FAIL_UNUSABLE:
            procres_fatal(AAE_EXIT_MISSING_FILES,
                "AAE: unable to start game \"%s\": required ROM files unusable.", rom_game_name(archname));
            break;
        default:
            procres_fatal(AAE_EXIT_FATAL, "AAE: driver error in ROM table for game \"%s\"", rom_game_name(archname));
            break;
        }
        procres_detail("%s", detail.c_str());
        LOG_INFO("Finished loading roms");
        return EXIT_FAILURE;
    };

    DLOG("ROM_START(%s)", archname);
    for (int i = 0; p[i].romSize > 0; i++)
    {
        if (p[i].loadAddr == ROM_REGION_START)
        {
            new_memory_region(p[i].loadtype, p[i].romSize, p[i].disposable);
            cpunum = p[i].loadtype;
            // A ROM_RELOAD may only repeat a ROM from its own region.
            last_source_zip = nullptr;
            last_source_entry = nullptr;
            last_reload_filename = nullptr;
            continue;
        }

        const bool is_continue = p[i].filename == (char*)-2;
        const bool is_reload = p[i].filename == (char*)-1;
        int skip = 0;

        // Name for messages about this entry (a continue or reload has no name of its own).
        const char* shown = "<null>";
        if (is_continue)
        {
            int k = i - 1;
            while (k >= 0 && p[k].filename == (char*)-2) --k;
            shown = (k >= 0 && p[k].filename && p[k].filename != (char*)-1) ? p[k].filename
                : (last_reload_filename ? last_reload_filename : "<continue>");
        }
        else if (is_reload)
        {
            // last_reload_filename is set below, before the first message that uses it
            shown = "<reload>";
        }
        else if (p[i].filename)
        {
            shown = p[i].filename;
        }

        if (is_continue)
        {
            // cumulative offset of the preceding chunks (multi-way ROM_CONTINUE, e.g. dkongjr 5c/5e)
            for (int k = i - 1; k >= 0; --k)
            {
                skip += p[k].romSize;
                if (p[k].filename != (char*)-2) break;
            }
        }
        else
        {
            if (is_reload)
            {
                // Reuse the exact entry that supplied the preceding ROM (it may have
                // been found by CRC under another name).
                // Table-shape check: needs a preceding entry in the same region
                // (not a region header) and a real ROM remembered from it.
                if (i == 0 || p[i - 1].loadAddr == ROM_REGION_START ||
                    !last_source_zip || !last_source_entry)
                {
                    LOG_ERROR("ROM_RELOAD at entry %d has no preceding ROM in its region", i);
                    return fail(FAIL_DRIVER, strf("ROM_RELOAD at entry %d (load address 0x%04x, size 0x%x) has no preceding ROM in the same region to reload",
                        i, p[i].loadAddr, (unsigned)p[i].romSize));
                }
                // last_reload_filename is set when the real ROM loads, so it is
                // never a ROM_RELOAD / ROM_CONTINUE sentinel.
                shown = last_reload_filename ? last_reload_filename : "<reload>";
                src_zip = last_source_zip;
                entry = last_source_entry;
                LOG_INFO("ROM_RELOAD(0x%04x, 0x%04x)", p[i].loadAddr, p[i].romSize);
            }
            else
            {
                LOG_INFO("Starting to load Rom: %s", shown);
                last_reload_filename = p[i].filename;   // a real name (or null), never a sentinel
                src_zip = nullptr;
                entry = nullptr;
                int method = 0;   // 0 own/name, 1 own/CRC, 2 parent/name, 3 parent/CRC

                if (own_open)
                {
                    if (p[i].filename) entry = own.find(p[i].filename);
                    if (!entry && p[i].crc) { entry = own.findCrc(p[i].crc); method = 1; }
                    if (entry) src_zip = &own;
                }
                if (!entry && open_parent_if_needed())
                {
                    if (p[i].filename) entry = parent.find(p[i].filename);
                    method = 2;
                    if (!entry && p[i].crc) { entry = parent.findCrc(p[i].crc); method = 3; }
                    if (entry) src_zip = &parent;
                }
                if (entry && method != 0)
                    LOG_INFO("ROM %s supplied by %s archive via %s", shown,
                        method >= 2 ? "parent" : "own", (method & 1) ? "CRC" : "name");

                last_source_zip = src_zip;
                last_source_entry = entry;
            }

            if (!entry || !src_zip)
            {
                LOG_ERROR("File not found in zip: %s", shown);
                if (is_reload)
                    // ROM_RELOAD with no preceding source: the driver table is wrong.
                    return fail(FAIL_DRIVER, strf("ROM_RELOAD at entry %d has no preceding ROM to reload", i));
                if (parentname)
                    return fail(FAIL_UNAVAILABLE, strf("%s NOT FOUND (searched %s.zip, %s.zip)", shown, archname, parentname));
                return fail(FAIL_UNAVAILABLE, strf("%s NOT FOUND (searched %s.zip)", shown, archname));
            }

            if (config.debug_profile_code) LOG_INFO("Loading Rom: %s", shown);

            if ((uint64_t)p[i].romSize != entry->size && p[i + 1].filename != (char*)-2)   // not followed by ROM_CONTINUE
            {
                LOG_ERROR("Warning: File Size Mismatch, check your rom definition and romset.");
                return fail(FAIL_UNUSABLE, strf("%s WRONG SIZE: expected %d bytes, found %llu",
                    shown, p[i].romSize, (unsigned long long)entry->size));
            }

            if (!src_zip->read(*entry, zipdata))   // decompresses and checks the zip's CRC
            {
                LOG_ERROR("%s: %s", shown, src_zip->errorText().c_str());
                return fail(FAIL_UNUSABLE, strf("%s: extraction failed (%s)", shown, src_zip->errorText().c_str()));
            }

            if (!is_reload)
            {
                const char* shatest = sha1.CalculateHash(zipdata.data(), (unsigned)zipdata.size());
                if (p[i].sha && strcmp(shatest, p[i].sha) != 0)
                    LOG_ERROR("SHA-1 mismatch. Expected: %s, Got: %s", p[i].sha, shatest);
                if (p[i].crc && entry->crc != p[i].crc)
                    LOG_ERROR("CRC mismatch: Expected %x, Got %x", p[i].crc, entry->crc);
            }

            region = cpunum;
        }

        // The copy loops below read zipdata[0 .. need): make sure those bytes exist
        // (a ROM_CONTINUE with no preceding ROM, or one whose chunks add up to more
        // than the file holds, would otherwise read past the buffer).
        size_t need = 0;
        switch (p[i].loadtype)
        {
        case ROM_LOAD_NORMAL:
        case ROM_LOAD_NIB_LOW_T:
        case ROM_LOAD_NIB_HIGH_T:
            need = (size_t)skip + (size_t)p[i].romSize;
            break;
        case ROM_LOAD_16:
            need = (size_t)p[i].romSize;
            break;
        default:
            break;
        }
        if (need > zipdata.size())
        {
            LOG_ERROR("ROM %s: table needs %llu bytes of data, the file holds %llu", shown,
                (unsigned long long)need, (unsigned long long)zipdata.size());
            return fail(FAIL_UNUSABLE, strf("%s: ROM data too short (%s): expected at least %llu bytes, found %llu",
                shown, is_continue ? "ROM_CONTINUE" : "ROM_LOAD", (unsigned long long)need, (unsigned long long)zipdata.size()));
        }

        // (also covers a ROM_CONTINUE: the old loader did not check there and would crash)
        if (region < 0 || region >= MAX_MEMORY_REGIONS)
        {
            LOG_ERROR("ROM %s targets memory region %d, which is not a valid region", shown, region);
            return fail(FAIL_DRIVER, strf("%s targets memory region %d, which is not a valid region (0..%d)",
                shown, region, (int)MAX_MEMORY_REGIONS - 1));
        }
        unsigned char* mem = Machine->memory_region[region];
        if (!mem)
        {
            LOG_ERROR("ROM %s targets memory region %d, which was not allocated", shown, region);
            return fail(FAIL_DRIVER, strf("%s targets memory region %d, which the driver never allocated", shown, region));
        }

        // Destination check: the last byte written must lie inside the region.
        // 64-bit arithmetic so nothing wraps (loadAddr is unsigned, so it cannot
        // be negative; an absurdly large one simply fails the bound).
        {
            const uint64_t regionLen = (uint64_t)memory_region_length(region);
            const uint64_t addr = (uint64_t)p[i].loadAddr;
            const uint64_t cnt = (uint64_t)(p[i].romSize > 0 ? p[i].romSize : 0);
            bool fits = true;
            switch (p[i].loadtype)
            {
            case ROM_LOAD_NORMAL:
            case ROM_LOAD_NIB_LOW_T:
            case ROM_LOAD_NIB_HIGH_T:
                fits = (addr + cnt <= regionLen);
                break;
            case ROM_LOAD_16:
                fits = (cnt == 0) || (addr + 2 * (cnt - 1) < regionLen);
                break;
            default:
                break;   // invalid load type: nothing is written
            }
            if (!fits)
            {
                LOG_ERROR("ROM %s: load address 0x%x, size 0x%x does not fit region %d (length 0x%x)",
                    shown, p[i].loadAddr, (unsigned)p[i].romSize, region, (unsigned)regionLen);
                return fail(FAIL_DRIVER, strf("%s: load address 0x%x + size 0x%x does not fit memory region %d (length 0x%x)",
                    shown, p[i].loadAddr, (unsigned)p[i].romSize, region, (unsigned)regionLen));
            }
        }

        switch (p[i].loadtype)
        {
        case ROM_LOAD_NORMAL:
            for (int j = 0; j < p[i].romSize; j++) mem[j + p[i].loadAddr] = zipdata[j + skip];
            break;
        case ROM_LOAD_16:
            for (int j = 0; j < p[i].romSize; j++) mem[(j * 2) + p[i].loadAddr] = zipdata[j];
            break;
        case ROM_LOAD_NIB_LOW_T:
            for (int j = 0; j < p[i].romSize; j++)
                mem[j + p[i].loadAddr] = (unsigned char)((mem[j + p[i].loadAddr] & 0xF0) | (zipdata[j + skip] & 0x0F));
            break;
        case ROM_LOAD_NIB_HIGH_T:
            for (int j = 0; j < p[i].romSize; j++)
                mem[j + p[i].loadAddr] = (unsigned char)((mem[j + p[i].loadAddr] & 0x0F) | ((zipdata[j + skip] & 0x0F) << 4));
            break;
        default:
            LOG_ERROR("Invalid load type in ROM loader");
            break;
        }
    }

    LOG_INFO("Finished loading roms");
    return EXIT_SUCCESS;
}


// --- SAMPLE LOADER ---

// Custom Deleter for unique_ptr using free
struct MallocDeleter {
    void operator()(uint8_t* p) const { free(p); }
};

// Why a sample could not be used (load_sample_core's out-parameter).
enum SampleFail
{
    SAMPLE_FAIL_NONE = 0,
    SAMPLE_FAIL_MISSING,    // no zip entry and no loose file
    SAMPLE_FAIL_EMPTY,      // found, but zero length
    SAMPLE_FAIL_BAD_DATA    // found, but not decodable WAV data
};

// `why` may be null. Returns the sample id (>= 0) or a negative value. Note a
// corrupt WAV still returns a valid id (the mixer registers its error.wav);
// *why is SAMPLE_FAIL_BAD_DATA then so the caller can report it.
static int load_sample_core(const std::string& zip_path, const std::string& zip_entry, const std::string& disk_path, SampleFail* why)
{
    if (why) *why = SAMPLE_FAIL_NONE;
    std::unique_ptr<uint8_t, MallocDeleter> buffer;
    size_t size = 0;
    bool loaded_from_zip = false;

    // A: Try loading from Zip Archive first via sys_fileio
    if (!zip_path.empty()) {
        uint8_t* zip_data = loadZip(zip_path.c_str(), zip_entry.c_str());
        if (zip_data) {
            buffer.reset(zip_data);
            size = getLastZSize();
            loaded_from_zip = true;
        }
    }

    // B: Fallback to direct file load via sys_fileio
    if (!buffer) {
        uint8_t* file_data = loadFile(disk_path.c_str());
        if (file_data) {
            buffer.reset(file_data);
            size = getLastFileSize();
        }
    }

    // C: Validation
    if (!buffer || size == 0) {
        LOG_ERROR("Failed to load sample: '%s' (Checked Zip: '%s' and Disk: '%s')",
            zip_entry.c_str(), zip_path.c_str(), disk_path.c_str());
        if (why) *why = buffer ? SAMPLE_FAIL_EMPTY : SAMPLE_FAIL_MISSING;
        return -1;
    }

    // D: Submit to Mixer
    bool decode_failed = false;
    int sample_id = load_sample_from_buffer_ex(buffer.get(), size, zip_entry.c_str(), true, &decode_failed);
    if (why && (decode_failed || sample_id < 0)) *why = SAMPLE_FAIL_BAD_DATA;

    if (sample_id >= 0) {
        LOG_INFO("Loaded sample ID %d: %s %s",
            sample_id, zip_entry.c_str(), (loaded_from_zip ? "[Zip]" : "[File]"));
    }

    return sample_id;
}

void load_samples_batch(const char* const* sample_list)
{
    if (!sample_list || !sample_list[0]) return;

    std::string archiveName = sample_list[0];
    const std::string samplesDir = getpathM("samples", 0);
    std::string fullZipPath = samplesDir + "/" + archiveName;

    std::string subFolderName = archiveName;
    size_t lastDot = subFolderName.find_last_of('.');
    if (lastDot != std::string::npos) {
        subFolderName = subFolderName.substr(0, lastDot);
    }

    LOG_INFO("Batch loading samples. Archive: '%s', Fallback Dir: '%s/%s/'",
        fullZipPath.c_str(), samplesDir.c_str(), subFolderName.c_str());

    int i = 1;
    while (sample_list[i] != nullptr) {
        const char* filename = sample_list[i];
        if (strcmp(filename, "NULL") == 0) break;

        std::string entryName = filename;
        std::string fullDiskPath = samplesDir + "/" + subFolderName + "/" + entryName;

        SampleFail why = SAMPLE_FAIL_NONE;
        const int sample_id = load_sample_core(fullZipPath, entryName, fullDiskPath, &why);

        // Optional audio: never fatal, but the frontend is told once at exit.
        if (why == SAMPLE_FAIL_MISSING)
            procres_optional_sample(PROCRES_SAMPLE_MISSING, entryName.c_str(), nullptr);
        else if (why == SAMPLE_FAIL_EMPTY)
            procres_optional_sample(PROCRES_SAMPLE_UNREADABLE, entryName.c_str(), "empty file");
        else if (why == SAMPLE_FAIL_BAD_DATA)
            procres_optional_sample(PROCRES_SAMPLE_UNREADABLE, entryName.c_str(), "invalid WAV data");

        if (sample_id < 0) {
            // Sample file missing/unloadable: register a silent placeholder so the
            // remaining samples keep their expected indices. Drivers call
            // sample_start() with hard-coded indices that must match the load
            // order, so skipping a missing sample would shift every later sample
            // down one slot and play the wrong sounds.
            load_silent_sample(entryName.c_str());
        }
        i++;
    }
}

// -----------------------------------------------------------------------------
// load_ambient_samples
//
// Loads the 3 optional AAE ambient audio files from "samples/aae.zip"
// (with loose-file fallback to "samples/aae/").
//
// The ambient files are:
//   - flyback.wav   (CRT horizontal flyback chatter)
//   - psnoise.wav   (power supply hum / buzz)
//   - hiss.wav      (background static / tape hiss)
//
// These are loaded into the mixer's sample registry just like any game
// sample. Because load_sample_from_buffer() assigns sequential IDs via
// ++sound_id, the ambient samples will always get IDs AFTER whatever the
// current game has loaded. They are looked up by NAME (via nameToNum)
// rather than by index, so the number of game samples does not matter.
//
// This function is safe to call even if aae.zip does not exist or if
// individual files are missing -- each file is loaded independently and
// a missing file is logged as INFO, not treated as a fatal error.
// -----------------------------------------------------------------------------
void load_ambient_samples()
{
    // The ambient sample filenames, loaded from "samples/aae.zip"
    static const char* ambient_files[] = {
        "flyback.wav",
        "psnoise.wav",
        "hiss.wav",
        nullptr
    };

    const std::string samplesDir = getpathM("samples", 0);
    const std::string zipPath = samplesDir + "/aae.zip";
    const std::string diskBase = samplesDir + "/aae/";

    LOG_INFO("Loading ambient samples from '%s' (fallback: '%s')", zipPath.c_str(), diskBase.c_str());

    int loaded_count = 0;

    for (int i = 0; ambient_files[i] != nullptr; ++i)
    {
        const std::string entryName = ambient_files[i];
        const std::string diskPath = diskBase + entryName;

        SampleFail why = SAMPLE_FAIL_NONE;
        int id = load_sample_core(zipPath, entryName, diskPath, &why);

        // Missing ambient files are normal and silent (optional AAE extras).
        // A file that is present but unusable is worth telling the user about.
        if (why == SAMPLE_FAIL_EMPTY || why == SAMPLE_FAIL_BAD_DATA)
            procres_optional_sample(PROCRES_SAMPLE_UNREADABLE, ("AAE ambient " + entryName).c_str(),
                why == SAMPLE_FAIL_EMPTY ? "empty file" : "invalid WAV data");

        // A corrupt file still registers the mixer's error sound under this name;
        // looped as ambience that would be audible. Drop it so the ambient sound
        // is simply absent (sample_remove nulls the slot: no other id shifts, and
        // the name lookup no longer finds it).
        if (why == SAMPLE_FAIL_BAD_DATA && id >= 0) {
            LOG_INFO("Ambient sample '%s' is not valid WAV data; removing its placeholder sample ID %d", entryName.c_str(), id);
            sample_remove(id);
            id = -1;
        }

        if (id >= 0) {
            LOG_INFO("Ambient sample '%s' loaded as sample ID %d", entryName.c_str(), id);
            loaded_count++;
        }
        else {
            // Not fatal -- ambient audio is optional
            LOG_INFO("Ambient sample '%s' not found (optional, skipping)", entryName.c_str());
        }
    }

    LOG_INFO("Ambient sample loading complete: %d of 3 loaded", loaded_count);
}
