// SPDX-License-Identifier: MIT
//
// jpeg_loader.cpp - a self-contained JPEG decoder (decode only).
//
// Written from the JPEG standard (ITU-T T.81). Supported: baseline and
// extended sequential Huffman, and progressive Huffman, 8-bit precision,
// 1, 3 or 4 components, any sampling factors up to 4x4 whose ratios are
// integers. Arithmetic coding, lossless and hierarchical modes are rejected.
//
// Layout of this file:
//   1. small helpers (error type, constants, tables)
//   2. Source: bounds-checked byte reader over memory or a FILE*
//   3. Bits: entropy-coded segment bit reader with marker detection
//   4. Huffman: canonical code tables with a 9-bit lookup
//   5. IDCT and sample conversion kernels
//   6. Decoder: header parsing, scan decoding, progressive finish, output
//   7. the public API from jpeg_loader.h
//
// All arithmetic that could wrap on hostile input is done in unsigned or
// 64-bit types, so no input can cause signed overflow or an out-of-range shift.

#include "jpeg_loader.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#if defined(_MSC_VER)
#include <stdlib.h>
#endif

namespace jpeg_loader {
namespace {

// ---------------------------------------------------------------------------
// 1. helpers
// ---------------------------------------------------------------------------

constexpr uint32_t kMaxDimension = 32768;
constexpr uint64_t kMaxOutputBytes = 256ull << 20;
constexpr uint64_t kMaxWorkBytes = 256ull << 20;
constexpr int kMaxScans = 100;
constexpr uint64_t kMaxBlockVisitsFactor = 64;  // progressive: visits <= 64 x frame blocks
constexpr size_t kFileChunk = 64 * 1024;

thread_local const char* t_reason = nullptr;
std::atomic<int> g_flip{0};

struct JpegError {
    const char* what;
};

[[noreturn]] void fail(const char* msg) {
    throw JpegError{msg};
}

struct FreeDeleter {
    void operator()(void* p) const noexcept { std::free(p); }
};
using MallocPtr = std::unique_ptr<uint8_t, FreeDeleter>;

struct FileCloser {
    void operator()(std::FILE* f) const noexcept {
        if (f) std::fclose(f);
    }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

// Natural (row-major) index of the n-th coefficient in zigzag order. The tail
// repeats 63 so that a corrupt run length can never index outside 0..63.
constexpr uint8_t kZigzag[64 + 15] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63};

inline int16_t wrap16(int64_t v) {
    return static_cast<int16_t>(static_cast<uint16_t>(static_cast<uint64_t>(v) & 0xFFFFu));
}

// Arithmetic right shift of a possibly negative value. C++17 leaves the result
// implementation-defined; every supported compiler shifts in sign bits, which
// the assertion below checks at compile time. All such shifts go through here.
static_assert((-1 >> 1) == -1 && (-256 >> 4) == -16, "arithmetic right shift expected");
inline int32_t sar32(int32_t v, int n) { return v >> n; }

inline uint8_t clamp_u8(int32_t x) {
    return x < 0 ? uint8_t(0) : (x > 255 ? uint8_t(255) : static_cast<uint8_t>(x));
}

inline uint64_t load_be64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return v;
#elif defined(_MSC_VER)
    return _byteswap_uint64(v);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap64(v);
#else
    return (uint64_t(p[0]) << 56) | (uint64_t(p[1]) << 48) | (uint64_t(p[2]) << 40) |
           (uint64_t(p[3]) << 32) | (uint64_t(p[4]) << 24) | (uint64_t(p[5]) << 16) |
           (uint64_t(p[6]) << 8) | uint64_t(p[7]);
#endif
}

// True when any of the eight bytes of w equals 0xFF.
inline bool has_ff(uint64_t w) {
    // A byte of w is 0xFF exactly when the matching byte of ~w is zero.
    const uint64_t v = ~w;
    return ((v - 0x0101010101010101ull) & ~v & 0x8080808080808080ull) != 0;
}

// ---------------------------------------------------------------------------
// 2. Source: byte reader over memory or a FILE*
// ---------------------------------------------------------------------------

struct Source {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    std::FILE* file = nullptr;      // streaming mode when not null
    std::vector<uint8_t> store;     // buffered bytes of the stream
    uint64_t base = 0;              // stream bytes dropped before store[0]
    size_t chunk = kFileChunk;
    bool exhausted = false;

    Source(const uint8_t* d, size_t n) : data(d), size(n) {}
    Source(std::FILE* f, size_t chunk_size) : file(f), chunk(chunk_size) {}

    // Reads another chunk from the file. Returns false at end of stream.
    bool more() {
        if (!file || exhausted) return false;
        if (pos >= 65536) {
            store.erase(store.begin(), store.begin() + static_cast<std::ptrdiff_t>(pos));
            base += pos;
            pos = 0;
        }
        const size_t old = store.size();
        store.resize(old + chunk);
        const size_t n = std::fread(store.data() + old, 1, chunk, file);
        store.resize(old + n);
        data = store.data();
        size = store.size();
        if (n == 0) {
            exhausted = true;
            return false;
        }
        return true;
    }

    bool at_eof() { return pos >= size && !more(); }

    int get8() {
        if (pos >= size && !more()) return -1;
        return data[pos++];
    }

    bool ensure(size_t n) {
        while (size - pos < n)
            if (!more()) return false;
        return true;
    }

    // Big-endian 16-bit value, or -1 if the data ends first.
    int get16() {
        if (!ensure(2)) return -1;
        const int v = (data[pos] << 8) | data[pos + 1];
        pos += 2;
        return v;
    }

    bool skip(size_t n) {
        while (n > 0) {
            const size_t avail = size - pos;
            if (avail == 0) {
                if (!more()) return false;
                continue;
            }
            const size_t take = (std::min)(avail, n);
            pos += take;
            n -= take;
        }
        return true;
    }

    uint64_t consumed() const { return base + pos; }
};

// ---------------------------------------------------------------------------
// 3. Bits: entropy-coded segment reader
// ---------------------------------------------------------------------------
//
// The accumulator holds upcoming bits left-aligned; bits below the first nb
// bits are always zero. When a marker (or the end of the data) is reached, the
// reader keeps supplying zero bits, and records the marker for the caller.

struct Bits {
    Source* src = nullptr;
    uint64_t acc = 0;
    int nb = 0;
    int marker = -1;  // marker byte found in the stream, or -1
    bool nomore = false;

    void reset() {
        acc = 0;
        nb = 0;
        marker = -1;
        nomore = false;
    }

    // Takes one raw byte (handling 0xFF stuffing and markers). Returns false
    // when no more entropy data can be taken.
    bool push_slow() {
        const int b = src->get8();
        if (b < 0) {
            nomore = true;
            nb = 64;
            return false;
        }
        if (b == 0xFF) {
            int c = src->get8();
            while (c == 0xFF) c = src->get8();
            if (c > 0) {
                marker = c;
                nomore = true;
                nb = 64;
                return false;
            }
            // 0xFF 0x00 is a stuffed 0xFF data byte; a truncated stream just
            // keeps the 0xFF.
        }
        acc |= static_cast<uint64_t>(b) << (56 - nb);
        nb += 8;
        return true;
    }

    void refill() {
        if (nomore) {
            nb = 64;
            return;
        }
        while (nb <= 56) {
            const size_t avail = src->size - src->pos;
            if (avail >= 8) {
                const uint64_t w = load_be64(src->data + src->pos);
                if (!has_ff(w)) {
                    const int add = (64 - nb) >> 3;  // whole bytes that fit, 1..8
                    const int bits = add * 8;
                    const uint64_t keep = (bits == 64) ? w : (w & (~0ull << (64 - bits)));
                    acc |= keep >> nb;
                    nb += bits;
                    src->pos += static_cast<size_t>(add);
                    return;
                }
            }
            if (!push_slow()) return;
        }
    }

    void need(int n) {
        if (nb < n) refill();
    }

    void drop(int n) {
        acc <<= n;
        nb -= n;
    }

    // n in 0..16
    uint32_t get_bits(int n) {
        if (n == 0) return 0;
        need(n);
        const uint32_t v = static_cast<uint32_t>(acc >> (64 - n));
        drop(n);
        return v;
    }

    uint32_t get_bit() { return get_bits(1); }

