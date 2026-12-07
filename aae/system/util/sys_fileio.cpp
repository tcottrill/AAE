// AAE - file helpers: whole-file load and save (loadFile / saveFile), reading one
// named entry out of a zip (loadZip) or adding one (saveZip), existence and
// directory checks, and small path / extension string utilities.
// The size and CRC of the last load are kept in globals (getLastFileSize,
// getLastZSize, getLastZCrc).

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <cstring>
#include <string>
#include <vector>
#include <filesystem>
#include "sys_fileio.h"
#include "sys_log.h"
#include "path_helper.h"   // getpathM/getpathU - the single exe-path primitive
#include "zip_reader.h"

// Globals used to store state of last operation
size_t filesz = 0;
size_t uncomp_size = 0;
uint32_t last_crc = 0;

#ifdef _MSC_VER
#pragma warning(disable : 4996)
#endif

// -----------------------------------------------------------------------------
// Portable shims for the MSVC-only calls this file used to make directly.
//
// aae_fopen: plain fopen works on both, and the 4996 pragma above already
// suppresses MSVC's "consider fopen_s" deprecation for this translation unit,
// so no warning count changes. Returns nullptr on failure, unlike fopen_s's
// errno_t-out-param convention, which is why the call sites below read a
// little differently now.
//
// aae_fseek64 / aae_ftell64: 64-bit file offsets. MSVC spells them
// _fseeki64/_ftelli64; POSIX has fseeko/ftello, which are 64-bit on Linux
// when _FILE_OFFSET_BITS=64 (the default for 64-bit builds). Needed because
// ROM and sample archives can exceed 2 GB.
// -----------------------------------------------------------------------------
static inline FILE* aae_fopen(const char* path, const char* mode)
{
    return std::fopen(path, mode);
}

static inline int aae_fseek64(FILE* f, int64_t off, int origin)
{
#ifdef _WIN32
    return _fseeki64(f, off, origin);
#else
    return fseeko(f, (off_t)off, origin);
#endif
}

static inline int64_t aae_ftell64(FILE* f)
{
#ifdef _WIN32
    return _ftelli64(f);
#else
    return (int64_t)ftello(f);
#endif
}

size_t getLastFileSize() {
    return filesz;
}

size_t getLastZSize() {
    return uncomp_size;
}

uint32_t getLastZCrc() {
    return last_crc;
}

bool DirectoryExists(const char* dirName) {
    // std::filesystem instead of GetFileAttributesA. The error_code overload
    // does not throw, so a missing or inaccessible path reports false exactly
    // as INVALID_FILE_ATTRIBUTES did.
    if (!dirName) return false;
    std::error_code ec;
    return std::filesystem::is_directory(dirName, ec) && !ec;
}

// These two used to wrap GetModuleFileName themselves, duplicating what
// path_helper.cpp already does. Porting the same job twice would have been a
// mistake, so they now delegate to the single platform primitive there
// (GetModuleFileNameW on Windows, /proc/self/exe on Linux).
//
// Note the names are historical and misleading: they return the EXECUTABLE's
// directory, not the process's current working directory.
std::wstring getCurrentDirectoryW() {
    return getpathU(nullptr, nullptr);
}

std::string getCurrentDirectory() {
    return getpathM(nullptr, nullptr);
}

int getFileSize(FILE* input) {
    fseek(input, 0, SEEK_END);
    int size = ftell(input);
    fseek(input, 0, SEEK_SET);
    return size;
}

uint8_t* loadFile(const std::string& filename) {
    return loadFile(filename.c_str());
}

uint8_t* loadFile(const char* filename) {
    filesz = 0;
    FILE* fd = aae_fopen(filename, "rb");
    if (!fd) {
        LOG_INFO("Failed to open file: %s", filename);
        return nullptr;
    }

    filesz = getFileSize(fd);
    // malloc(0) may return null on some platforms; a zero-length file is valid.
    uint8_t* buf = static_cast<uint8_t*>(malloc(filesz ? filesz : 1));
    if (!buf) {
        fclose(fd);
        LOG_INFO("Memory allocation failed: %zu bytes", filesz);
        filesz = 0;
        return nullptr;
    }
    /* A short read would otherwise leave the tail uninitialized; zero it so
       callers always get deterministic bytes. */
    size_t got = fread(buf, 1, filesz, fd);
    if (got != filesz)
    {
        LOG_INFO("Short read: got %zu of %zu bytes", got, filesz);
        memset(buf + got, 0, filesz - got);
    }
    fclose(fd);
    return buf;
}

