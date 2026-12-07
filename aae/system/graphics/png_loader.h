// SPDX-License-Identifier: MIT
#ifndef PNG_LOADER_H
#define PNG_LOADER_H

#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <vector>

namespace png_loader {

using byte = unsigned char;

enum Channels {
    keep_channels = 0,
    gray = 1,
    gray_alpha = 2,
    rgb = 3,
    rgba = 4
};

// Outputs are optional and are set only on success. source_channels describes
// the expanded source, including palette colors and tRNS transparency.
// Pixels are tightly packed, top row first, with straight alpha. Free the
// result with image_free. On failure the result is null and failure_reason()
// (thread-local) says why.
byte* load(const char* filename, int* width, int* height, int* source_channels,
           int desired_channels = keep_channels) noexcept;
// Uses a wide-character open on Windows, so non-ASCII paths work.
byte* load(const std::filesystem::path& filename, int* width, int* height,
           int* source_channels, int desired_channels = keep_channels) noexcept;
byte* load_from_file(std::FILE* file, int* width, int* height, int* source_channels,
                     int desired_channels = keep_channels) noexcept;
byte* load_from_memory(const byte* data, int length, int* width, int* height,
                       int* source_channels, int desired_channels = keep_channels) noexcept;

// Writes 8-bit gray, gray-alpha, RGB, or RGBA pixels. A zero stride means
// tightly packed rows. Pass bottom_up=true for OpenGL framebuffer readback.
// The file is written only after the whole image is encoded; if writing it
// fails, the partial file is removed.
bool write_png(const std::filesystem::path& filename, int width, int height,
               int channels, const void* pixels, std::size_t stride_bytes = 0,
               bool bottom_up = false) noexcept;

// Same encoder, into memory. `out` is replaced (left empty on failure).
bool write_png_to_memory(std::vector<unsigned char>& out, int width, int height,
                         int channels, const void* pixels, std::size_t stride_bytes = 0,
                         bool bottom_up = false) noexcept;

void image_free(void* pixels) noexcept;
// Text of the last failure on the calling thread, or null.
const char* failure_reason() noexcept;

// Process-wide (stb_image's default behavior): applies to every subsequent
// load on every thread. Writing is never affected.
void set_flip_vertically_on_load(int flip) noexcept;

} // namespace png_loader

#endif