    // JPEG "receive" followed by "extend"; n in 1..15.
    int receive_extend(int n) {
        const uint32_t v = get_bits(n);
        if (v < (1u << (n - 1))) return static_cast<int>(v) - (1 << n) + 1;
        return static_cast<int>(v);
    }
};

// ---------------------------------------------------------------------------
// 4. Huffman tables
// ---------------------------------------------------------------------------

constexpr int kLutBits = 9;

struct Huffman {
    bool defined = false;
    uint16_t lut[1 << kLutBits];      // (length << 8) | symbol for codes up to 9 bits, else 0
    int32_t fast_ac[1 << kLutBits];   // combined AC code + magnitude bits, else 0
    int32_t maxcode[17];              // largest code of each length, -1 if none
    int32_t mincode[17];              // smallest code of each length
    int32_t valptr[17];               // index of the first symbol of each length
    uint8_t values[256];

    // Builds the tables from the 16 code counts and symbol list. Returns false
    // if the counts describe an over-subscribed code.
    bool build(const uint8_t* counts, const uint8_t* vals, int n, bool ac) {
        defined = false;
        std::memset(lut, 0, sizeof(lut));
        std::memset(fast_ac, 0, sizeof(fast_ac));
        std::memset(values, 0, sizeof(values));
        std::memcpy(values, vals, static_cast<size_t>(n));
        int32_t code = 0;
        int32_t k = 0;
        maxcode[0] = -1;
        mincode[0] = 0;
        valptr[0] = 0;
        for (int len = 1; len <= 16; ++len) {
            const int32_t cnt = counts[len - 1];
            mincode[len] = code;
            valptr[len] = k;
            maxcode[len] = cnt ? code + cnt - 1 : -1;
            if (code + cnt > (1 << len)) return false;
            if (len <= kLutBits) {
                for (int32_t i = 0; i < cnt; ++i) {
                    const int32_t first = (code + i) << (kLutBits - len);
                    const int32_t span = 1 << (kLutBits - len);
                    const uint16_t entry = static_cast<uint16_t>((len << 8) | values[k + i]);
                    for (int32_t t = 0; t < span; ++t) lut[first + t] = entry;
                }
            }
            code += cnt;
            k += cnt;
            code <<= 1;
        }
        if (ac) {
            for (int i = 0; i < (1 << kLutBits); ++i) {
                const uint16_t e = lut[i];
                if (!e) continue;
                const int len = e >> 8;
                const int rs = e & 0xFF;
                const int run = rs >> 4;
                const int mag = rs & 15;
                if (mag == 0 || len + mag > kLutBits) continue;
                // the mag bits that follow the code inside the 9-bit window
                int v = ((i << len) & ((1 << kLutBits) - 1)) >> (kLutBits - mag);
                if (v < (1 << (mag - 1))) v = v - (1 << mag) + 1;
                fast_ac[i] = v * 256 + run * 16 + (len + mag);
            }
        }
        defined = true;
        return true;
    }
};

// ---------------------------------------------------------------------------
// 5. IDCT and sample kernels
// ---------------------------------------------------------------------------
//
// Integer 8x8 inverse DCT in the style of the IJG "islow" transform: 12-bit
// fixed-point constants, two extra bits kept between the passes, rounding and
// the +128 level shift folded into the second pass. Arithmetic is unsigned so
// hostile coefficients wrap instead of overflowing.

constexpr uint32_t kF0_541 = 2217u;
constexpr uint32_t kFm1_847 = static_cast<uint32_t>(-7567);
constexpr uint32_t kF0_765 = 3135u;
constexpr uint32_t kF1_175 = 4816u;
constexpr uint32_t kF0_298 = 1223u;
constexpr uint32_t kF2_053 = 8410u;
constexpr uint32_t kF3_072 = 12586u;
constexpr uint32_t kF1_501 = 6149u;
constexpr uint32_t kFm0_899 = static_cast<uint32_t>(-3685);
constexpr uint32_t kFm2_562 = static_cast<uint32_t>(-10497);
constexpr uint32_t kFm1_961 = static_cast<uint32_t>(-8034);
constexpr uint32_t kFm0_390 = static_cast<uint32_t>(-1597);

struct Idct1D {
    uint32_t x0, x1, x2, x3;  // even part
    uint32_t t0, t1, t2, t3;  // odd part
};

inline uint32_t u32(int32_t v) { return static_cast<uint32_t>(v); }
inline int32_t sar(uint32_t v, int n) { return sar32(static_cast<int32_t>(v), n); }

inline Idct1D idct_1d(uint32_t s0, uint32_t s1, uint32_t s2, uint32_t s3, uint32_t s4,
                      uint32_t s5, uint32_t s6, uint32_t s7) {
    Idct1D r;
    // even part
    uint32_t p1 = (s2 + s6) * kF0_541;
    const uint32_t e2 = p1 + s6 * kFm1_847;
    const uint32_t e3 = p1 + s2 * kF0_765;
    const uint32_t e0 = (s0 + s4) * 4096u;
    const uint32_t e1 = (s0 - s4) * 4096u;
    r.x0 = e0 + e3;
    r.x3 = e0 - e3;
    r.x1 = e1 + e2;
    r.x2 = e1 - e2;
    // odd part
    uint32_t o0 = s7, o1 = s5, o2 = s3, o3 = s1;
    uint32_t p3 = o0 + o2;
    uint32_t p4 = o1 + o3;
    p1 = o0 + o3;
    uint32_t p2 = o1 + o2;
    const uint32_t p5 = (p3 + p4) * kF1_175;
    o0 *= kF0_298;
    o1 *= kF2_053;
    o2 *= kF3_072;
    o3 *= kF1_501;
    p1 = p5 + p1 * kFm0_899;
    p2 = p5 + p2 * kFm2_562;
    p3 *= kFm1_961;
    p4 *= kFm0_390;
    r.t3 = o3 + p1 + p4;
    r.t2 = o2 + p2 + p3;
    r.t1 = o1 + p2 + p4;
    r.t0 = o0 + p1 + p3;
    return r;
}

constexpr uint32_t kRowBias = 65536u + (128u << 17);

// One row of the second pass: eight inputs -> eight clamped samples.
inline void idct_row(const int32_t* v, uint8_t* out) {
    if ((v[1] | v[2] | v[3] | v[4] | v[5] | v[6] | v[7]) == 0) {
        const uint8_t s = clamp_u8(sar(u32(v[0]) * 4096u + kRowBias, 17));
        std::memset(out, s, 8);
        return;
    }
    Idct1D r = idct_1d(u32(v[0]), u32(v[1]), u32(v[2]), u32(v[3]), u32(v[4]), u32(v[5]),
                       u32(v[6]), u32(v[7]));
    r.x0 += kRowBias;
    r.x1 += kRowBias;
    r.x2 += kRowBias;
    r.x3 += kRowBias;
    out[0] = clamp_u8(sar(r.x0 + r.t3, 17));
    out[7] = clamp_u8(sar(r.x0 - r.t3, 17));
    out[1] = clamp_u8(sar(r.x1 + r.t2, 17));
    out[6] = clamp_u8(sar(r.x1 - r.t2, 17));
    out[2] = clamp_u8(sar(r.x2 + r.t1, 17));
    out[5] = clamp_u8(sar(r.x2 - r.t1, 17));
    out[3] = clamp_u8(sar(r.x3 + r.t0, 17));
    out[4] = clamp_u8(sar(r.x3 - r.t0, 17));
}

// d: dequantized coefficients in natural order. colmask bit c is set when any
// of rows 1..7 in column c may be nonzero.
void idct_store(const int16_t* d, uint32_t colmask, uint8_t* out, size_t stride) {
    if (colmask == 0) {
        // Only the top row has content, so all eight output rows are equal.
        int32_t v[8];
        for (int c = 0; c < 8; ++c) v[c] = static_cast<int32_t>(d[c]) * 4;
        uint8_t row[8];
        idct_row(v, row);
        for (int r = 0; r < 8; ++r) std::memcpy(out + static_cast<size_t>(r) * stride, row, 8);
        return;
    }
    int32_t v[64];
    for (int c = 0; c < 8; ++c) {
        if (!((colmask >> c) & 1u)) {
            const int32_t dc = static_cast<int32_t>(d[c]) * 4;
            for (int r = 0; r < 8; ++r) v[r * 8 + c] = dc;
            continue;
        }
        Idct1D r = idct_1d(u32(d[c]), u32(d[8 + c]), u32(d[16 + c]), u32(d[24 + c]),
                           u32(d[32 + c]), u32(d[40 + c]), u32(d[48 + c]), u32(d[56 + c]));
        r.x0 += 512u;
        r.x1 += 512u;
        r.x2 += 512u;
        r.x3 += 512u;
        v[c] = sar(r.x0 + r.t3, 10);
        v[56 + c] = sar(r.x0 - r.t3, 10);
        v[8 + c] = sar(r.x1 + r.t2, 10);
        v[48 + c] = sar(r.x1 - r.t2, 10);
        v[16 + c] = sar(r.x2 + r.t1, 10);
        v[40 + c] = sar(r.x2 - r.t1, 10);
        v[24 + c] = sar(r.x3 + r.t0, 10);
        v[32 + c] = sar(r.x3 - r.t0, 10);
    }
    for (int r = 0; r < 8; ++r) idct_row(v + r * 8, out + static_cast<size_t>(r) * stride);
}

// Chroma upsampling kernels. w is the number of low-resolution samples.

void upsample_v2(uint8_t* out, const uint8_t* near_row, const uint8_t* far_row, int w) {
    for (int i = 0; i < w; ++i)
        out[i] = static_cast<uint8_t>((3 * near_row[i] + far_row[i] + 2) >> 2);
}

void upsample_h2(uint8_t* out, const uint8_t* in, int w) {
    if (w == 1) {
        out[0] = out[1] = in[0];
        return;
    }
    out[0] = in[0];
    out[1] = static_cast<uint8_t>((in[0] * 3 + in[1] + 2) >> 2);
    int i = 1;
    for (; i < w - 1; ++i) {
        const int n = 3 * in[i] + 2;
        out[i * 2] = static_cast<uint8_t>((n + in[i - 1]) >> 2);
        out[i * 2 + 1] = static_cast<uint8_t>((n + in[i + 1]) >> 2);
    }
    out[i * 2] = static_cast<uint8_t>((in[w - 2] * 3 + in[w - 1] + 2) >> 2);
    out[i * 2 + 1] = in[w - 1];
}

void upsample_hv2(uint8_t* out, const uint8_t* near_row, const uint8_t* far_row, int w) {
    if (w == 1) {
        out[0] = out[1] = static_cast<uint8_t>((3 * near_row[0] + far_row[0] + 2) >> 2);
        return;
    }
    int t1 = 3 * near_row[0] + far_row[0];
    out[0] = static_cast<uint8_t>((t1 + 2) >> 2);
    for (int i = 1; i < w; ++i) {
        const int t0 = t1;
        t1 = 3 * near_row[i] + far_row[i];
        out[i * 2 - 1] = static_cast<uint8_t>((3 * t0 + t1 + 8) >> 4);
        out[i * 2] = static_cast<uint8_t>((3 * t1 + t0 + 8) >> 4);
    }
    out[w * 2 - 1] = static_cast<uint8_t>((t1 + 2) >> 2);
}

void upsample_replicate(uint8_t* out, const uint8_t* in, int w, int factor) {
    for (int i = 0; i < w; ++i)
        for (int j = 0; j < factor; ++j) out[i * factor + j] = in[i];
}

// Fixed-point YCbCr -> RGB, 20 fractional bits (constants are 12-bit values
// scaled by 256).
constexpr int32_t kCrToR = 1470208;    // 1.40200
constexpr int32_t kCrToG = -748800;    // -0.71414
constexpr int32_t kCbToG = -360960;    // -0.34414
constexpr int32_t kCbToB = 1858048;    // 1.77200

template <int STEP>
void ycc_to_rgb_row(uint8_t* out, const uint8_t* y, const uint8_t* cb, const uint8_t* cr,
                    int count) {
    for (int i = 0; i < count; ++i) {
        const int32_t yf = (static_cast<int32_t>(y[i]) << 20) + (1 << 19);
        const int32_t crv = static_cast<int32_t>(cr[i]) - 128;
        const int32_t cbv = static_cast<int32_t>(cb[i]) - 128;
        const int32_t r = yf + crv * kCrToR;
        const int32_t gcb = static_cast<int32_t>(u32(cbv * kCbToG) & 0xFFFF0000u);
        const int32_t g = yf + crv * kCrToG + gcb;
        const int32_t b = yf + cbv * kCbToB;
        out[0] = clamp_u8(sar32(r, 20));
        out[1] = clamp_u8(sar32(g, 20));
        out[2] = clamp_u8(sar32(b, 20));
        if constexpr (STEP == 4) out[3] = 255;
        out += STEP;
    }
}

inline uint8_t mul_div255(uint8_t x, uint8_t y) {
    const unsigned t = static_cast<unsigned>(x) * y + 128u;
    return static_cast<uint8_t>((t + (t >> 8)) >> 8);
}

inline uint8_t luma_of(int r, int g, int b) {
    return static_cast<uint8_t>((r * 77 + g * 150 + 29 * b) >> 8);
}

// ---------------------------------------------------------------------------
// 6. Decoder
// ---------------------------------------------------------------------------

struct Component {
    int id = 0;
    int h = 1, v = 1;
    int tq = 0;
    int dc_tbl = 0, ac_tbl = 0;
    int dc_pred = 0;
    int x = 0, y = 0;        // size in samples
    int bw = 0, bh = 0;      // size in blocks of the visible area
    int stride = 0;          // plane width (multiple of 8, covers whole MCUs)
    int rows = 0;            // plane height
    int cw = 0;              // blocks per plane row
    uint8_t* plane = nullptr;
    int16_t* coef = nullptr;
};

// Produces full-resolution rows of one component for the output stage,
// following stb_image's filters exactly: 3:1 tent for 2x horizontal, 9:3:3:1 for
// 2x2, 3:1 for 2x vertical, replication otherwise; the first and last samples
// of a row are copied or blended as that filter does, not extrapolated.
struct RowSource {
    enum Mode { Copy, V2, H2, HV2, Replicate };
    Mode mode = Copy;
    const uint8_t* plane = nullptr;
    size_t stride = 0;
    int hs = 1, vs = 1;
    int w_low = 0;
    int last_row = 0;
    std::vector<uint8_t> line;

