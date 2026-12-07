// SPDX-License-Identifier: MIT
#include "png_loader.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <system_error>
#include <vector>
#include "zip_reader.h"

namespace png_loader {
namespace {

constexpr std::size_t max_bytes = 256u * 1024u * 1024u;
constexpr std::uint32_t max_dimension = 32768;
constexpr byte signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
thread_local const char* last_error = nullptr;
// Process-wide like stb_image's flag; each load reads it once.
std::atomic<bool> flip_vertically{false};

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
struct Reader {
    std::FILE* file = nullptr;
    const byte* data = nullptr;
    std::size_t remaining = 0;
    std::size_t consumed = 0;

    void read(byte* dest, std::size_t size)
    {
        if (size > max_bytes - consumed)
            throw "PNG input exceeds size limit";
        if (file) {
            if (std::fread(dest, 1, size, file) != size)
                throw "Truncated PNG or file read error";
        } else {
            if (size > remaining)
                throw "Truncated PNG";
            std::memcpy(dest, data, size);
            data += size;
            remaining -= size;
        }
        consumed += size;
    }

    // Memory input only: the next `size` bytes, without copying.
    const byte* view(std::size_t size)
    {
        if (size > max_bytes - consumed)
            throw "PNG input exceeds size limit";
        if (size > remaining)
            throw "Truncated PNG";
        const byte* result = data;
        data += size;
        remaining -= size;
        consumed += size;
        return result;
    }
};

std::uint32_t read_be(const byte* data, int count)
{
    std::uint32_t value = 0;
    for (int i = 0; i < count; ++i)
        value = (value << 8) | data[i];
    return value;
}

// Adler-32, eight bytes per step so the running sums do not form one long
// dependency chain. Batches of 5552 keep the 32-bit accumulators from overflowing.
std::uint32_t adler_update(std::uint32_t checksum, const byte* data, std::size_t size)
{
    constexpr std::uint32_t modulus = 65521;
    std::uint32_t a = checksum & 0xffff;
    std::uint32_t b = checksum >> 16;
    while (size) {
        std::size_t count = std::min<std::size_t>(size, 5552);
        size -= count;
        while (count >= 8) {
            const std::uint32_t d0 = data[0], d1 = data[1], d2 = data[2], d3 = data[3];
            const std::uint32_t d4 = data[4], d5 = data[5], d6 = data[6], d7 = data[7];
            b += 8 * a + 8 * d0 + 7 * d1 + 6 * d2 + 5 * d3 + 4 * d4 + 3 * d5 + 2 * d6 + d7;
            a += d0 + d1 + d2 + d3 + d4 + d5 + d6 + d7;
            data += 8;
            count -= 8;
        }
        while (count--) {
            a += *data++;
            b += a;
        }
        a %= modulus;
        b %= modulus;
    }
    return (b << 16) | a;
}

void inflate_png(const byte* compressed, std::size_t compressed_size, byte* raw,
                 std::size_t raw_size)
{
    if (compressed_size < 6)
        throw "Truncated PNG compression stream";
    const unsigned cmf = compressed[0];
    const unsigned flags = compressed[1];
    if ((cmf & 15) != 8 || (cmf >> 4) > 7 ||
        ((cmf << 8) | flags) % 31 != 0 || (flags & 32))
        throw "Invalid PNG compression header";

    std::size_t consumed = 0;
    const byte* deflate = compressed + 2;
    if (!zipInflate(deflate, compressed_size - 6, raw, raw_size, consumed))
        throw "Invalid PNG deflate stream or scanline length";
    if (adler_update(1, raw, raw_size) != read_be(deflate + consumed, 4))
        throw "PNG Adler-32 mismatch";
}

// ---------------------------------------------------------------------------
// Chunk parsing
// ---------------------------------------------------------------------------
struct Image {
    unsigned width = 0;
    unsigned height = 0;
    unsigned depth = 0;
    unsigned type = 0;
    unsigned samples = 0;
    bool interlaced = false;
    unsigned palette_size = 0;
    // Entries past the PLTE chunk read as opaque black.
    std::array<std::array<byte, 4>, 256> palette;
    bool transparent = false;
    std::array<unsigned, 3> key{};

    Image()
    {
        for (auto& entry : palette)
            entry = {0, 0, 0, 255};
    }

    int channels() const
    {
        const bool color = type == 2 || type == 3 || type == 6;
        const bool alpha = type == 4 || type == 6 || transparent;
        return (color ? 3 : 1) + (alpha ? 1 : 0);
    }

    // Compressed data: one IDAT from a memory buffer is used in place; several
    // IDATs (or any from a FILE*) are concatenated into `copy`.
    void add_view(const byte* data, std::size_t size)
    {
        if (!use_copy && !view_data) {
            view_data = data;
            view_size = size;
            return;
        }
        if (!use_copy) {
            copy.assign(view_data, view_data + view_size);
            use_copy = true;
        }
        copy.insert(copy.end(), data, data + size);
    }

