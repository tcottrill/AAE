// SPDX-License-Identifier: MIT
#ifndef JPEG_LOADER_H
#define JPEG_LOADER_H

#include <cstdio>
#include <filesystem>

// JPEG decoder (decode only): baseline, extended sequential and progressive
// Huffman, 8-bit, 1/3/4 components. Arithmetic, lossless and hierarchical
// modes are rejected. EXIF orientation is not applied. 4-component files are
// treated as CMYK or YCCK according to the Adobe APP14 marker.
//
// Limits: at most 32768 pixels per axis; at most 256 MiB of decoded output and
// 256 MiB of working planes (progressive files need three times the sample
// bytes); a sequential frame may scan each component once, and a progressive
// frame may visit at most 64 times its block count over all scans.
//
// Robustness: if the headers were complete, truncated or damaged entropy data
// still returns an image (blocks that were never decoded are mid-gray;
// progressive files show what was decoded so far).
namespace jpeg_loader {

using byte = unsigned char;

enum Channels {
    keep_channels = 0,
    gray = 1,
    gray_alpha = 2,
    rgb = 3,
    rgba = 4
};

// Returns tightly packed 8-bit pixels, top row first by default. Added alpha
// is opaque.
// Source channels is 1 for grayscale and 3 for color, regardless of requested
// channels. Output pointers are optional and are written only on success.
// Release pixels with image_free.
// The const char* overloads use the platform's narrow fopen (the ANSI code
// page on Windows); use the std::filesystem::path overloads for Unicode names.
byte* load(const char* filename, int* width, int* height, int* source_channels,
           int desired_channels = keep_channels) noexcept;
byte* load(const std::filesystem::path& filename, int* width, int* height,
           int* source_channels, int desired_channels = keep_channels) noexcept;
// Starts at the current position and leaves the stream after EOI on success;
// if the data has no EOI, the stream is left where decoding stopped. The FILE*
// must be open in binary mode. A non-seekable stream works but is read byte
// by byte.
byte* load_from_file(std::FILE* file, int* width, int* height, int* source_channels,
                     int desired_channels = keep_channels) noexcept;
byte* load_from_memory(const byte* data, int length, int* width, int* height,
                       int* source_channels, int desired_channels = keep_channels) noexcept;

// Reads metadata without decoding pixels. The FILE* overload restores the
// original position and requires a seekable stream.
bool info(const char* filename, int* width, int* height, int* source_channels) noexcept;
bool info(const std::filesystem::path& filename, int* width, int* height,
          int* source_channels) noexcept;
bool info_from_file(std::FILE* file, int* width, int* height, int* source_channels) noexcept;
bool info_from_memory(const byte* data, int length, int* width, int* height,
                      int* source_channels) noexcept;

void image_free(void* pixels) noexcept;
// Null after a successful load or info call. Error state is thread-local.
const char* failure_reason() noexcept;
// Process-wide. Each load reads the setting once before decoding.
void set_flip_vertically_on_load(int flip) noexcept;

} // namespace jpeg_loader

#endif