    const uint8_t* row(int j) {
        const int near_idx = j / vs;
        const uint8_t* np = plane + static_cast<size_t>(near_idx) * stride;
        switch (mode) {
        case Copy:
            return np;
        case H2:
            upsample_h2(line.data(), np, w_low);
            return line.data();
        case V2:
        case HV2: {
            int far_idx;
            if (j & 1)
                far_idx = (std::min)(near_idx + 1, last_row);
            else
                far_idx = near_idx > 0 ? near_idx - 1 : 0;
            const uint8_t* fp = plane + static_cast<size_t>(far_idx) * stride;
            if (mode == V2)
                upsample_v2(line.data(), np, fp, w_low);
            else
                upsample_hv2(line.data(), np, fp, w_low);
            return line.data();
        }
        default:
            if (hs == 1) return np;
            upsample_replicate(line.data(), np, w_low, hs);
            return line.data();
        }
    }
};

class Decoder {
public:
    Decoder(Source& s, int desired)
        : src_(s), desired_(desired), flip_(g_flip.load(std::memory_order_relaxed) != 0) {
        br_.src = &s;
    }

    // Reads up to and including the frame header. With full == false only the
    // metadata is validated and no geometry is computed.
    void read_headers(bool full);
    uint8_t* decode(int* out_w, int* out_h, int* out_sc);

    int width() const { return static_cast<int>(width_); }
    int height() const { return static_cast<int>(height_); }
    int source_channels() const { return ncomp_ >= 3 ? 3 : 1; }
    // Source position after the last marker the decoder consumed.
    uint64_t consumed() const { return src_.consumed(); }

private:
    // markers and segments
    int read_marker();
    int skip_junk();
    bool process_marker(int m);
    bool parse_dqt();
    bool parse_dht();
    bool parse_app(int m);
    void parse_frame(int m, bool full);
    void parse_scan_header();
    const char* classify_marker(int m) const;

    // scan decoding
    void allocate_planes();
    void decode_scan();
    void reset_entropy();
    bool restart_sync();
    template <class Fn> void run_scan(Fn&& fn);