    void add_copy(const byte* data, std::size_t size)
    {
        if (!use_copy) {
            if (view_data)
                copy.assign(view_data, view_data + view_size);
            use_copy = true;
        }
        copy.insert(copy.end(), data, data + size);
    }

    const byte* compressed_data() const { return use_copy ? copy.data() : view_data; }
    std::size_t compressed_size() const { return use_copy ? copy.size() : view_size; }

private:
    const byte* view_data = nullptr;
    std::size_t view_size = 0;
    bool use_copy = false;
    std::vector<byte> copy;
};

void read_header(Image& image, const byte* data)
{
    image.width = read_be(data, 4);
    image.height = read_be(data + 4, 4);
    image.depth = data[8];
    image.type = data[9];
    image.interlaced = data[12] == 1;
    if (!image.width || !image.height || image.width > max_dimension ||
        image.height > max_dimension)
        throw "PNG dimensions exceed supported range";

    const bool regular_depth = image.depth == 8 || image.depth == 16;
    const bool packed_depth = image.depth == 1 || image.depth == 2 || image.depth == 4;
    switch (image.type) {
    case 0: image.samples = 1; if (regular_depth || packed_depth) break; throw "Invalid grayscale depth";
    case 2: image.samples = 3; if (regular_depth) break; throw "Invalid RGB depth";
    case 3: image.samples = 1; if (image.depth == 8 || packed_depth) break; throw "Invalid palette depth";
    case 4: image.samples = 2; if (regular_depth) break; throw "Invalid gray-alpha depth";
    case 6: image.samples = 4; if (regular_depth) break; throw "Invalid RGBA depth";
    default: throw "Unknown PNG color type";
    }
    if (data[10] != 0 || data[11] != 0 || data[12] > 1)
        throw "Unsupported PNG encoding";
}

void read_transparency(Image& image, const byte* data, unsigned size)
{
    if (image.transparent)
        throw "Duplicate tRNS chunk";
    switch (image.type) {
    case 3:
        if (!size || size > image.palette_size)
            throw "Invalid palette transparency";
        for (unsigned i = 0; i < size; ++i)
            image.palette[i][3] = data[i];
        break;
    case 0:
    case 2: {
        if (size != image.samples * 2)
            throw "Invalid transparency key";
        // A key outside the sample range is masked to the bit depth.
        const unsigned mask = (1u << image.depth) - 1;
        for (unsigned i = 0; i < image.samples; ++i)
            image.key[i] = read_be(data + i * 2, 2) & mask;
        break;
    }
    default:
        throw "Unexpected tRNS chunk";
    }
    image.transparent = true;
}

Image read_png(Reader& input)
{
    byte header[8];
    input.read(header, sizeof header);
    if (std::memcmp(header, signature, sizeof signature) != 0)
        throw "Input is not a PNG";

    Image image;
    bool seen_header = false;
    bool seen_data = false;
    bool closed_data = false;
    std::array<byte, 8192> buffer;
    for (;;) {
        input.read(header, sizeof header);
        const std::size_t size = read_be(header, 4);
        const auto* type = header + 4;
        const bool ihdr = std::memcmp(type, "IHDR", 4) == 0;
        const bool plte = std::memcmp(type, "PLTE", 4) == 0;
        const bool trns = std::memcmp(type, "tRNS", 4) == 0;
        const bool idat = std::memcmp(type, "IDAT", 4) == 0;
        const bool iend = std::memcmp(type, "IEND", 4) == 0;
        const bool critical = (type[0] & 32) == 0;
        if (size > max_bytes - input.consumed)
            throw "PNG chunk exceeds input size limit";
        if (!seen_header && !ihdr)
            throw "Missing PNG header";
        if (ihdr && (seen_header || size != 13))
            throw "Invalid IHDR chunk";
        // A PLTE chunk in a grayscale or gray+alpha image is ignored.
        const bool palette_chunk = plte && image.type != 0 && image.type != 4;
        if (palette_chunk && (seen_data || image.palette_size || image.transparent ||
                              !size || size > 768 || size % 3))
            throw "Invalid PLTE chunk";
        if (idat && (closed_data || (image.type == 3 && !image.palette_size)))
            throw "Unexpected IDAT chunk";
        if (iend && (!seen_data || size))
            throw "Invalid IEND chunk";
        if (!ihdr && !plte && !trns && !idat && !iend && critical)
            throw "Unknown critical PNG chunk";

        auto crc = zipCrc32Update(0, type, 4);
        const byte* payload = buffer.data();
        if (!input.file) {
            payload = input.view(size);
            crc = zipCrc32Update(crc, payload, size);
            if (idat)
                image.add_view(payload, size);
        } else {
            std::size_t unread = size;
            while (unread) {
                const std::size_t count = std::min<std::size_t>(unread, buffer.size());
                input.read(buffer.data(), count);
                crc = zipCrc32Update(crc, buffer.data(), count);
                if (idat)
                    image.add_copy(buffer.data(), count);
                unread -= count;
            }
        }
        byte checksum[4];
        input.read(checksum, sizeof checksum);
        if (crc != read_be(checksum, 4)) {
            if (critical)
                throw "PNG chunk CRC mismatch";
            continue; // An ancillary chunk with a bad CRC is ignored as if absent.
        }

        if (ihdr) {
            read_header(image, payload);
            seen_header = true;
        } else if (palette_chunk) {
            image.palette_size = static_cast<unsigned>(size / 3);
            for (unsigned i = 0; i < image.palette_size; ++i)
                image.palette[i] = {payload[i * 3], payload[i * 3 + 1], payload[i * 3 + 2], 255};
        } else if (trns) {
            if (seen_data || size > 256)
                throw "Invalid tRNS chunk";
            read_transparency(image, payload, static_cast<unsigned>(size));
        } else if (iend) {
            return image;
        }
        if (idat)
            seen_data = true;
        else if (seen_data)
            closed_data = true;
    }
}

// ---------------------------------------------------------------------------
// Scanline unfiltering
// ---------------------------------------------------------------------------
struct Pass {
    unsigned x, y, dx, dy;
};

constexpr Pass passes[] = {
    {0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
    {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}, {0, 0, 1, 1}
};

unsigned pass_size(unsigned full, unsigned start, unsigned stride)
{
    return full > start ? (full - start + stride - 1) / stride : 0;
}

// Paeth predictor (a = left, b = up, c = upper left).
inline int paeth(int a, int b, int c)
{
    int pa = b - c;
    int pb = a - c;
    int pc = pa + pb;
    pa = pa < 0 ? -pa : pa;
    pb = pb < 0 ? -pb : pb;
    pc = pc < 0 ? -pc : pc;
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

// One tight loop per filter type; `prev` is a row of zeros for the first row,
// which makes every filter's edge case fall out of the general loop.
template <unsigned BPP>
void unfilter_bpp(unsigned filter, byte* row, const byte* prev, std::size_t n)
{
    const std::size_t head = n < BPP ? n : BPP;
    switch (filter) {
    case 1:
        for (std::size_t i = BPP; i < n; ++i)
            row[i] = static_cast<byte>(row[i] + row[i - BPP]);
        break;
    case 2:
        for (std::size_t i = 0; i < n; ++i)
            row[i] = static_cast<byte>(row[i] + prev[i]);
        break;
    case 3:
        for (std::size_t i = 0; i < head; ++i)
            row[i] = static_cast<byte>(row[i] + (prev[i] >> 1));
        for (std::size_t i = BPP; i < n; ++i)
            row[i] = static_cast<byte>(row[i] + ((row[i - BPP] + prev[i]) >> 1));
        break;
    case 4:
        for (std::size_t i = 0; i < head; ++i)
            row[i] = static_cast<byte>(row[i] + prev[i]);
        for (std::size_t i = BPP; i < n; ++i)
            row[i] = static_cast<byte>(row[i] + paeth(row[i - BPP], prev[i], prev[i - BPP]));
        break;
    default:
        break;
    }
}

void unfilter(unsigned filter, byte* row, const byte* prev, std::size_t n, unsigned bpp)
{
    if (filter == 0)
        return;
    if (filter > 4)
        throw "Invalid PNG scanline filter";
    switch (bpp) {
    case 1: unfilter_bpp<1>(filter, row, prev, n); break;
    case 2: unfilter_bpp<2>(filter, row, prev, n); break;
    case 3: unfilter_bpp<3>(filter, row, prev, n); break;
    case 4: unfilter_bpp<4>(filter, row, prev, n); break;
    case 6: unfilter_bpp<6>(filter, row, prev, n); break;
    default: unfilter_bpp<8>(filter, row, prev, n); break;
    }
}

// ---------------------------------------------------------------------------
// Pixel conversion
// ---------------------------------------------------------------------------
using Rgba = std::array<byte, 4>;

inline byte gray_of(const byte* p)
{
    return static_cast<byte>((77u * p[0] + 150u * p[1] + 29u * p[2]) >> 8);
}

// RGBA pixel to 1-4 output channels.
inline void pack_pixel(const byte* p, byte* out, int channels)
{
    switch (channels) {
    case 4: out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; out[3] = p[3]; break;
    case 3: out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; break;
    case 2: out[0] = gray_of(p); out[1] = p[3]; break;
    default: out[0] = gray_of(p); break;
    }
}

void unpack_indices(const byte* row, unsigned count, unsigned depth, byte* index)
{
    switch (depth) {
    case 1:
        for (unsigned i = 0; i < count; ++i)
            index[i] = static_cast<byte>((row[i >> 3] >> (7 - (i & 7))) & 1);
        break;
    case 2:
        for (unsigned i = 0; i < count; ++i)
            index[i] = static_cast<byte>((row[i >> 2] >> (6 - 2 * (i & 3))) & 3);
        break;
    case 4:
        for (unsigned i = 0; i < count; ++i)
            index[i] = static_cast<byte>((row[i >> 1] >> (4 - 4 * (i & 1))) & 15);
        break;
    default:
        std::memcpy(index, row, count);
        break;
    }
}

struct Converter {
    const Image* image = nullptr;
    int channels = 0;
    // Palette images and grayscale up to 8 bits are "indexed": the sample value
    // selects an RGBA entry (rgba) and its packed output form (packed).
    bool indexed = false;
    // 16-bit RGB/RGBA to gray: convert at 16-bit precision, then take the high
    // byte (what stb_image does).
    bool gray16 = false;
    std::array<Rgba, 256> rgba;
    std::array<Rgba, 256> packed;
};

void make_converter(Converter& c, const Image& image, int channels)
{
    c.image = &image;
    c.channels = channels;
    c.indexed = image.type == 3 || (image.type == 0 && image.depth <= 8);
    c.gray16 = channels <= 2 && image.depth == 16 && (image.type == 2 || image.type == 6);
    if (!c.indexed)
        return;
    if (image.type == 3) {
        c.rgba = image.palette;
    } else {
        const unsigned max = (1u << image.depth) - 1;
        for (unsigned v = 0; v < 256; ++v) {
            const auto g = static_cast<byte>(std::min(v, max) * 255 / max);
            const bool clear = image.transparent && v == image.key[0];
            c.rgba[v] = {g, g, g, static_cast<byte>(clear ? 0 : 255)};
        }
    }
    for (unsigned v = 0; v < 256; ++v) {
        c.packed[v] = {0, 0, 0, 0};
        pack_pixel(c.rgba[v].data(), c.packed[v].data(), channels);
    }
}

// Indexed image to output pixels, one row, consecutive pixels.
void convert_indexed(const Converter& c, const byte* row, unsigned count, byte* out,
                     byte* scratch)
{
    const byte* index = row;
    if (c.image->depth < 8) {
        unpack_indices(row, count, c.image->depth, scratch);
        index = scratch;
    }
    const auto* table = c.packed.data();
    switch (c.channels) {
    case 1:
        for (unsigned i = 0; i < count; ++i)
            out[i] = table[index[i]][0];
        break;
    case 2:
        for (unsigned i = 0; i < count; ++i, out += 2)
            std::memcpy(out, table[index[i]].data(), 2);
        break;
    case 3:
        for (unsigned i = 0; i < count; ++i, out += 3)
            std::memcpy(out, table[index[i]].data(), 3);
        break;
    default:
        for (unsigned i = 0; i < count; ++i, out += 4)
            std::memcpy(out, table[index[i]].data(), 4);
        break;
    }
}

// 8-bit gray, gray+alpha, RGB or RGBA without a tRNS key, straight to the output.
void convert_direct8(unsigned type, const byte* src, unsigned count, byte* out, int channels)
{
    switch (type) {
    case 6:
        switch (channels) {
        case 4: std::memcpy(out, src, static_cast<std::size_t>(count) * 4); break;
        case 3:
            for (unsigned i = 0; i < count; ++i, src += 4, out += 3)
                std::memcpy(out, src, 3);
            break;
        case 2:
            for (unsigned i = 0; i < count; ++i, src += 4, out += 2) {
                out[0] = gray_of(src);
                out[1] = src[3];
            }
            break;
        default:
            for (unsigned i = 0; i < count; ++i, src += 4)
                out[i] = gray_of(src);
            break;
        }
        break;
    case 2:
        switch (channels) {
        case 3: std::memcpy(out, src, static_cast<std::size_t>(count) * 3); break;
        case 4:
            for (unsigned i = 0; i < count; ++i, src += 3, out += 4) {
                std::memcpy(out, src, 3);
                out[3] = 255;
            }
            break;
        case 2:
            for (unsigned i = 0; i < count; ++i, src += 3, out += 2) {
                out[0] = gray_of(src);
                out[1] = 255;
            }
            break;
        default:
            for (unsigned i = 0; i < count; ++i, src += 3)
                out[i] = gray_of(src);
            break;
        }
        break;
    case 4:
        switch (channels) {
        case 2: std::memcpy(out, src, static_cast<std::size_t>(count) * 2); break;
        case 1:
            for (unsigned i = 0; i < count; ++i)
                out[i] = src[i * 2];
            break;
        case 3:
            for (unsigned i = 0; i < count; ++i, out += 3)
                out[0] = out[1] = out[2] = src[i * 2];
            break;
        default:
            for (unsigned i = 0; i < count; ++i, out += 4) {
                out[0] = out[1] = out[2] = src[i * 2];
                out[3] = src[i * 2 + 1];
            }
            break;
        }
        break;
    default: // type 0
        switch (channels) {
        case 1: std::memcpy(out, src, count); break;
        case 2:
            for (unsigned i = 0; i < count; ++i, out += 2) {
                out[0] = src[i];
                out[1] = 255;
            }
            break;
        case 3:
            for (unsigned i = 0; i < count; ++i, out += 3)
                out[0] = out[1] = out[2] = src[i];
            break;
        default:
            for (unsigned i = 0; i < count; ++i, out += 4) {
                out[0] = out[1] = out[2] = src[i];
                out[3] = 255;
            }
            break;
        }
        break;
    }
}

// Any source row to RGBA8 (the generic path: 16-bit, tRNS keys, Adam7 passes).
void expand_row(const Converter& c, const byte* row, unsigned count, byte* rgba,
                byte* scratch)
{
    const Image& image = *c.image;
    const bool clear_key = image.transparent;
    if (c.indexed) {
        const byte* index = row;
        if (image.depth < 8) {
            unpack_indices(row, count, image.depth, scratch);
            index = scratch;
        }
        for (unsigned i = 0; i < count; ++i)
            std::memcpy(rgba + i * 4, c.rgba[index[i]].data(), 4);
        return;
    }
    const bool wide = image.depth == 16;
    switch (image.type) {
    case 0: // 16-bit gray
        for (unsigned i = 0; i < count; ++i, rgba += 4) {
            const byte* s = row + i * 2;
            rgba[0] = rgba[1] = rgba[2] = s[0];
            rgba[3] = (clear_key && read_be(s, 2) == image.key[0]) ? 0 : 255;
        }
        break;
    case 2:
        for (unsigned i = 0; i < count; ++i, rgba += 4) {
            if (!wide) {
                const byte* s = row + i * 3;
                rgba[0] = s[0];
                rgba[1] = s[1];
                rgba[2] = s[2];
                rgba[3] = (clear_key && s[0] == image.key[0] && s[1] == image.key[1] &&
                           s[2] == image.key[2]) ? 0 : 255;
            } else {
                const byte* s = row + i * 6;
                const std::uint32_t r = read_be(s, 2), g = read_be(s + 2, 2), b = read_be(s + 4, 2);
                if (c.gray16)
                    rgba[0] = rgba[1] = rgba[2] = static_cast<byte>(((77 * r + 150 * g + 29 * b) >> 8) >> 8);
                else {
                    rgba[0] = s[0];
                    rgba[1] = s[2];
                    rgba[2] = s[4];
                }
                rgba[3] = (clear_key && r == image.key[0] && g == image.key[1] &&
                           b == image.key[2]) ? 0 : 255;
            }
        }
        break;
    case 4:
        for (unsigned i = 0; i < count; ++i, rgba += 4) {
            const byte* s = row + i * (wide ? 4 : 2);
            rgba[0] = rgba[1] = rgba[2] = s[0];
            rgba[3] = s[wide ? 2 : 1];
        }
        break;
    default: // 6
        for (unsigned i = 0; i < count; ++i, rgba += 4) {
            if (!wide) {
                std::memcpy(rgba, row + i * 4, 4);
            } else {
                const byte* s = row + i * 8;
                if (c.gray16) {
                    const std::uint32_t r = read_be(s, 2), g = read_be(s + 2, 2), b = read_be(s + 4, 2);
                    rgba[0] = rgba[1] = rgba[2] = static_cast<byte>(((77 * r + 150 * g + 29 * b) >> 8) >> 8);
                } else {
                    rgba[0] = s[0];
                    rgba[1] = s[2];
                    rgba[2] = s[4];
                }
                rgba[3] = s[6];
            }
        }
        break;
    }
}

using PixelBuffer = std::unique_ptr<byte, decltype(&std::free)>;

PixelBuffer decode(const Image& image, int channels)
{
    const bool flip = flip_vertically.load(std::memory_order_relaxed);
    const auto pixel_count = static_cast<std::uint64_t>(image.width) * image.height;
    if (pixel_count * static_cast<unsigned>(channels) > max_bytes)
        throw "PNG output exceeds size limit";

    const unsigned bits_per_pixel = image.depth * image.samples;
    const unsigned filter_stride = (bits_per_pixel + 7) / 8;
    const int begin = image.interlaced ? 0 : 7;
    const int end = image.interlaced ? 7 : 8;

    std::uint64_t raw_size = 0;
    for (int p = begin; p < end; ++p) {
        const auto& pass = passes[p];
        const auto width = pass_size(image.width, pass.x, pass.dx);
        const auto height = pass_size(image.height, pass.y, pass.dy);
        if (width != 0)
            raw_size += static_cast<std::uint64_t>((width * bits_per_pixel + 7) / 8 + 1) * height;
    }
    if (raw_size > max_bytes || image.compressed_size() == 0)
        throw "PNG scanline data missing or exceeds size limit";
    // Deflate cannot expand by more than 1032:1 (plus a little for the header).
    if (raw_size > static_cast<std::uint64_t>(image.compressed_size()) * 1032 + 1024)
        throw "PNG scanline data is larger than its compressed stream can hold";

    std::unique_ptr<byte[]> raw(new byte[static_cast<std::size_t>(raw_size)]);
    inflate_png(image.compressed_data(), image.compressed_size(), raw.get(),
                static_cast<std::size_t>(raw_size));

    const auto output_size = static_cast<std::size_t>(pixel_count * static_cast<unsigned>(channels));
    PixelBuffer pixels(static_cast<byte*>(std::malloc(output_size)), &std::free);
    if (!pixels)
        throw "Out of memory";

    Converter converter;
    make_converter(converter, image, channels);
    const std::size_t max_row = (static_cast<std::size_t>(image.width) * bits_per_pixel + 7) / 8;
    const std::vector<byte> zero_row(max_row, 0);
    std::vector<byte> scratch(static_cast<std::size_t>(image.width) * 5);
    byte* index_scratch = scratch.data();
    byte* rgba_scratch = scratch.data() + image.width;
    const bool direct8 = image.depth == 8 && !image.transparent && image.type != 3;
    const std::size_t row_stride_out = static_cast<std::size_t>(image.width) * static_cast<unsigned>(channels);

    byte* cursor = raw.get();
    for (int p = begin; p < end; ++p) {
        const auto& pass = passes[p];
        const auto width = pass_size(image.width, pass.x, pass.dx);
        const auto height = pass_size(image.height, pass.y, pass.dy);
        if (!width || !height)
            continue;
        const std::size_t row_size = (static_cast<std::size_t>(width) * bits_per_pixel + 7) / 8;
        const byte* previous = zero_row.data();
        for (unsigned y = 0; y < height; ++y) {
            const unsigned filter = *cursor++;
            byte* row = cursor;
            cursor += row_size;
            unfilter(filter, row, previous, row_size, filter_stride);
            previous = row;

            const auto y_in_image = pass.y + y * pass.dy;
            const auto y_out = flip ? image.height - 1 - y_in_image : y_in_image;
            byte* output_row = pixels.get() + static_cast<std::size_t>(y_out) * row_stride_out;
            if (!image.interlaced) {
                if (direct8)
                    convert_direct8(image.type, row, width, output_row, channels);
                else if (converter.indexed)
                    convert_indexed(converter, row, width, output_row, index_scratch);
                else {
                    expand_row(converter, row, width, rgba_scratch, index_scratch);
                    const byte* src = rgba_scratch;
                    byte* out = output_row;
                    for (unsigned x = 0; x < width; ++x, src += 4, out += channels)
                        pack_pixel(src, out, channels);
                }
            } else {
                expand_row(converter, row, width, rgba_scratch, index_scratch);
                const byte* src = rgba_scratch;
                for (unsigned x = 0; x < width; ++x, src += 4)
                    pack_pixel(src, output_row + static_cast<std::size_t>(pass.x + x * pass.dx) * static_cast<unsigned>(channels),
                               channels);
            }
        }
    }
    return pixels;
}

byte* load_input(Reader input, int* width, int* height, int* source_channels,
                 int desired_channels) noexcept
{
    if (desired_channels < 0 || desired_channels > 4) {
        last_error = "Desired channel count must be between 0 and 4";
        return nullptr;
    }
    try {
        const auto image = read_png(input);
        const int channels = image.channels();
        auto pixels = decode(image, desired_channels ? desired_channels : channels);
        if (width)
            *width = static_cast<int>(image.width);
        if (height)
            *height = static_cast<int>(image.height);
        if (source_channels)
            *source_channels = channels;
        last_error = nullptr;
        return pixels.release();
    } catch (const char* message) {
        last_error = message;
    } catch (const std::bad_alloc&) {
        last_error = "Out of memory";
    } catch (...) {
        last_error = "PNG load failed";
    }
    return nullptr;
}

std::FILE* open_path(const std::filesystem::path& path, bool write)
{
    std::FILE* file = nullptr;
#if defined(_MSC_VER)
    ::_wfopen_s(&file, path.c_str(), write ? L"wb" : L"rb");
#elif defined(_WIN32)
    file = ::_wfopen(path.c_str(), write ? L"wb" : L"rb");
#else
    file = std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
    return file;
}

// ---------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------
void store_be(byte* out, std::uint32_t value)
{
    for (int i = 3; i >= 0; --i) {
        out[i] = static_cast<byte>(value);
        value >>= 8;
    }
}

void put_be(std::vector<byte>& out, std::uint32_t value)
{
    byte tmp[4];
    store_be(tmp, value);
    out.insert(out.end(), tmp, tmp + 4);
}

// Starts a chunk (length, type); returns where the type begins for end_chunk.
std::size_t begin_chunk(std::vector<byte>& out, const char (&type)[5], std::size_t length)
{
    if (length > 0x7fffffffu)
        throw "Encoded PNG chunk is too large";
    put_be(out, static_cast<std::uint32_t>(length));
    const std::size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    return start;
}

void end_chunk(std::vector<byte>& out, std::size_t start)
{
    put_be(out, zipCrc32Update(0, out.data() + start, out.size() - start));
}

std::size_t filter_cost(const byte* data, std::size_t n)
{
    std::size_t sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned v = data[i];
        sum += v < 128 ? v : 256 - v; // |signed byte|
    }
    return sum;
}

void apply_filter(unsigned type, const byte* cur, const byte* prev, std::size_t n,
                  std::size_t bpp, byte* out)
{
    const std::size_t head = n < bpp ? n : bpp;
    switch (type) {
    case 1:
        for (std::size_t i = 0; i < head; ++i)
            out[i] = cur[i];
        for (std::size_t i = bpp; i < n; ++i)
            out[i] = static_cast<byte>(cur[i] - cur[i - bpp]);
        break;
    case 2:
        for (std::size_t i = 0; i < n; ++i)
            out[i] = static_cast<byte>(cur[i] - prev[i]);
        break;
    case 3:
        for (std::size_t i = 0; i < head; ++i)
            out[i] = static_cast<byte>(cur[i] - (prev[i] >> 1));
        for (std::size_t i = bpp; i < n; ++i)
            out[i] = static_cast<byte>(cur[i] - ((cur[i - bpp] + prev[i]) >> 1));
        break;
    default:
        for (std::size_t i = 0; i < head; ++i)
            out[i] = static_cast<byte>(cur[i] - prev[i]);
        for (std::size_t i = bpp; i < n; ++i)
            out[i] = static_cast<byte>(cur[i] - paeth(cur[i - bpp], prev[i], prev[i - bpp]));
        break;
    }
}

void encode(std::vector<byte>& out, int width, int height, int channels, const byte* pixels,
            std::size_t stride, bool bottom_up)
{
    constexpr byte color_types[] = {0, 4, 2, 6};
    const std::size_t row_bytes = static_cast<std::size_t>(width) * static_cast<unsigned>(channels);
    const std::size_t bpp = static_cast<unsigned>(channels);

    // Filter every scanline, choosing per row the filter whose output has the
    // smallest sum of absolute values (bytes as signed): the libpng/stb heuristic.
    std::vector<byte> filtered((row_bytes + 1) * static_cast<std::size_t>(height));
    const std::vector<byte> zero_row(row_bytes, 0);
    std::vector<byte> candidate(row_bytes);
    const byte* previous = zero_row.data();
    for (int y = 0; y < height; ++y) {
        const std::size_t source_y = static_cast<std::size_t>(bottom_up ? height - 1 - y : y);
        const byte* row = pixels + source_y * stride;
        byte* dest = filtered.data() + (row_bytes + 1) * static_cast<std::size_t>(y);
        dest[0] = 0;
        std::memcpy(dest + 1, row, row_bytes);
        std::size_t best = filter_cost(dest + 1, row_bytes);
        for (unsigned type = 1; type <= 4; ++type) {
            apply_filter(type, row, previous, row_bytes, bpp, candidate.data());
            const std::size_t cost = filter_cost(candidate.data(), row_bytes);
            if (cost < best) {
                best = cost;
                dest[0] = static_cast<byte>(type);
                std::memcpy(dest + 1, candidate.data(), row_bytes);
            }
        }
        previous = row;
    }

    std::vector<byte> deflated;
    if (!zipDeflate(filtered.data(), filtered.size(), deflated))
        throw std::bad_alloc();

    out.clear();
    out.reserve(8 + 25 + 12 + deflated.size() + 6 + 12);
    out.insert(out.end(), signature, signature + sizeof signature);

    byte header[13]{};
    store_be(header, static_cast<std::uint32_t>(width));
    store_be(header + 4, static_cast<std::uint32_t>(height));
    header[8] = 8;
    header[9] = color_types[channels - 1];
    auto start = begin_chunk(out, "IHDR", sizeof header);
    out.insert(out.end(), header, header + sizeof header);
    end_chunk(out, start);

    start = begin_chunk(out, "IDAT", deflated.size() + 6);
    out.push_back(0x78); // zlib header: deflate, 32 KiB window, default level.
    out.push_back(0x9c);
    out.insert(out.end(), deflated.begin(), deflated.end());
    put_be(out, adler_update(1, filtered.data(), filtered.size()));
    end_chunk(out, start);

    start = begin_chunk(out, "IEND", 0);
    end_chunk(out, start);
}

bool encode_checked(std::vector<byte>& out, int width, int height, int channels,
                    const void* pixels, std::size_t stride_bytes, bool bottom_up) noexcept
{
    out.clear();
    if (!pixels || width <= 0 || height <= 0 || channels < 1 || channels > 4 ||
        width > static_cast<int>(max_dimension) || height > static_cast<int>(max_dimension)) {
        last_error = "Invalid PNG dimensions, channel count, or pixel buffer";
        return false;
    }
    const auto row_bytes = static_cast<std::size_t>(width) * static_cast<unsigned>(channels);
    if (row_bytes + 1 > max_bytes / static_cast<unsigned>(height)) {
        last_error = "PNG scanline data exceeds size limit";
        return false;
    }
    const auto stride = stride_bytes ? stride_bytes : row_bytes;
    if (stride < row_bytes ||
        (height > 1 && stride > (PTRDIFF_MAX - row_bytes) / static_cast<unsigned>(height - 1))) {
        last_error = "Invalid PNG row stride";
        return false;
    }
    last_error = nullptr;
    try {
        encode(out, width, height, channels, static_cast<const byte*>(pixels), stride, bottom_up);
        return true;
    } catch (const char* message) {
        last_error = message;
    } catch (const std::bad_alloc&) {
        last_error = "Out of memory";
    } catch (...) {
        last_error = "PNG write failed";
    }
    out.clear();
    return false;
}

} // namespace

byte* load(const char* filename, int* width, int* height, int* source_channels,
           int desired_channels) noexcept
{
    std::FILE* file = nullptr;
    if (filename) {
#ifdef _MSC_VER
        ::fopen_s(&file, filename, "rb");
#else
        file = std::fopen(filename, "rb");
#endif
    }
    if (!file) {
        last_error = "Could not open PNG file";
        return nullptr;
    }
    auto* pixels = load_from_file(file, width, height, source_channels, desired_channels);
    std::fclose(file);
    return pixels;
}

byte* load(const std::filesystem::path& filename, int* width, int* height,
           int* source_channels, int desired_channels) noexcept
{
    std::FILE* file = nullptr;
    try {
        file = open_path(filename, false);
    } catch (...) {
        file = nullptr;
    }
    if (!file) {
        last_error = "Could not open PNG file";
        return nullptr;
    }
    auto* pixels = load_from_file(file, width, height, source_channels, desired_channels);
    std::fclose(file);
    return pixels;
}

byte* load_from_file(std::FILE* file, int* width, int* height, int* source_channels,
                     int desired_channels) noexcept
{
    if (!file) {
        last_error = "Null PNG file handle";
        return nullptr;
    }
    return load_input({file}, width, height, source_channels, desired_channels);
}

byte* load_from_memory(const byte* data, int length, int* width, int* height,
                       int* source_channels, int desired_channels) noexcept
{
    if (!data || length <= 0) {
        last_error = "Empty PNG input buffer";
        return nullptr;
    }
    return load_input({nullptr, data, static_cast<std::size_t>(length)}, width, height,
                      source_channels, desired_channels);
}

bool write_png_to_memory(std::vector<unsigned char>& out, int width, int height,
                         int channels, const void* pixels, std::size_t stride_bytes,
                         bool bottom_up) noexcept
{
    return encode_checked(out, width, height, channels, pixels, stride_bytes, bottom_up);
}

bool write_png(const std::filesystem::path& filename, int width, int height,
               int channels, const void* pixels, std::size_t stride_bytes,
               bool bottom_up) noexcept
{
    std::vector<byte> encoded;
    if (!encode_checked(encoded, width, height, channels, pixels, stride_bytes, bottom_up))
        return false;

    std::FILE* file = nullptr;
    try {
        file = open_path(filename, true);
    } catch (...) {
        file = nullptr;
    }
    if (!file) {
        last_error = "Could not open PNG output file";
        return false;
    }
    bool ok = std::fwrite(encoded.data(), 1, encoded.size(), file) == encoded.size();
    if (std::fclose(file) != 0)
        ok = false;
    if (!ok) {
        last_error = "Could not write PNG file";
        std::error_code ec;
        try {
            std::filesystem::remove(filename, ec); // never leave a partial file behind
        } catch (...) {
        }
        return false;
    }
    last_error = nullptr;
    return true;
}

void image_free(void* pixels) noexcept { std::free(pixels); }
const char* failure_reason() noexcept { return last_error; }
void set_flip_vertically_on_load(int flip) noexcept
{
    flip_vertically.store(flip != 0, std::memory_order_relaxed);
}

} // namespace png_loader
