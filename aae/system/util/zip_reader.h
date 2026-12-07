// SPDX-License-Identifier: MIT
// -----------------------------------------------------------------------------
// zip_reader.h - small standalone zip reader and writer: Stored and Deflate
// entries, CRC checked, standard library only.
//
// Reading:
//   ZipArchive zip;
//   if (!zip.open("game.zip")) error(zipErrorText(zip.error()));
//   for (const ZipEntry& e : zip.entries()) ...           // every file in the zip
//   const ZipEntry* e = zip.find("prog.bin");             // by name (folder optional)
//   const ZipEntry* e = zip.findCrc(0x1234ABCD);          // by CRC-32
//   std::vector<uint8_t> data;
//   if (!zip.read(*e, data)) error(zipErrorText(zip.error()));
//
// Writing:
//   ZipWriter w;
//   if (!w.open("game.zip", ZipWriteMode::Append)) error(w.errorText());
//   w.add("roms/prog.bin", data.data(), data.size());     // adds or replaces
//   if (!w.close()) error(w.errorText());                 // nothing on disk before this
//   // or, for one file:
//   zipAddFile("game.zip", "readme.txt", bytes, size, &err);
//
// open(path) keeps the file open and reads only what is needed: the file tail
// (end of central directory, Zip64 records) and the central directory at open
// time, then for each read() the entry's 30-byte local header and compressed
// bytes. Call close() (or destroy the object) to release the file; on Windows
// an open archive cannot be replaced or deleted. openMemory() copies a zip
// image instead (max 2 GB); a file opened by path has no whole-archive size
// limit (offsets are 64-bit), but a central directory over 1 GiB is refused
// (TooLarge), and a single entry is limited to 256 MiB uncompressed.
// Every offset and size is checked against the real archive size, and a short
// read is Corrupt. read() can be called for any number of entries. Zip64
// records are read (some tools write them
// even for small files). Not supported, with a reason from error() and a
// sentence naming the method from errorText(): encryption, and compression
// methods other than Stored and Deflate (Deflate64, bzip2, LZMA, ...).
// The functions here are safe to call from several threads at once; one
// ZipArchive or ZipWriter object is not (like any standard container).
// -----------------------------------------------------------------------------
#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

enum class ZipError
{
	None,
	OpenFailed,          // file missing or unreadable
	TooLarge,            // memory image over 2 GB, directory over 1 GiB, or an entry over 256 MB (writing: over the non-Zip64 limits)
	NotZip,              // no end of central directory record
	Corrupt,             // directory or headers inconsistent or truncated
	NoEntry,             // no file in the zip (or none matching)
	Encrypted,           // entry is encrypted
	UnsupportedMethod,   // compressed with something other than Stored or Deflate (zipMethodName says which)
	BadData,             // compressed data is damaged
	CrcMismatch,         // data decoded but its CRC-32 is wrong
	BadName,             // writing: empty, too long, absolute, folder-like or ".." name
	WriteFailed,         // writing: the new zip could not be written or moved into place
};

// "the file is not a zip archive", ... (static text)
const char* zipErrorText(ZipError e);

// "Deflate64", "bzip2", "LZMA", ... for a zip compression method number;
// nullptr for a number with no known name.
const char* zipMethodName(uint16_t method);

struct ZipEntry
{
	std::string name;           // as stored, may include folders ("roms/a.bin")
	uint32_t crc = 0;           // CRC-32 of the uncompressed data
	uint64_t size = 0;          // uncompressed size
	uint64_t compressedSize = 0;
	uint16_t method = 0;        // 0 Stored, 8 Deflate, others unsupported
	bool encrypted = false;     // includes WinZip AES (method 99)
	uint64_t localOffset = 0;   // local header position (internal)
};

class ZipArchive
{
public:
	// A failed open()/openMemory() leaves the archive empty (no entries) and
	// keeps the reason in error()/errorText().
	bool open(const std::filesystem::path& zipPath);     // keeps the file open, reads on demand
	bool openMemory(const uint8_t* data, size_t size);   // copies the image (max 2 GB)
	void close();

	// Files in directory order; folder entries are left out.
	const std::vector<ZipEntry>& entries() const { return entries_; }

	// Case-insensitive, and '\' and '/' count as the same separator in both the
	// query and the stored names. A name with no folder also matches an entry
	// in a folder ("a.bin" finds "roms/a.bin"); an exact full-path match wins.
	const ZipEntry* find(std::string_view name) const;
	const ZipEntry* findCrc(uint32_t crc) const;

	// Decompresses the entry and checks its CRC.
	bool read(const ZipEntry& entry, std::vector<uint8_t>& out);