    int decode_symbol(const Huffman& h);
    int decode_symbol_slow(const Huffman& h);
    void decode_block_baseline(Component& c, int16_t* blk, uint32_t& colmask);
    void decode_dc_first(Component& c, int16_t* blk);
    void decode_dc_refine(int16_t* blk);
    void decode_ac_first(Component& c, int16_t* blk);
    void decode_ac_refine(Component& c, int16_t* blk);
    int next_dc(Component& c, const Huffman& h);
    void finish_progressive();

    // output
    uint8_t* render(int n);

    Source& src_;
    Bits br_;
    int desired_;
    bool flip_;

    // tables and parameters
    uint16_t quant_[4][64] = {};
    Huffman dc_[4];
    Huffman ac_[4];
    int restart_interval_ = 0;
    int jfif_ = 0;
    int adobe_transform_ = -1;
    int rgb_ids_ = 0;
    const char* soft_error_ = "corrupt JPEG";

    // frame
    bool progressive_ = false;
    bool have_frame_ = false;
    uint32_t width_ = 0, height_ = 0;
    int ncomp_ = 0;
    int hmax_ = 1, vmax_ = 1;
    int mcu_x_ = 0, mcu_y_ = 0;
    Component comp_[4];
    MallocPtr plane_mem_[4];
    MallocPtr coef_mem_[4];
    bool planes_ready_ = false;

    // scan
    int scan_n_ = 0;
    int order_[4] = {0, 0, 0, 0};
    int ss_ = 0, se_ = 63, ah_ = 0, al_ = 0;
    int todo_ = 0;
    int eob_run_ = 0;