bool saveFile(const char* filename, const unsigned char* buf, int size) {
    FILE* fd = aae_fopen(filename, "wb");
    if (!fd) {
        LOG_INFO("Failed to save file: %s", filename);
        return false;
    }
    const size_t want = size > 0 ? (size_t)size : 0;
    const size_t wrote = want ? fwrite(buf, 1, want, fd) : 0;
    const int closed = fclose(fd);
    if (wrote != want) {
        LOG_INFO("Failed to save file %s: wrote %zu of %zu bytes", filename, wrote, want);
        return false;
    }
    if (closed != 0) {
        LOG_INFO("Failed to save file %s: error closing file", filename);
        return false;
    }
    return true;
}

bool fileExistsReadable(const char* filename) {
    FILE* f = aae_fopen(filename, "rb");
    if (!f)
        return false;

    // Optional: Check if file has size, though simple existence is usually enough
    aae_fseek64(f, 0, SEEK_END);
    int64_t file_size = aae_ftell64(f);
    aae_fseek64(f, 0, SEEK_SET);

    fclose(f);
    return (file_size > 0);
}

void replaceExtension(std::string& str, const std::string& rep) {
    size_t pos = str.rfind('.');
    if (pos != std::string::npos)
        str.replace(pos + 1, std::string::npos, rep);
}

std::string removeExtension(const std::string& filename) {
    size_t pos = filename.find_last_of('.');
    if (pos == std::string::npos)
        return filename;
    return filename.substr(0, pos);
}

std::string getBaseName(const std::string& path) {
    size_t pos = path.find_last_of("/\\");
    if (pos == std::string::npos) return path;
    return path.substr(pos + 1);
}

// Reads one file out of a zip. Returns a malloc'd buffer of getLastZSize()
// bytes (the caller free()s it), or nullptr. The archive is opened, read and
// closed on every call (ZipArchive reads only the directory and this one
// entry from disk). The zip's CRC-32 is checked while reading.
unsigned char* loadZip(const char* archname, const char* filename) {
    uncomp_size = 0;
    last_crc = 0;

    ZipArchive zip;
    if (!archname || !zip.open(archname)) {
        // A zip that exists but is damaged used to be reported the same way.
        if (archname && zip.error() != ZipError::OpenFailed)
            LOG_INFO("Zip Archive %s could not be read: %s", archname, zip.errorText().c_str());
        else
            LOG_INFO("Zip Archive %s not found", archname ? archname : "(null)");
        return nullptr;
    }

    // Case-insensitive; '\' and '/' are the same; a bare name also matches an
    // entry inside a folder (miniz matched the full stored path only).
    const ZipEntry* entry = filename ? zip.find(filename) : nullptr;
    if (!entry) {
        LOG_INFO("File %s not found in archive %s", filename ? filename : "(null)", archname);
        return nullptr;
    }

    uncomp_size = static_cast<size_t>(entry->size);
    last_crc = static_cast<uint32_t>(entry->crc);

    // malloc(0) may return null on some platforms; an empty entry is valid.
    unsigned char* buf = (unsigned char*)malloc(uncomp_size ? uncomp_size : 1);
    if (!buf) {
        LOG_INFO("Memory allocation failed");
        uncomp_size = 0;
        last_crc = 0;
        return nullptr;
    }

    std::vector<uint8_t> data;
    if (!zip.read(*entry, data) || data.size() != uncomp_size) {
        LOG_INFO("Zip extraction failed");
        free(buf);
        uncomp_size = 0;
        last_crc = 0;
        return nullptr;
    }
    if (uncomp_size) memcpy(buf, data.data(), uncomp_size);

    // Logging can be verbose, uncomment if needed
    // LOG_INFO("Zip file %s loaded from archive %s", filename, archname);
    return buf;
}

// Adds a NUL-terminated string (terminator included in the stored bytes) to a
// zip, creating the zip if needed. Behavior change from miniz: adding a name
// that already exists in the archive now REPLACES it (miniz refused). The
// archive is rewritten through a temporary file, so a failure leaves the old
// zip untouched.
bool saveZip(const char* archname, const char* filename, const unsigned char* data) {
    ZipError err = ZipError::None;
    if (!archname || !filename || !data ||
        !zipAddFile(archname, filename, data, strlen((const char*)data) + 1, &err)) {
        LOG_INFO("Failed to write to zip archive %s", archname ? archname : "(null)");
        return false;
    }
    return true;
}