	// Reason for the last failed open()/read(); None after a success.
	ZipError error() const { return error_; }
	// The same as a sentence, naming the entry and, for UnsupportedMethod, the
	// method: "game.bin is compressed with LZMA (method 14); only Stored and
	// Deflate are supported".
	std::string errorText() const;

private:
	bool parse();
	bool fail(ZipError e, const ZipEntry* entry = nullptr);

	std::vector<uint8_t> image_;   // memory mode (openMemory): the copied zip image
	std::ifstream file_;           // file mode (open): kept open until close()
	uint64_t size_ = 0;            // real size of the archive, memory or file
	std::vector<ZipEntry> entries_;
	ZipError error_ = ZipError::None;
	std::string errorEntry_;     // entry the last error is about ("" = the archive)
	uint16_t errorMethod_ = 0;
};

// Reads the first entry whose name ends (case-insensitive) in one of `extensions`
// (e.g. {".sfc", ".smc"}); if none match, the largest entry. Returns false on any
// error, with the reason in *error and as a sentence (ZipArchive::errorText) in
// *errorText when given.
bool zipReadRom(const std::filesystem::path& zipPath, const std::vector<std::string>& extensions,
                std::vector<uint8_t>& out, std::string* entryName = nullptr, ZipError* error = nullptr,
                std::string* errorText = nullptr);

// Same, but from a zip image already in memory.
bool zipReadRomFromMemory(const uint8_t* data, size_t size, const std::vector<std::string>& extensions,
                          std::vector<uint8_t>& out, std::string* entryName = nullptr, ZipError* error = nullptr,
                          std::string* errorText = nullptr);

// Raw DEFLATE decoder. Output must be exactly outSize bytes.
bool zipInflate(const uint8_t* in, size_t inSize, uint8_t* out, size_t outSize);

uint32_t zipCrc32(const uint8_t* data, size_t size);

// Number of raw stream bytes consumed, including the final block's padding byte.
bool zipInflate(const uint8_t* in, size_t inSize, uint8_t* out, size_t outSize,
                size_t& consumed);

// Pass zero for the first segment and the previous result for subsequent segments.
uint32_t zipCrc32Update(uint32_t previous, const uint8_t* data, size_t size);

// Raw DEFLATE encoder (no zlib header): LZ77 with hash chains, each block
// emitted as the smallest of stored, fixed-Huffman and dynamic-Huffman. `out`
// is replaced. Returns false only when memory runs out.
bool zipDeflate(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out);

// ----------------------------------------------------------------------------
// Writing
// ----------------------------------------------------------------------------
enum class ZipWriteMode { Create, Append };

class ZipWriter
{
public:
	ZipWriter();
	~ZipWriter();
	ZipWriter(const ZipWriter&) = delete;
	ZipWriter& operator=(const ZipWriter&) = delete;

	// Create: start an empty archive (an existing file is replaced at close()).
	// Append: load the existing archive's entries; a missing file is the same as
	// Create. Existing entries are carried over as their raw compressed bytes
	// (any method, encrypted or not) with their method, CRC, sizes, DOS time and
	// names; their comments and most extra fields are dropped (the WinZip AES
	// field is kept). An existing archive that uses Zip64 fields is refused
	// (TooLarge) rather than rewritten wrongly; an invalid one fails with the
	// reader's error and nothing is written.
	bool open(const std::filesystem::path& zipPath, ZipWriteMode mode = ZipWriteMode::Append);

	// Adds one file. A name already present (same rule as ZipArchive::find's exact
	// match: case-insensitive, '\' == '/') is replaced. Names are stored with '/'.
	// New entries are Deflate, or Stored when that is not smaller. Names that are
	// empty, over 65535 bytes, end in a separator, are absolute (leading
	// separator or "C:") or have a ".." component fail with BadName.
	bool add(std::string_view name, const uint8_t* data, size_t size);

	// Writes the archive to "<zip>.tmp<unique>" in the same folder and renames it
	// over the target; the temporary file is removed on any failure, so a failed
	// write never damages an existing zip. Nothing on disk changes before this,
	// and a ZipWriter destroyed without close() writes nothing. No Zip64: more
	// than 65535 entries, an entry or the archive over 0xFFFFFFFE bytes fails
	// with TooLarge.
	bool close();

	ZipError error() const;
	std::string errorText() const;

private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

// One call: add or replace one file, creating the zip if needed.
bool zipAddFile(const std::filesystem::path& zipPath, std::string_view name,
                const uint8_t* data, size_t size, ZipError* error = nullptr);