    // work bound and per-component state
    bool scanned_[4] = {false, false, false, false};  // sequential: scanned already
    bool latched_[4] = {false, false, false, false};  // progressive: quant table latched
    uint16_t qlatch_[4][64] = {};
    uint64_t visits_ = 0;  // progressive: blocks visited over all scans
};

// -- markers ----------------------------------------------------------------

inline bool is_sof(int m) { return m == 0xC0 || m == 0xC1 || m == 0xC2; }
inline bool is_rst(int m) { return m >= 0xD0 && m <= 0xD7; }

// Next marker, or -1 when the next byte is not 0xFF (or the data ends). Fill
// bytes (repeated 0xFF) are skipped.
int Decoder::read_marker() {
    if (br_.marker >= 0) {
        const int m = br_.marker;
        br_.marker = -1;
        return m;
    }
    int x = src_.get8();
    if (x != 0xFF) return -1;
    while (x == 0xFF) x = src_.get8();
    return x;
}

// After a scan whose data ended without a marker: look for the next real
// marker, treating 0xFF00 as stuffing. Returns -1 at the end of the data.
int Decoder::skip_junk() {
    for (;;) {
        int x = src_.get8();
        if (x < 0) return -1;
        while (x == 0xFF) {
            x = src_.get8();
            if (x < 0) return -1;
            if (x != 0 && x != 0xFF) return x;
        }
    }
}

const char* Decoder::classify_marker(int m) const {
    if (m < 0) return "expected a marker";
    if (m == 0xC3) return "lossless JPEG is not supported";
    if (m == 0xC5 || m == 0xC6 || m == 0xC7) return "differential/hierarchical JPEG is not supported";
    if (m == 0xC9 || m == 0xCA || m == 0xCB || m == 0xCC || (m >= 0xCD && m <= 0xCF))
        return "arithmetic-coded JPEG is not supported";
    if (is_sof(m)) return "duplicate frame header";
    if (m == 0xD8) return "unexpected SOI marker";
    return "unknown marker";
}

bool Decoder::process_marker(int m) {
    switch (m) {
    case 0xDD: {
        const int len = src_.get16();
        const int ri = src_.get16();
        if (len != 4) {
            soft_error_ = "bad DRI length";
            return false;
        }
        if (ri < 0) {
            soft_error_ = "truncated JPEG";
            return false;
        }
        restart_interval_ = ri;
        return true;
    }
    case 0xDB:
        return parse_dqt();
    case 0xC4:
        return parse_dht();
    default:
        break;
    }
    if ((m >= 0xE0 && m <= 0xEF) || m == 0xFE) return parse_app(m);
    soft_error_ = classify_marker(m);
    return false;
}

bool Decoder::parse_dqt() {
    const int len = src_.get16();
    if (len < 2) {
        soft_error_ = len < 0 ? "truncated JPEG" : "bad DQT length";
        return false;
    }
    int left = len - 2;
    while (left > 0) {
        const int q = src_.get8();
        if (q < 0) {
            soft_error_ = "truncated JPEG";
            return false;
        }
        const int prec = q >> 4;
        const int id = q & 15;
        if (prec > 1) {
            soft_error_ = "bad DQT precision";
            return false;
        }
        if (id > 3) {
            soft_error_ = "bad DQT table id";
            return false;
        }
        const int bytes = prec ? 128 : 64;
        if (left < 1 + bytes) {
            soft_error_ = "bad DQT length";
            return false;
        }
        if (!src_.ensure(static_cast<size_t>(bytes))) {
            soft_error_ = "truncated JPEG";
            return false;
        }
        for (int i = 0; i < 64; ++i) {
            int v;
            if (prec) {
                v = (src_.data[src_.pos] << 8) | src_.data[src_.pos + 1];
                src_.pos += 2;
            } else {
                v = src_.data[src_.pos++];
            }
            quant_[id][kZigzag[i]] = static_cast<uint16_t>(v);
        }
        left -= 1 + bytes;
    }
    return true;
}

bool Decoder::parse_dht() {
    const int len = src_.get16();
    if (len < 2) {
        soft_error_ = len < 0 ? "truncated JPEG" : "bad DHT length";
        return false;
    }
    int left = len - 2;
    while (left > 0) {
        if (left < 17) {
            soft_error_ = "bad DHT length";
            return false;
        }
        const int q = src_.get8();
        if (q < 0 || !src_.ensure(16)) {
            soft_error_ = "truncated JPEG";
            return false;
        }
        const int tc = q >> 4;
        const int th = q & 15;
        if (tc > 1 || th > 3) {
            soft_error_ = "bad DHT header";
            return false;
        }
        uint8_t counts[16];
        int n = 0;
        for (int i = 0; i < 16; ++i) {
            counts[i] = src_.data[src_.pos++];
            n += counts[i];
        }
        if (n > 256) {
            soft_error_ = "bad Huffman table (more than 256 symbols)";
            return false;
        }
        if (left < 17 + n) {
            soft_error_ = "bad DHT length";
            return false;
        }
        if (!src_.ensure(static_cast<size_t>(n))) {
            soft_error_ = "truncated JPEG";
            return false;
        }
        Huffman& h = tc == 0 ? dc_[th] : ac_[th];
        const bool ok = h.build(counts, src_.data + src_.pos, n, tc != 0);
        src_.pos += static_cast<size_t>(n);
        if (!ok) {
            soft_error_ = "bad Huffman table (over-subscribed code)";
            return false;
        }
        left -= 17 + n;
    }
    return true;
}

bool Decoder::parse_app(int m) {
    const int len = src_.get16();
    if (len < 2) {
        soft_error_ = len < 0 ? "truncated JPEG" : "bad APPn/COM length";
        return false;
    }
    size_t left = static_cast<size_t>(len - 2);
    if (m == 0xE0 && left >= 5) {
        static const uint8_t tag[5] = {'J', 'F', 'I', 'F', 0};
        if (!src_.ensure(5)) {
            soft_error_ = "truncated JPEG";
            return false;
        }
        if (std::memcmp(src_.data + src_.pos, tag, 5) == 0) jfif_ = 1;
        src_.pos += 5;
        left -= 5;
    } else if (m == 0xEE && left >= 12) {
        static const uint8_t tag[6] = {'A', 'd', 'o', 'b', 'e', 0};
        if (!src_.ensure(12)) {
            soft_error_ = "truncated JPEG";
            return false;
        }
        const bool adobe = std::memcmp(src_.data + src_.pos, tag, 6) == 0;
        src_.pos += 6;
        left -= 6;
        if (adobe) {
            // After the six tag bytes "Adobe" and a zero byte: version (1 byte), flags0 (2),
            // flags1 (2), transform (1). Same layout and length test as stb.
            adobe_transform_ = src_.data[src_.pos + 5];
            src_.pos += 6;
            left -= 6;
        }
    }
    if (!src_.skip(left)) {
        soft_error_ = "truncated JPEG";
        return false;
    }
    return true;
}

void Decoder::read_headers(bool full) {
    br_.reset();
    int m = read_marker();
    if (m != 0xD8) fail("not a JPEG file (missing SOI)");
    m = read_marker();
    while (!is_sof(m)) {
        if (m == 0xDA) fail("scan header before frame header");
        if (m == 0xD9) fail("no frame header before EOI");
        if (!process_marker(m)) fail(soft_error_);
        m = read_marker();
        while (m < 0) {
            if (src_.at_eof()) fail("no frame header (SOF) found");
            m = read_marker();
        }
    }
    parse_frame(m, full);
}

void Decoder::parse_frame(int m, bool full) {
    progressive_ = (m == 0xC2);
    const int lf = src_.get16();
    const int precision = src_.get8();
    const int hgt = src_.get16();
    const int wid = src_.get16();
    const int nf = src_.get8();
    if (lf < 0 || precision < 0 || hgt < 0 || wid < 0 || nf < 0) fail("truncated JPEG");
    if (lf < 11) fail("bad frame header length");
    if (precision != 8) fail("only 8-bit precision JPEG is supported");
    if (hgt == 0) fail("JPEG height is zero (DNL not supported)");
    if (wid == 0) fail("JPEG width is zero");
    if (static_cast<uint32_t>(hgt) > kMaxDimension || static_cast<uint32_t>(wid) > kMaxDimension)
        fail("JPEG dimensions too large");
    if (nf != 1 && nf != 3 && nf != 4) fail("unsupported number of components");
    if (lf != 8 + 3 * nf) fail("bad frame header length");
    if (!src_.ensure(static_cast<size_t>(3 * nf))) fail("truncated JPEG");
    width_ = static_cast<uint32_t>(wid);
    height_ = static_cast<uint32_t>(hgt);
    ncomp_ = nf;
    rgb_ids_ = 0;
    for (int i = 0; i < nf; ++i) {
        Component& c = comp_[i];
        c.id = src_.data[src_.pos++];
        const int hv = src_.data[src_.pos++];
        c.tq = src_.data[src_.pos++];
        c.h = hv >> 4;
        c.v = hv & 15;
        if (nf == 3 && c.id == "RGB"[i]) ++rgb_ids_;
        if (c.h < 1 || c.h > 4) fail("bad horizontal sampling factor");
        if (c.v < 1 || c.v > 4) fail("bad vertical sampling factor");
        if (c.tq > 3) fail("bad quantization table id");
    }

    hmax_ = vmax_ = 1;
    for (int i = 0; i < nf; ++i) {
        hmax_ = (std::max)(hmax_, comp_[i].h);
        vmax_ = (std::max)(vmax_, comp_[i].v);
    }
    for (int i = 0; i < nf; ++i) {
        if (hmax_ % comp_[i].h != 0) fail("unsupported horizontal sampling ratio");
        if (vmax_ % comp_[i].v != 0) fail("unsupported vertical sampling ratio");
    }
    if (!full) return;
    const uint32_t mcu_w = static_cast<uint32_t>(hmax_) * 8;
    const uint32_t mcu_h = static_cast<uint32_t>(vmax_) * 8;
    mcu_x_ = static_cast<int>((width_ + mcu_w - 1) / mcu_w);
    mcu_y_ = static_cast<int>((height_ + mcu_h - 1) / mcu_h);
    for (int i = 0; i < nf; ++i) {
        Component& c = comp_[i];
        c.x = static_cast<int>((width_ * static_cast<uint32_t>(c.h) + hmax_ - 1) / hmax_);
        c.y = static_cast<int>((height_ * static_cast<uint32_t>(c.v) + vmax_ - 1) / vmax_);
        c.bw = (c.x + 7) >> 3;
        c.bh = (c.y + 7) >> 3;
        c.stride = mcu_x_ * c.h * 8;
        c.rows = mcu_y_ * c.v * 8;
        c.cw = c.stride >> 3;
    }
    have_frame_ = true;
}

// -- scan header -------------------------------------------------------------

void Decoder::parse_scan_header() {
    const int ls = src_.get16();
    const int ns = src_.get8();
    if (ls < 0 || ns < 0) fail("truncated JPEG");
    if (ns < 1 || ns > 4 || ns > ncomp_) fail("bad number of components in scan");
    if (ls != 6 + 2 * ns) fail("bad scan header length");
    if (!src_.ensure(static_cast<size_t>(2 * ns + 3))) fail("truncated JPEG");
    bool used[4] = {false, false, false, false};
    for (int i = 0; i < ns; ++i) {
        const int id = src_.data[src_.pos++];
        const int q = src_.data[src_.pos++];
        int which = 0;
        while (which < ncomp_ && comp_[which].id != id) ++which;
        if (which == ncomp_) fail("scan refers to an unknown component");
        if (used[which]) fail("component repeated in scan");
        used[which] = true;
        const int td = q >> 4;
        const int ta = q & 15;
        if (td > 3) fail("bad DC Huffman table id");
        if (ta > 3) fail("bad AC Huffman table id");
        comp_[which].dc_tbl = td;
        comp_[which].ac_tbl = ta;
        order_[i] = which;
    }
    ss_ = src_.data[src_.pos++];
    se_ = src_.data[src_.pos++];
    const int aa = src_.data[src_.pos++];
    ah_ = aa >> 4;
    al_ = aa & 15;
    scan_n_ = ns;
    if (progressive_) {
        if (ss_ > 63 || se_ > 63 || ss_ > se_ || ah_ > 13 || al_ > 13)
            fail("bad progressive scan parameters");
        if (ss_ == 0 && se_ != 0) fail("progressive scan mixes DC and AC coefficients");
        if (ss_ > 0 && ns != 1) fail("progressive AC scan must have one component");
        for (int i = 0; i < ns; ++i) {
            const Component& c = comp_[order_[i]];
            if (ss_ == 0 && ah_ == 0 && !dc_[c.dc_tbl].defined) fail("scan uses an undefined DC Huffman table");
            if (ss_ > 0 && !ac_[c.ac_tbl].defined) fail("scan uses an undefined AC Huffman table");
        }
    } else {
        if (ss_ != 0 || ah_ != 0 || al_ != 0) fail("bad sequential scan parameters");
        se_ = 63;
        for (int i = 0; i < ns; ++i) {
            const Component& c = comp_[order_[i]];
            if (!dc_[c.dc_tbl].defined) fail("scan uses an undefined DC Huffman table");
            if (!ac_[c.ac_tbl].defined) fail("scan uses an undefined AC Huffman table");
        }
    }

    if (!progressive_) {
        // A sequential frame codes every component exactly once; refusing a
        // repeat keeps the total work to one pass over the image.
        for (int i = 0; i < ns; ++i)
            if (scanned_[order_[i]]) fail("sequential JPEG scans a component more than once");
        for (int i = 0; i < ns; ++i) scanned_[order_[i]] = true;
    } else {
        // Latch each component's quantization table when its first scan starts.
        for (int i = 0; i < ns; ++i) {
            const int k = order_[i];
            if (!latched_[k]) {
                std::memcpy(qlatch_[k], quant_[comp_[k].tq], sizeof(qlatch_[k]));
                latched_[k] = true;
            }
        }
        // Bound the total number of blocks visited by all scans.
        uint64_t frame_blocks = 0;
        for (int i = 0; i < ncomp_; ++i)
            frame_blocks += static_cast<uint64_t>(comp_[i].cw) * static_cast<uint64_t>(comp_[i].rows / 8);
        uint64_t scan_blocks = 0;
        if (ns == 1) {
            scan_blocks = static_cast<uint64_t>(comp_[order_[0]].bw) * static_cast<uint64_t>(comp_[order_[0]].bh);
        } else {
            uint64_t per_mcu = 0;
            for (int i = 0; i < ns; ++i)
                per_mcu += static_cast<uint64_t>(comp_[order_[i]].h) * static_cast<uint64_t>(comp_[order_[i]].v);
            scan_blocks = per_mcu * static_cast<uint64_t>(mcu_x_) * static_cast<uint64_t>(mcu_y_);
        }
        visits_ += scan_blocks;
        if (visits_ > kMaxBlockVisitsFactor * frame_blocks) fail("progressive JPEG has too many scans for its size");
    }
}

void Decoder::allocate_planes() {
    uint64_t plane_bytes = 0;
    for (int i = 0; i < ncomp_; ++i)
        plane_bytes += static_cast<uint64_t>(comp_[i].stride) * static_cast<uint64_t>(comp_[i].rows);
    const uint64_t work = plane_bytes + (progressive_ ? plane_bytes * 2 : 0);
    if (work > kMaxWorkBytes) fail("JPEG image too large for the decoder memory limit");
    const int n = desired_ ? desired_ : (ncomp_ >= 3 ? 3 : 1);
    const uint64_t out_bytes = static_cast<uint64_t>(width_) * height_ * static_cast<uint64_t>(n);
    if (out_bytes > kMaxOutputBytes) fail("JPEG image too large");

    for (int i = 0; i < ncomp_; ++i) {
        Component& c = comp_[i];
        const size_t bytes = static_cast<size_t>(c.stride) * static_cast<size_t>(c.rows);
        plane_mem_[i].reset(static_cast<uint8_t*>(std::malloc(bytes)));
        if (!plane_mem_[i]) fail("out of memory");
        c.plane = plane_mem_[i].get();
        std::memset(c.plane, 128, bytes);  // blocks that never get decoded stay mid-gray
        if (progressive_) {
            coef_mem_[i].reset(static_cast<uint8_t*>(std::calloc(bytes, 2)));
            if (!coef_mem_[i]) fail("out of memory");
            c.coef = reinterpret_cast<int16_t*>(coef_mem_[i].get());
        }
    }
    planes_ready_ = true;
}

// -- entropy decoding -------------------------------------------------------

void Decoder::reset_entropy() {
    br_.reset();
    for (int i = 0; i < 4; ++i) comp_[i].dc_pred = 0;
    todo_ = restart_interval_ ? restart_interval_ : INT_MAX;
    eob_run_ = 0;
}

// Called when a restart interval has been decoded completely. Returns true if
// the next restart marker was found and the decoder state was reset.
bool Decoder::restart_sync() {
    if (br_.marker < 0 && !br_.nomore) br_.refill();
    if (!is_rst(br_.marker)) return false;
    reset_entropy();
    return true;
}

inline int Decoder::decode_symbol(const Huffman& h) {
    const uint16_t e = h.lut[br_.acc >> (64 - kLutBits)];
    if (e) {
        br_.drop(e >> 8);
        return e & 0xFF;
    }
    return decode_symbol_slow(h);
}

int Decoder::decode_symbol_slow(const Huffman& h) {
    const int32_t top = static_cast<int32_t>(br_.acc >> 48);  // next 16 bits
    for (int len = kLutBits + 1; len <= 16; ++len) {
        const int32_t code = top >> (16 - len);
        if (code <= h.maxcode[len]) {
            br_.drop(len);
            return h.values[h.valptr[len] + code - h.mincode[len]];
        }
    }
    fail("corrupt JPEG: bad Huffman code");
}

// DC difference decode shared by baseline and progressive-first scans;
// returns the new predictor value.
inline int Decoder::next_dc(Component& c, const Huffman& h) {
    br_.need(32);
    const int t = decode_symbol(h);
    if (t > 15) fail("corrupt JPEG: bad DC code");
    const int diff = t ? br_.receive_extend(t) : 0;
    const int64_t sum = static_cast<int64_t>(c.dc_pred) + diff;
    if (sum > INT_MAX || sum < INT_MIN) fail("corrupt JPEG: DC overflow");
    c.dc_pred = static_cast<int>(sum);
    return c.dc_pred;
}

inline bool product_fits_16(int a, int b) {
    const int16_t sa = wrap16(a);
    const int16_t sb = wrap16(b);
    if (sb == 0 || sb == -1) return true;
    const int p = static_cast<int>(sa) * static_cast<int>(sb);
    return p >= -32768 && p <= 32767;
}

void Decoder::decode_block_baseline(Component& c, int16_t* blk, uint32_t& colmask) {
    const uint16_t* q = quant_[c.tq];
    const int dc = next_dc(c, dc_[c.dc_tbl]);
    if (!product_fits_16(dc, q[0])) fail("corrupt JPEG: DC out of range");
    blk[0] = wrap16(static_cast<int64_t>(dc) * q[0]);

    const Huffman& ha = ac_[c.ac_tbl];
    int k = 1;
    while (k < 64) {
        br_.need(32);
        const int32_t e = ha.fast_ac[br_.acc >> (64 - kLutBits)];
        if (e != 0) {
            k += sar32(e, 4) & 15;
            br_.drop(e & 15);
            const unsigned zz = kZigzag[k++];
            blk[zz] = wrap16(static_cast<int64_t>(sar32(e, 8)) * q[zz]);
            colmask |= static_cast<uint32_t>(zz > 7) << (zz & 7);
            continue;
        }
        const int rs = decode_symbol(ha);
        const int s = rs & 15;
        if (s == 0) {
            if (rs != 0xF0) break;  // end of block
            k += 16;
            continue;
        }
        k += rs >> 4;
        const unsigned zz = kZigzag[k++];
        const int v = br_.receive_extend(s);
        blk[zz] = wrap16(static_cast<int64_t>(v) * q[zz]);
        colmask |= static_cast<uint32_t>(zz > 7) << (zz & 7);
    }
}

void Decoder::decode_dc_first(Component& c, int16_t* blk) {
    std::memset(blk, 0, 64 * sizeof(int16_t));
    const int dc = next_dc(c, dc_[c.dc_tbl]);
    const int scale = 1 << al_;
    if (!product_fits_16(dc, scale)) fail("corrupt JPEG: DC out of range");
    blk[0] = wrap16(static_cast<int64_t>(dc) * scale);
}

void Decoder::decode_dc_refine(int16_t* blk) {
    if (br_.get_bit()) blk[0] = wrap16(static_cast<int64_t>(blk[0]) + (int64_t{1} << al_));
}

void Decoder::decode_ac_first(Component& c, int16_t* blk) {
    if (eob_run_ > 0) {
        --eob_run_;
        return;
    }
    const Huffman& ha = ac_[c.ac_tbl];
    const int scale = 1 << al_;
    int k = ss_;
    do {
        br_.need(32);
        const int32_t e = ha.fast_ac[br_.acc >> (64 - kLutBits)];
        if (e != 0) {
            k += sar32(e, 4) & 15;
            br_.drop(e & 15);
            blk[kZigzag[k++]] = wrap16(static_cast<int64_t>(sar32(e, 8)) * scale);
            continue;
        }
        const int rs = decode_symbol(ha);
        const int s = rs & 15;
        const int r = rs >> 4;
        if (s == 0) {
            if (r < 15) {
                eob_run_ = 1 << r;
                if (r) eob_run_ += static_cast<int>(br_.get_bits(r));
                --eob_run_;
                break;
            }
            k += 16;
        } else {
            k += r;
            const int v = br_.receive_extend(s);
            blk[kZigzag[k++]] = wrap16(static_cast<int64_t>(v) * scale);
        }
    } while (k <= se_);
}

void Decoder::decode_ac_refine(Component& c, int16_t* blk) {
    const int bit = 1 << al_;
    auto refine = [&](int16_t* p) {
        if (br_.get_bit() && (*p & bit) == 0)
            *p = wrap16(static_cast<int64_t>(*p) + (*p > 0 ? bit : -bit));
    };
    int k = ss_;
    if (eob_run_ > 0) {
        --eob_run_;
        for (; k <= se_; ++k) {
            int16_t* p = &blk[kZigzag[k]];
            if (*p != 0) refine(p);
        }
        return;
    }
    const Huffman& ha = ac_[c.ac_tbl];
    do {
        br_.need(32);
        const int rs = decode_symbol(ha);
        const int s = rs & 15;
        int r = rs >> 4;
        int16_t value = 0;
        if (s == 0) {
            if (r < 15) {
                eob_run_ = (1 << r) - 1;
                if (r) eob_run_ += static_cast<int>(br_.get_bits(r));
                r = 64;  // finish this block
            }
            // r == 15: skip sixteen zero coefficients (fifteen, then a zero write)
        } else {
            if (s != 1) fail("corrupt JPEG: bad refinement code");
            value = br_.get_bit() ? static_cast<int16_t>(bit) : static_cast<int16_t>(-bit);
        }
        while (k <= se_) {
            int16_t* p = &blk[kZigzag[k++]];
            if (*p != 0) {
                refine(p);
            } else {
                if (r == 0) {
                    *p = value;
                    break;
                }
                --r;
            }
        }
    } while (k <= se_);
}

template <class Fn>
void Decoder::run_scan(Fn&& fn) {
    reset_entropy();
    if (scan_n_ == 1) {
        Component& c = comp_[order_[0]];
        for (int by = 0; by < c.bh; ++by) {
            for (int bx = 0; bx < c.bw; ++bx) {
                fn(c, bx, by);
                if (--todo_ <= 0 && !restart_sync()) return;
            }
        }
        return;
    }
    for (int my = 0; my < mcu_y_; ++my) {
        for (int mx = 0; mx < mcu_x_; ++mx) {
            for (int k = 0; k < scan_n_; ++k) {
                Component& c = comp_[order_[k]];
                for (int y = 0; y < c.v; ++y)
                    for (int x = 0; x < c.h; ++x) fn(c, mx * c.h + x, my * c.v + y);
            }
            if (--todo_ <= 0 && !restart_sync()) return;
        }
    }
}

void Decoder::decode_scan() {
    if (!progressive_) {
        run_scan([this](Component& c, int bx, int by) {
            int16_t blk[64];
            std::memset(blk, 0, sizeof(blk));
            uint32_t colmask = 0;
            decode_block_baseline(c, blk, colmask);
            if (bx < c.bw && by < c.bh) {
                uint8_t* dst = c.plane + static_cast<size_t>(by) * 8 * static_cast<size_t>(c.stride) +
                               static_cast<size_t>(bx) * 8;
                idct_store(blk, colmask, dst, static_cast<size_t>(c.stride));
            }
        });
        return;
    }
    auto block_at = [](Component& c, int bx, int by) {
        return c.coef + 64 * (static_cast<size_t>(bx) + static_cast<size_t>(by) * static_cast<size_t>(c.cw));
    };
    if (ss_ == 0) {
        if (ah_ == 0) {
            run_scan([&](Component& c, int bx, int by) { decode_dc_first(c, block_at(c, bx, by)); });
        } else {
            run_scan([&](Component& c, int bx, int by) { decode_dc_refine(block_at(c, bx, by)); });
        }
    } else if (ah_ == 0) {
        run_scan([&](Component& c, int bx, int by) { decode_ac_first(c, block_at(c, bx, by)); });
    } else {
        run_scan([&](Component& c, int bx, int by) { decode_ac_refine(c, block_at(c, bx, by)); });
    }
}

void Decoder::finish_progressive() {
    for (int i = 0; i < ncomp_; ++i) {
        Component& c = comp_[i];
        const uint16_t* q = latched_[i] ? qlatch_[i] : quant_[c.tq];
        for (int by = 0; by < c.bh; ++by) {
            for (int bx = 0; bx < c.bw; ++bx) {
                int16_t* d = c.coef + 64 * (static_cast<size_t>(bx) + static_cast<size_t>(by) * static_cast<size_t>(c.cw));
                for (int k = 0; k < 64; ++k) d[k] = wrap16(static_cast<int64_t>(d[k]) * q[k]);
                int16_t any[8] = {0, 0, 0, 0, 0, 0, 0, 0};
                for (int r = 1; r < 8; ++r)
                    for (int col = 0; col < 8; ++col) any[col] = static_cast<int16_t>(any[col] | d[r * 8 + col]);
                uint32_t colmask = 0;
                for (int col = 0; col < 8; ++col) colmask |= static_cast<uint32_t>(any[col] != 0) << col;
                uint8_t* dst = c.plane + static_cast<size_t>(by) * 8 * static_cast<size_t>(c.stride) +
                               static_cast<size_t>(bx) * 8;
                idct_store(d, colmask, dst, static_cast<size_t>(c.stride));
            }
        }
    }
}

// -- whole-image decode --------------------------------------------------------

uint8_t* Decoder::decode(int* out_w, int* out_h, int* out_sc) {
    if (!have_frame_) fail("no frame header");
    bool seen_scan = false;
    int scans = 0;
    int m = read_marker();
    while (m != 0xD9) {
        if (m == 0xDA) {
            parse_scan_header();
            if (!planes_ready_) allocate_planes();
            if (++scans > kMaxScans) fail("too many scans");
            decode_scan();
            seen_scan = true;
            if (br_.marker < 0) br_.marker = skip_junk();
            m = read_marker();
            if (is_rst(m)) m = read_marker();
        } else if (m == 0xDC) {
            const int ld = src_.get16();
            const int nl = src_.get16();
            if (ld != 4) fail("bad DNL length");
            if (nl != static_cast<int>(height_)) fail("DNL height does not match frame header");
            m = read_marker();
        } else {
            // A marker the decoder cannot use ends decoding; what was decoded so
            // far is returned.
            if (!process_marker(m)) break;
            m = read_marker();
        }
    }
    if (!seen_scan) fail("JPEG contains no scan data");
    if (progressive_) finish_progressive();

    const int n = desired_ ? desired_ : (ncomp_ >= 3 ? 3 : 1);
    uint8_t* pixels = render(n);
    *out_w = static_cast<int>(width_);
    *out_h = static_cast<int>(height_);
    *out_sc = source_channels();
    return pixels;
}

uint8_t* Decoder::render(int n) {
    const int w = static_cast<int>(width_);
    const int h = static_cast<int>(height_);
    const bool flip = flip_;
    const bool is_rgb = ncomp_ == 3 && (rgb_ids_ == 3 || (adobe_transform_ == 0 && !jfif_));
    const int decode_n = (ncomp_ == 3 && n < 3 && !is_rgb) ? 1 : ncomp_;

    RowSource rs[4];
    for (int k = 0; k < decode_n; ++k) {
        const Component& c = comp_[k];
        RowSource& r = rs[k];
        r.plane = c.plane;
        r.stride = static_cast<size_t>(c.stride);
        r.hs = hmax_ / c.h;
        r.vs = vmax_ / c.v;
        r.w_low = (w + r.hs - 1) / r.hs;
        r.last_row = c.y - 1;
        if (r.hs == 1 && r.vs == 1) r.mode = RowSource::Copy;
        else if (r.hs == 1 && r.vs == 2) r.mode = RowSource::V2;
        else if (r.hs == 2 && r.vs == 1) r.mode = RowSource::H2;
        else if (r.hs == 2 && r.vs == 2) r.mode = RowSource::HV2;
        else r.mode = RowSource::Replicate;
        r.line.assign(static_cast<size_t>(w) + 8, 0);
    }

    const size_t row_bytes = static_cast<size_t>(w) * static_cast<size_t>(n);
    MallocPtr out(static_cast<uint8_t*>(std::malloc(row_bytes * static_cast<size_t>(h))));
    if (!out) fail("out of memory");

    const int t = adobe_transform_;
    for (int j = 0; j < h; ++j) {
        uint8_t* o = out.get() + static_cast<size_t>(flip ? h - 1 - j : j) * row_bytes;
        const uint8_t* cp[4] = {nullptr, nullptr, nullptr, nullptr};
        for (int k = 0; k < decode_n; ++k) cp[k] = rs[k].row(j);

        if (n >= 3) {
            if (ncomp_ == 3) {
                if (is_rgb) {
                    for (int i = 0; i < w; ++i) {
                        o[0] = cp[0][i];
                        o[1] = cp[1][i];
                        o[2] = cp[2][i];
                        if (n == 4) o[3] = 255;
                        o += n;
                    }
                } else if (n == 3) {
                    ycc_to_rgb_row<3>(o, cp[0], cp[1], cp[2], w);
                } else {
                    ycc_to_rgb_row<4>(o, cp[0], cp[1], cp[2], w);
                }
            } else if (ncomp_ == 4) {
                if (t == 0) {  // CMYK
                    for (int i = 0; i < w; ++i) {
                        const uint8_t k = cp[3][i];
                        o[0] = mul_div255(cp[0][i], k);
                        o[1] = mul_div255(cp[1][i], k);
                        o[2] = mul_div255(cp[2][i], k);
                        if (n == 4) o[3] = 255;
                        o += n;
                    }
                } else if (t == 2) {  // YCCK
                    if (n == 3) ycc_to_rgb_row<3>(o, cp[0], cp[1], cp[2], w);
                    else ycc_to_rgb_row<4>(o, cp[0], cp[1], cp[2], w);
                    for (int i = 0; i < w; ++i) {
                        const uint8_t k = cp[3][i];
                        o[0] = mul_div255(static_cast<uint8_t>(255 - o[0]), k);
                        o[1] = mul_div255(static_cast<uint8_t>(255 - o[1]), k);
                        o[2] = mul_div255(static_cast<uint8_t>(255 - o[2]), k);
                        o += n;
                    }
                } else {  // YCbCr plus an ignored fourth channel
                    if (n == 3) ycc_to_rgb_row<3>(o, cp[0], cp[1], cp[2], w);
                    else ycc_to_rgb_row<4>(o, cp[0], cp[1], cp[2], w);
                }
            } else {  // gray
                for (int i = 0; i < w; ++i) {
                    o[0] = o[1] = o[2] = cp[0][i];
                    if (n == 4) o[3] = 255;
                    o += n;
                }
            }
        } else {  // one or two output channels
            auto put = [&](int i, uint8_t v) {
                o[i * n] = v;
                if (n == 2) o[i * n + 1] = 255;
            };
            if (is_rgb) {
                for (int i = 0; i < w; ++i) put(i, luma_of(cp[0][i], cp[1][i], cp[2][i]));
            } else if (ncomp_ == 4 && t == 0) {
                for (int i = 0; i < w; ++i) {
                    const uint8_t k = cp[3][i];
                    put(i, luma_of(mul_div255(cp[0][i], k), mul_div255(cp[1][i], k),
                                   mul_div255(cp[2][i], k)));
                }
            } else if (ncomp_ == 4 && t == 2) {
                for (int i = 0; i < w; ++i)
                    put(i, mul_div255(static_cast<uint8_t>(255 - cp[0][i]), cp[3][i]));
            } else {
                for (int i = 0; i < w; ++i) put(i, cp[0][i]);
            }
        }
    }
    return out.release();
}

// ---------------------------------------------------------------------------
// 7. public API plumbing
// ---------------------------------------------------------------------------

template <class R, class F>
R guarded(R failure, F&& f) noexcept {
    t_reason = nullptr;
    try {
        return f();
    } catch (const JpegError& e) {
        t_reason = e.what;
    } catch (const std::bad_alloc&) {
        t_reason = "out of memory";
    } catch (...) {
        t_reason = "internal decoder error";
    }
    return failure;
}

int64_t stream_tell(std::FILE* f) {
#if defined(_WIN32)
    return static_cast<int64_t>(_ftelli64(f));
#else
    return static_cast<int64_t>(ftello(f));
#endif
}

bool stream_seek(std::FILE* f, int64_t pos) {
#if defined(_WIN32)
    return _fseeki64(f, pos, SEEK_SET) == 0;
#else
    return fseeko(f, static_cast<off_t>(pos), SEEK_SET) == 0;
#endif
}

void check_desired(int desired) {
    if (desired < 0 || desired > 4) fail("bad desired channel count");
}

uint8_t* decode_source(Source& src, int desired, int* w, int* h, int* sc) {
    Decoder dec(src, desired);
    dec.read_headers(true);
    int ow = 0, oh = 0, osc = 0;
    uint8_t* px = dec.decode(&ow, &oh, &osc);
    if (w) *w = ow;
    if (h) *h = oh;
    if (sc) *sc = osc;
    return px;
}

uint8_t* load_stream(std::FILE* file, int desired, int* w, int* h, int* sc) {
    check_desired(desired);
    if (!file) fail("no file");
    const int64_t start = stream_tell(file);
    Source src(file, start >= 0 ? kFileChunk : 1);
    // Heap-allocate the decoder state (it carries about 30 KB of tables).
    MallocPtr pixels;
    {
        Decoder* dec = new Decoder(src, desired);
        std::unique_ptr<Decoder> guard(dec);
        dec->read_headers(true);
        int ow = 0, oh = 0, osc = 0;
        pixels.reset(dec->decode(&ow, &oh, &osc));
        if (start >= 0 && !stream_seek(file, start + static_cast<int64_t>(src.consumed())))
            fail("cannot reposition the stream after the image");
        if (w) *w = ow;
        if (h) *h = oh;
        if (sc) *sc = osc;
    }
    return pixels.release();
}

bool info_source(Source& src, int* w, int* h, int* sc) {
    std::unique_ptr<Decoder> dec(new Decoder(src, 0));
    dec->read_headers(false);
    if (w) *w = dec->width();
    if (h) *h = dec->height();
    if (sc) *sc = dec->source_channels();
    return true;
}

std::FILE* open_narrow(const char* name) {
    if (!name) return nullptr;
#if defined(_WIN32)
    std::FILE* f = nullptr;
    if (fopen_s(&f, name, "rb") != 0) return nullptr;
    return f;
#else
    return std::fopen(name, "rb");
#endif
}

std::FILE* open_path(const std::filesystem::path& p) {
#if defined(_WIN32)
    std::FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"rb") != 0) return nullptr;
    return f;
#else
    return std::fopen(p.c_str(), "rb");
#endif
}

}  // namespace

// ---------------------------------------------------------------------------
// public functions
// ---------------------------------------------------------------------------

byte* load_from_memory(const byte* data, int length, int* width, int* height,
                       int* source_channels, int desired_channels) noexcept {
    return guarded<byte*>(nullptr, [&]() -> byte* {
        check_desired(desired_channels);
        if (!data || length <= 0) fail("no input data");
        Source src(data, static_cast<size_t>(length));
        return decode_source(src, desired_channels, width, height, source_channels);
    });
}

byte* load_from_file(std::FILE* file, int* width, int* height, int* source_channels,
                     int desired_channels) noexcept {
    return guarded<byte*>(nullptr, [&]() -> byte* {
        return load_stream(file, desired_channels, width, height, source_channels);
    });
}

byte* load(const char* filename, int* width, int* height, int* source_channels,
           int desired_channels) noexcept {
    return guarded<byte*>(nullptr, [&]() -> byte* {
        check_desired(desired_channels);
        FilePtr f(open_narrow(filename));
        if (!f) fail("cannot open file");
        return load_stream(f.get(), desired_channels, width, height, source_channels);
    });
}

byte* load(const std::filesystem::path& filename, int* width, int* height,
           int* source_channels, int desired_channels) noexcept {
    return guarded<byte*>(nullptr, [&]() -> byte* {
        check_desired(desired_channels);
        FilePtr f(open_path(filename));
        if (!f) fail("cannot open file");
        return load_stream(f.get(), desired_channels, width, height, source_channels);
    });
}

bool info_from_memory(const byte* data, int length, int* width, int* height,
                      int* source_channels) noexcept {
    return guarded<bool>(false, [&]() -> bool {
        if (!data || length <= 0) fail("no input data");
        Source src(data, static_cast<size_t>(length));
        return info_source(src, width, height, source_channels);
    });
}

bool info_from_file(std::FILE* file, int* width, int* height, int* source_channels) noexcept {
    return guarded<bool>(false, [&]() -> bool {
        if (!file) fail("no file");
        const int64_t start = stream_tell(file);
        if (start < 0) fail("stream is not seekable");
        bool ok = false;
        try {
            Source src(file, 32 * 1024);
            ok = info_source(src, width, height, source_channels);
        } catch (...) {
            stream_seek(file, start);
            throw;
        }
        if (!stream_seek(file, start)) fail("cannot restore the stream position");
        return ok;
    });
}

bool info(const char* filename, int* width, int* height, int* source_channels) noexcept {
    return guarded<bool>(false, [&]() -> bool {
        FilePtr f(open_narrow(filename));
        if (!f) fail("cannot open file");
        Source src(f.get(), 32 * 1024);
        return info_source(src, width, height, source_channels);
    });
}

bool info(const std::filesystem::path& filename, int* width, int* height,
          int* source_channels) noexcept {
    return guarded<bool>(false, [&]() -> bool {
        FilePtr f(open_path(filename));
        if (!f) fail("cannot open file");
        Source src(f.get(), 32 * 1024);
        return info_source(src, width, height, source_channels);
    });
}

void image_free(void* pixels) noexcept {
    std::free(pixels);
}

const char* failure_reason() noexcept {
    return t_reason;
}

void set_flip_vertically_on_load(int flip) noexcept {
    g_flip.store(flip ? 1 : 0, std::memory_order_relaxed);
}

}  // namespace jpeg_loader
