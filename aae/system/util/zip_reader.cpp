// SPDX-License-Identifier: MIT
// zip_reader.cpp - see zip_reader.h.
//
// Inflate: table-driven canonical Huffman decoding (RFC 1951) with a 64-bit bit
// buffer. The code-length fallback for codes longer than the lookup table uses
// the bit-by-bit canonical walk of Mark Adler's puff.
// Deflate: LZ77 with hash chains and lazy matching; each block is written as
// the smallest of stored, fixed-Huffman and dynamic-Huffman.
#include "zip_reader.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <new>
#include <system_error>

namespace {

// ---------------------------------------------------------------- inflate

const int kLitFast = 10;    // primary table width, literal/length and code-length codes
const int kDistFast = 8;    // primary table width, distance codes
const unsigned kLitMask = (1u << kLitFast) - 1u;
const unsigned kDistMask = (1u << kDistFast) - 1u;
// Fast loop needs room for the longest match (258) plus 8-byte copy overshoot.
const size_t kFastOutSlack = 266;

struct Huff {
    uint16_t count[16];            // codes of each length (count[0] is not used)
    uint16_t symbol[320];          // symbols in canonical order
    uint16_t fast[1 << kLitFast];  // (symbol << 4) | length; 0 = longer than the table or unused
};

unsigned reverseBits(unsigned code, int len) {
    unsigned r = 0;
    for (int i = 0; i < len; i++) {
        r = (r << 1) | (code & 1u);
        code >>= 1;
    }
    return r;
}

// Returns false if over-subscribed. Incomplete codes are allowed.
bool buildHuff(Huff& h, const uint8_t* lengths, int n, int fastBits) {
    std::memset(h.count, 0, sizeof(h.count));
    for (int i = 0; i < n; i++) h.count[lengths[i]]++;
    int left = 1;
    for (int len = 1; len < 16; len++) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return false;
    }
    uint16_t offs[16];
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = (uint16_t)(offs[len] + h.count[len]);
    for (int i = 0; i < n; i++)
        if (lengths[i] != 0) h.symbol[offs[lengths[i]]++] = (uint16_t)i;

    const unsigned tableSize = 1u << fastBits;
    std::memset(h.fast, 0, sizeof(uint16_t) * tableSize);
    unsigned next[16];
    unsigned code = 0;
    next[0] = 0;
    for (int len = 1; len < 16; len++) {
        code = (code + (len > 1 ? h.count[len - 1] : 0u)) << 1;
        next[len] = code;
    }
    for (int i = 0; i < n; i++) {
        const int len = lengths[i];
        if (!len) continue;
        const unsigned c = next[len]++;
        if (len <= fastBits) {
            const unsigned step = 1u << len;
            for (unsigned j = reverseBits(c, len); j < tableSize; j += step)
                h.fast[j] = (uint16_t)(((unsigned)i << 4) | (unsigned)len);
        }
    }
    return true;
}

struct Inflater {
    const uint8_t* in;
    size_t inSize;
    size_t inPos;      // next byte to load into the bit buffer
    uint64_t bits;     // low `cnt` bits are valid; bits above come from the following bytes or are zero
    unsigned cnt;      // < 64
    uint8_t* out;
    size_t outSize;
    size_t op;
};

inline uint64_t load64le(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = ((v & 0x00000000000000FFull) << 56) | ((v & 0x000000000000FF00ull) << 40) |
        ((v & 0x0000000000FF0000ull) << 24) | ((v & 0x00000000FF000000ull) << 8) |
        ((v & 0x000000FF00000000ull) >> 8) | ((v & 0x0000FF0000000000ull) >> 24) |
        ((v & 0x00FF000000000000ull) >> 40) | ((v & 0xFF00000000000000ull) >> 56);
#endif
    return v;
}

// Loads bytes one at a time until at least 56 bits are held or input ends.
void refill(Inflater& s) {
    while (s.cnt < 56 && s.inPos < s.inSize) {
        s.bits |= (uint64_t)s.in[s.inPos++] << s.cnt;
        s.cnt += 8;
    }
}

bool getBits(Inflater& s, unsigned n, uint32_t& val) {
    if (s.cnt < n) {
        refill(s);
        if (s.cnt < n) return false;
    }
    val = (uint32_t)(s.bits & ((1u << n) - 1u));
    s.bits >>= n;
    s.cnt -= n;
    return true;
}

// Canonical walk for codes longer than the table. `avail` valid bits in `bits`.
// Returns the symbol (length in `used`) or -1.
int decodeLong(const Huff& h, uint64_t bits, unsigned avail, unsigned& used) {
    int code = 0, first = 0, index = 0;
    for (unsigned len = 1; len < 16; len++) {
        if (len > avail) return -1;
        code |= (int)(bits & 1u);
        bits >>= 1;
        const int count = h.count[len];
        if (code - count < first) {
            used = len;
            return h.symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

// Checked symbol decode for the tail of the input. Returns symbol or -1.
int decodeSym(Inflater& s, const Huff& h, int fastBits) {
    refill(s);
    const unsigned e = h.fast[s.bits & ((1u << fastBits) - 1u)];
    const unsigned len = e & 15u;
    if (len) {
        if (len > s.cnt) return -1;
        s.bits >>= len;
        s.cnt -= len;
        return (int)(e >> 4);
    }
    unsigned used = 0;
    const int sym = decodeLong(h, s.bits, s.cnt, used);
    if (sym < 0) return -1;
    s.bits >>= used;
    s.cnt -= used;
    return sym;
}

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                               35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint16_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                8193, 12289, 16385, 24577};
const uint16_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

bool inflateCodes(Inflater& s, const Huff& lit, const Huff& dist) {
    uint8_t* const out = s.out;
    const size_t outSize = s.outSize;

    // Fast loop: one 8-byte load per symbol group, no per-symbol bounds checks.
    // Needs 8 readable input bytes and kFastOutSlack writable output bytes per
    // iteration; at most 48 bits (15+5+15+13) are consumed after a refill that
    // leaves at least 56.
    if (s.inSize >= 8 && outSize >= kFastOutSlack) {
        const uint8_t* const in = s.in;
        const size_t inLimit = s.inSize - 8;
        const size_t outLimit = outSize - kFastOutSlack;
        size_t inPos = s.inPos, op = s.op;
        uint64_t bb = s.bits;
        unsigned bc = s.cnt;
        while (inPos <= inLimit && op <= outLimit) {
            bb |= load64le(in + inPos) << bc;
            inPos += (63u - bc) >> 3;
            bc |= 56u;

            unsigned e = lit.fast[bb & kLitMask];
            unsigned sym, n = e & 15u;
            if (n) {
                sym = e >> 4;
            } else {
                unsigned used = 0;
                const int r = decodeLong(lit, bb, bc, used);
                if (r < 0) return false;
                sym = (unsigned)r;
                n = used;
            }
            bb >>= n;
            bc -= n;

            if (sym < 256) {
                out[op++] = (uint8_t)sym;
                e = lit.fast[bb & kLitMask];
                if ((e & 15u) && (e >> 4) < 256) {     // a second literal needs no refill
                    bb >>= (e & 15u);
                    bc -= (e & 15u);
                    out[op++] = (uint8_t)(e >> 4);
                }
                continue;
            }
            if (sym == 256) {
                s.inPos = inPos; s.op = op; s.bits = bb; s.cnt = bc;
                return true;
            }
            sym -= 257;
            if (sym >= 29) return false;
            unsigned eb = kLenExtra[sym];
            const size_t len = kLenBase[sym] + (size_t)(bb & ((1u << eb) - 1u));
            bb >>= eb;
            bc -= eb;

            e = dist.fast[bb & kDistMask];
            unsigned ds;
            n = e & 15u;
            if (n) {
                ds = e >> 4;
            } else {
                unsigned used = 0;
                const int r = decodeLong(dist, bb, bc, used);
                if (r < 0) return false;
                ds = (unsigned)r;
                n = used;
            }
            bb >>= n;
            bc -= n;
            if (ds >= 30) return false;
            eb = kDistExtra[ds];
            const size_t d = kDistBase[ds] + (size_t)(bb & ((1u << eb) - 1u));
            bb >>= eb;
            bc -= eb;
            if (d > op) return false;

            uint8_t* dst = out + op;
            const uint8_t* src = dst - d;
            if (d >= 8) {
                uint8_t* const end = dst + len;
                do {
                    std::memcpy(dst, src, 8);
                    dst += 8;
                    src += 8;
                } while (dst < end);
            } else if (d == 1) {
                std::memset(dst, *src, len);
            } else {
                for (size_t i = 0; i < len; i++) dst[i] = src[i];
            }
            op += len;
        }
        s.inPos = inPos; s.op = op; s.bits = bb; s.cnt = bc;
    }

    // Careful loop for the tail: every read and write is checked.
    for (;;) {
        int sym = decodeSym(s, lit, kLitFast);
        if (sym < 0) return false;
        if (sym < 256) {
            if (s.op >= outSize) return false;
            out[s.op++] = (uint8_t)sym;
        } else if (sym == 256) {
            return true;
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            uint32_t extra;
            if (!getBits(s, kLenExtra[sym], extra)) return false;
            const size_t len = kLenBase[sym] + (size_t)extra;
            const int ds = decodeSym(s, dist, kDistFast);
            if (ds < 0 || ds >= 30) return false;
            if (!getBits(s, kDistExtra[ds], extra)) return false;
            const size_t d = kDistBase[ds] + (size_t)extra;
            if (d > s.op) return false;
            if (len > outSize - s.op) return false;
            for (size_t i = 0; i < len; i++, s.op++) out[s.op] = out[s.op - d];
        }
    }
}

// Fixed Huffman tables, built once. A function-local static initialised by a
// lambda is thread-safe in C++11 and later (a plain "init" flag was not).
struct FixedTables { Huff lit, dist; };

const FixedTables& fixedTables() {
    static const FixedTables t = [] {
        FixedTables f{};
        uint8_t l[288];
        int i = 0;
        for (; i < 144; i++) l[i] = 8;
        for (; i < 256; i++) l[i] = 9;
        for (; i < 280; i++) l[i] = 7;
        for (; i < 288; i++) l[i] = 8;
        buildHuff(f.lit, l, 288, kLitFast);
        uint8_t d[32];
        for (i = 0; i < 32; i++) d[i] = 5;
        buildHuff(f.dist, d, 32, kDistFast);   // codes 30 and 31 exist but are rejected when decoded
        return f;
    }();
    return t;
}

bool inflateDynamic(Inflater& s) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint32_t nlen, ndist, ncode;
    if (!getBits(s, 5, nlen) || !getBits(s, 5, ndist) || !getBits(s, 4, ncode)) return false;
    nlen += 257;
    ndist += 1;
    ncode += 4;
    if (nlen > 286 || ndist > 30) return false;
    uint8_t lengths[320];
    std::memset(lengths, 0, sizeof(lengths));
    for (uint32_t i = 0; i < ncode; i++) {
        uint32_t v;
        if (!getBits(s, 3, v)) return false;
        lengths[order[i]] = (uint8_t)v;
    }
    Huff lencode;
    if (!buildHuff(lencode, lengths, 19, 7)) return false;

    uint8_t ll[320];
    std::memset(ll, 0, sizeof(ll));
    uint32_t idx = 0;
    while (idx < nlen + ndist) {
        const int sym = decodeSym(s, lencode, 7);
        if (sym < 0) return false;
        if (sym < 16) {
            ll[idx++] = (uint8_t)sym;
        } else {
            uint8_t prev = 0;
            uint32_t rep, extra;
            if (sym == 16) {
                if (idx == 0) return false;
                prev = ll[idx - 1];
                if (!getBits(s, 2, extra)) return false;
                rep = 3 + extra;
            } else if (sym == 17) {
                if (!getBits(s, 3, extra)) return false;
                rep = 3 + extra;
            } else {
                if (!getBits(s, 7, extra)) return false;
                rep = 11 + extra;
            }
            if (idx + rep > nlen + ndist) return false;
            while (rep--) ll[idx++] = prev;
        }
    }
    if (ll[256] == 0) return false; // no end-of-block code
    Huff lit, dist;
    if (!buildHuff(lit, ll, (int)nlen, kLitFast)) return false;
    if (!buildHuff(dist, ll + nlen, (int)ndist, kDistFast)) return false;
    return inflateCodes(s, lit, dist);
}

// ---------------------------------------------------------------- zip basics

uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

void wr16(std::vector<uint8_t>& v, unsigned x) {
    v.push_back((uint8_t)x);
    v.push_back((uint8_t)(x >> 8));
}
void wr32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)x);
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 24));
}

char lowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }
// Lower case, with '\' folded to '/': the comparison used for zip names.
char foldPathChar(char c) { return c == '\\' ? '/' : lowerAscii(c); }

bool equalsNoCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (lowerAscii(a[i]) != lowerAscii(b[i])) return false;
    return true;
}

bool equalsPath(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (foldPathChar(a[i]) != foldPathChar(b[i])) return false;
    return true;
}

bool endsWithNoCase(std::string_view s, std::string_view ext) {
    return !ext.empty() && s.size() >= ext.size() && equalsNoCase(s.substr(s.size() - ext.size()), ext);
}

// Name after the last '/' or '\'
std::string_view baseName(std::string_view s) {
    const size_t slash = s.find_last_of("/\\");
    return slash == std::string_view::npos ? s : s.substr(slash + 1);
}

const size_t kMaxEntrySize = 256u * 1024u * 1024u;
const std::streamoff kMaxZipSize = 0x7FFFFFFF;

// One central directory record, everything the reader and the writer need.
struct DirEntry {
    std::string name;
    uint16_t versionMadeBy = 0, versionNeeded = 0, flags = 0, method = 0, time = 0, date = 0, internalAttr = 0;
    uint32_t externalAttr = 0, crc = 0;
    uint64_t size = 0, compressedSize = 0, localOffset = 0;
    std::vector<uint8_t> aesExtra;   // the WinZip AES extra field (id 0x9901) with its 4-byte header, if any
};

// Zip64 extended information extra field (id 0x0001): 8-byte values for
// exactly those of size, compressed size and local header offset whose 32-bit
// field holds 0xFFFFFFFF, in that order. False if they are needed but missing.
bool readZip64Extra(const uint8_t* extra, size_t len, DirEntry& e,
                    bool needSize, bool needCompressed, bool needOffset) {
    size_t p = 0;
    while (len - p >= 4) {
        const uint16_t id = rd16(extra + p), size = rd16(extra + p + 2);
        if (size > len - p - 4) return false;
        if (id == 0x0001) {
            const uint8_t* f = extra + p + 4;
            size_t used = 0;
            auto take = [&](uint64_t& v) {
                if (size - used < 8) return false;
                v = rd64(f + used);
                used += 8;
                return true;
            };
            return (!needSize || take(e.size)) && (!needCompressed || take(e.compressedSize))
                && (!needOffset || take(e.localOffset));
        }
        p += 4 + (size_t)size;
    }
    return false;
}

void findAesExtra(const uint8_t* extra, size_t len, std::vector<uint8_t>& out) {
    size_t p = 0;
    while (len - p >= 4) {
        const uint16_t id = rd16(extra + p), size = rd16(extra + p + 2);
        if (size > len - p - 4) return;
        if (id == 0x9901) {
            out.assign(extra + p, extra + p + 4 + size);
            return;
        }
        p += 4 + (size_t)size;
    }
}

// Where the archive bytes come from: a memory image or an open file. Both are
// read the same way (N bytes at a 64-bit offset, short reads fail), so the
// directory parser and the entry locator are shared. `size` is the real size of
// the archive; every offset and length is checked against it before it is used.
struct ByteSource {
    const uint8_t* mem = nullptr;     // memory mode
    std::ifstream* file = nullptr;    // file mode (positioned by read())
    uint64_t size = 0;

    bool read(uint64_t off, void* dst, size_t n) const {
        if (n == 0) return true;
        if (off > size || n > size - off) return false;
        if (mem) {
            std::memcpy(dst, mem + (size_t)off, n);
            return true;
        }
        if (!file) return false;
        file->clear();
        file->seekg((std::streamoff)off, std::ios::beg);
        if (!*file) return false;
        file->read((char*)dst, (std::streamsize)n);
        return (size_t)file->gcount() == n;
    }
};

// Largest central directory we will hold in memory (the directory is read in one
// piece after it has been checked against the real file size).
const uint64_t kMaxDirSize = 1024ull * 1024ull * 1024ull;

// Reads every central directory record (folders included). `zip64` is set when
// the archive uses Zip64 records or fields. On Corrupt from a damaged entry,
// `badName` holds that entry's name. Only the file tail (end of central
// directory, Zip64 locator and record) and the directory itself are read.
ZipError parseDirectory(const ByteSource& src, std::vector<DirEntry>& out, bool& zip64,
                        std::string& badName) {
    zip64 = false;
    const uint64_t zsize = src.size;
    if (zsize < 22) return ZipError::NotZip;

    // End of central directory: search backwards (it can be followed by a
    // comment of up to 65535 bytes).
    const size_t tailLen = (size_t)std::min<uint64_t>(zsize, 65535 + 22);
    const uint64_t tailStart = zsize - tailLen;
    std::vector<uint8_t> tail(tailLen);
    if (!src.read(tailStart, tail.data(), tailLen)) return ZipError::Corrupt;
    size_t eocdIdx = (size_t)-1;
    for (size_t back = 22; back <= tailLen; back++) {
        const size_t pos = tailLen - back;
        if (rd32(tail.data() + pos) == 0x06054b50u && (uint64_t)pos + 22 + rd16(tail.data() + pos + 20) <= tailLen) {
            eocdIdx = pos;
            break;
        }
    }
    if (eocdIdx == (size_t)-1) return ZipError::NotZip;
    const uint8_t* eocdp = tail.data() + eocdIdx;
    const uint64_t eocd = tailStart + eocdIdx;

    uint64_t total = rd16(eocdp + 10);
    uint64_t cdSize = rd32(eocdp + 12);
    uint64_t cdOff = rd32(eocdp + 16);

    // Zip64: a locator just before the end record points at the Zip64 end
    // record, whose 64-bit counts replace the 16/32-bit ones. Some tools
    // write it for small archives too.
    uint8_t loc[20];
    if (eocd >= 20) {
        if (!src.read(eocd - 20, loc, sizeof(loc))) return ZipError::Corrupt;
        if (rd32(loc) == 0x07064b50u) {
            const uint64_t recOff = rd64(loc + 8);
            uint8_t rec[56];
            if (recOff > zsize || zsize - recOff < 56 || !src.read(recOff, rec, sizeof(rec)) ||
                rd32(rec) != 0x06064b50u)
                return ZipError::Corrupt;
            total = rd64(rec + 32);
            cdSize = rd64(rec + 40);
            cdOff = rd64(rec + 48);
            zip64 = true;
        }
    }
    if (cdOff > zsize || cdSize > zsize - cdOff || total > cdSize / 46) return ZipError::Corrupt;
    if (cdSize > kMaxDirSize) return ZipError::TooLarge;

    // The directory, in one piece (its size is now known to fit inside the file).
    std::vector<uint8_t> cd((size_t)cdSize);
    if (!src.read(cdOff, cd.data(), cd.size())) return ZipError::Corrupt;
    const uint8_t* z = cd.data();
    size_t p = 0;
    const size_t end = cd.size();
    for (uint64_t i = 0;; i++) {
        if (i >= total) {
            // A non-Zip64 archive with more than 65535 entries has a wrapped
            // 16-bit count: keep going while another directory record follows.
            if (zip64 || end - p < 46 || rd32(z + p) != 0x02014b50u) break;
        } else if (end - p < 46 || rd32(z + p) != 0x02014b50u) {
            return ZipError::Corrupt;
        }
        DirEntry e;
        e.versionMadeBy = rd16(z + p + 4);
        e.versionNeeded = rd16(z + p + 6);
        e.flags = rd16(z + p + 8);
        e.method = rd16(z + p + 10);
        e.time = rd16(z + p + 12);
        e.date = rd16(z + p + 14);
        e.crc = rd32(z + p + 16);
        e.compressedSize = rd32(z + p + 20);
        e.size = rd32(z + p + 24);
        const uint16_t nlen = rd16(z + p + 28), elen = rd16(z + p + 30), clen = rd16(z + p + 32);
        e.internalAttr = rd16(z + p + 36);
        e.externalAttr = rd32(z + p + 38);
        e.localOffset = rd32(z + p + 42);
        const size_t need = 46 + (size_t)nlen + elen + clen;
        if (need > end - p) return ZipError::Corrupt;
        e.name.assign((const char*)(z + p + 46), nlen);
        const bool bigSize = e.size == 0xFFFFFFFFu, bigCompressed = e.compressedSize == 0xFFFFFFFFu,
                   bigOffset = e.localOffset == 0xFFFFFFFFu;
        if (bigSize || bigCompressed || bigOffset) {
            zip64 = true;
            if (!readZip64Extra(z + p + 46 + nlen, elen, e, bigSize, bigCompressed, bigOffset)) {
                badName = e.name;
                return ZipError::Corrupt;
            }
        }
        if (e.method == 99) findAesExtra(z + p + 46 + nlen, elen, e.aesExtra);
        p += need;
        out.push_back(std::move(e));
    }
    return ZipError::None;
}

// Same, for a zip image in memory.
ZipError parseDirectory(const uint8_t* z, size_t zsize, std::vector<DirEntry>& out, bool& zip64,
                        std::string& badName) {
    ByteSource src;
    src.mem = z;
    src.size = zsize;
    return parseDirectory(src, out, zip64, badName);
}

// Offset of an entry's data (after its local header), checked against the
// archive size. The 30-byte local header is the only thing read.
bool locateData(const ByteSource& src, uint64_t localOffset, uint64_t compressedSize, uint64_t& off) {
    if (localOffset > src.size || src.size - localOffset < 30) return false;
    uint8_t lh[30];
    if (!src.read(localOffset, lh, sizeof(lh))) return false;
    if (rd32(lh) != 0x04034b50u) return false;
    const uint64_t dataOff = localOffset + 30 + rd16(lh + 26) + rd16(lh + 28);
    if (dataOff > src.size || compressedSize > src.size - dataOff) return false;
    off = dataOff;
    return true;
}

bool locateData(const uint8_t* z, size_t zsize, const DirEntry& e, size_t& off) {
    ByteSource src;
    src.mem = z;
    src.size = zsize;
    uint64_t o = 0;
    if (!locateData(src, e.localOffset, e.compressedSize, o)) return false;
    off = (size_t)o;
    return true;
}

// Whole file into memory, 2 GB maximum.
ZipError readWholeFile(const std::filesystem::path& path, std::vector<uint8_t>& image) {
    image.clear();
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return ZipError::OpenFailed;
    const std::streamoff sz = f.tellg();
    if (sz < 0) return ZipError::OpenFailed;
    if (sz > kMaxZipSize) return ZipError::TooLarge;
    try {
        image.resize((size_t)sz);
    } catch (const std::bad_alloc&) {
        image.clear();
        return ZipError::TooLarge;
    }
    f.seekg(0);
    if (sz > 0 && !f.read((char*)image.data(), sz)) {
        image.clear();
        return ZipError::OpenFailed;
    }
    return ZipError::None;
}

// ---------------------------------------------------------------- deflate

const size_t kWindow = 32768;
const size_t kHashSize = 1 << 15;
const int kChain = 32;           // hash chain candidates examined per position
const uint32_t kNice = 128;      // stop searching at a match this long
const uint32_t kLazy = 32;       // no lazy lookahead after a match this long
const size_t kChunk = 65535;     // input bytes per block (a stored block holds at most this)

struct DeflTables {
    uint8_t lenSym[259];      // match length 3..258 -> length symbol - 257
    uint8_t distSym[512];     // see distSymbol()
    DeflTables() {
        std::memset(lenSym, 0, sizeof(lenSym));
        for (int s = 0; s < 29; s++) {
            const int hi = (s == 28) ? 258 : kLenBase[s] + (1 << kLenExtra[s]) - 1;
            for (int l = kLenBase[s]; l <= hi && l <= 258; l++) lenSym[l] = (uint8_t)s;
        }
        lenSym[258] = 28;
        std::memset(distSym, 0, sizeof(distSym));
        int s = 0;
        for (int x = 0; x < 32768; x++) {
            while (s < 29 && kDistBase[s + 1] - 1 <= x) s++;
            if (x < 256) distSym[x] = (uint8_t)s;
            else distSym[256 + (x >> 7)] = (uint8_t)s;
        }
    }
};

const DeflTables& deflTables() {
    static const DeflTables t;
    return t;
}

inline unsigned distSymbol(const DeflTables& t, unsigned d) {
    const unsigned x = d - 1;
    return x < 256 ? t.distSym[x] : t.distSym[256 + (x >> 7)];
}

// LSB-first bit writer into a growing vector.
class BitSink {
public:
    explicit BitSink(std::vector<uint8_t>& v) : v_(v) {}
    void put(uint32_t value, unsigned bits) {
        acc_ |= (uint64_t)value << n_;
        n_ += bits;
        if (n_ >= 32) {
            ensure(4);
            v_[pos_] = (uint8_t)acc_;
            v_[pos_ + 1] = (uint8_t)(acc_ >> 8);
            v_[pos_ + 2] = (uint8_t)(acc_ >> 16);
            v_[pos_ + 3] = (uint8_t)(acc_ >> 24);
            pos_ += 4;
            acc_ >>= 32;
            n_ -= 32;
        }
    }
    // Pads to a byte boundary and writes out every pending bit.
    void align() {
        while (n_ > 0) {
            ensure(1);
            v_[pos_++] = (uint8_t)acc_;
            acc_ >>= 8;
            n_ = n_ > 8 ? n_ - 8 : 0;
        }
        acc_ = 0;
    }
    void bytes(const uint8_t* p, size_t len) {
        if (!len) return;
        ensure(len);
        std::memcpy(&v_[pos_], p, len);
        pos_ += len;
    }
    uint64_t bitCount() const { return (uint64_t)pos_ * 8 + n_; }
    void finish() {
        align();
        v_.resize(pos_);
    }

private:
    void ensure(size_t extra) {
        if (pos_ + extra > v_.size()) v_.resize(std::max(v_.size() * 2, pos_ + extra + 64));
    }
    std::vector<uint8_t>& v_;
    size_t pos_ = 0;
    uint64_t acc_ = 0;
    unsigned n_ = 0;
};

// Canonical codes for `lens`, bit-reversed for LSB-first output.
void buildCodes(const uint8_t* lens, int n, uint16_t* codes) {
    unsigned count[16] = {0};
    for (int i = 0; i < n; i++) count[lens[i]]++;
    count[0] = 0;
    unsigned next[16], code = 0;
    next[0] = 0;
    for (int len = 1; len < 16; len++) {
        code = (code + count[len - 1]) << 1;
        next[len] = code;
    }
    for (int i = 0; i < n; i++) {
        codes[i] = lens[i] ? (uint16_t)reverseBits(next[lens[i]]++, lens[i]) : (uint16_t)0;
    }
}

// Length-limited Huffman code lengths for freq[0..n) (n <= 288). A single used
// symbol gets a second dummy symbol so the code is complete; no used symbol
// leaves all lengths zero.
void buildLengths(const uint32_t* freq, int n, int maxLen, uint8_t* lens) {
    std::memset(lens, 0, (size_t)n);
    int idx[288];
    int m = 0;
    for (int i = 0; i < n; i++)
        if (freq[i]) idx[m++] = i;
    if (m == 0) return;
    if (m == 1) {
        lens[idx[0]] = 1;
        lens[idx[0] == 0 ? 1 : 0] = 1;
        return;
    }
    std::sort(idx, idx + m, [&](int a, int b) { return freq[a] != freq[b] ? freq[a] < freq[b] : a < b; });

    // Two-queue Huffman construction on the sorted leaves.
    uint64_t w[576];
    int parent[576];
    int depth[576];
    for (int i = 0; i < m; i++) w[i] = freq[idx[i]];
    int li = 0, ni = m, next = m;
    for (int k = 0; k < m - 1; k++) {
        int a, b;
        if (li < m && (ni >= next || w[li] <= w[ni])) a = li++; else a = ni++;
        if (li < m && (ni >= next || w[li] <= w[ni])) b = li++; else b = ni++;
        w[next] = w[a] + w[b];
        parent[a] = parent[b] = next;
        next++;
    }
    depth[next - 1] = 0;
    for (int k = next - 2; k >= 0; k--) depth[k] = depth[parent[k]] + 1;

    // Clamp to maxLen and repair the Kraft sum (as miniz and zlib do).
    int numCodes[17] = {0};
    for (int i = 0; i < m; i++) numCodes[std::min(depth[i], maxLen)]++;
    uint64_t total = 0;
    for (int l = maxLen; l > 0; l--) total += (uint64_t)numCodes[l] << (maxLen - l);
    while (total != (1ull << maxLen)) {
        numCodes[maxLen]--;
        for (int l = maxLen - 1; l > 0; l--) {
            if (numCodes[l]) {
                numCodes[l]--;
                numCodes[l + 1] += 2;
                break;
            }
        }
        total--;
    }
    // Least frequent symbols (front of idx) get the longest codes.
    int k = 0;
    for (int l = maxLen; l >= 1; l--)
        for (int c = 0; c < numCodes[l]; c++) lens[idx[k++]] = (uint8_t)l;
}

struct FixedCodes {
    uint8_t litLen[288];
    uint16_t litCode[288];
    uint8_t distLen[30];
    uint16_t distCode[30];
    FixedCodes() {
        int i = 0;
        for (; i < 144; i++) litLen[i] = 8;
        for (; i < 256; i++) litLen[i] = 9;
        for (; i < 280; i++) litLen[i] = 7;
        for (; i < 288; i++) litLen[i] = 8;
        buildCodes(litLen, 288, litCode);
        for (i = 0; i < 30; i++) distLen[i] = 5;
        buildCodes(distLen, 30, distCode);
    }
};

const FixedCodes& fixedCodes() {
    static const FixedCodes f;
    return f;
}

struct ClTok { uint8_t sym, extra; };

// Run-length encodes a code length sequence with symbols 16/17/18.
size_t rleLengths(const uint8_t* arr, size_t total, ClTok* toks) {
    size_t nt = 0, i = 0;
    while (i < total) {
        const uint8_t v = arr[i];
        size_t run = 1;
        while (i + run < total && arr[i + run] == v) run++;
        if (v == 0) {
            if (run >= 11) {
                const size_t r = std::min<size_t>(run, 138);
                toks[nt++] = {18, (uint8_t)(r - 11)};
                i += r;
            } else if (run >= 3) {
                toks[nt++] = {17, (uint8_t)(run - 3)};
                i += run;
            } else {
                for (size_t k = 0; k < run; k++) toks[nt++] = {0, 0};
                i += run;
            }
        } else {
            toks[nt++] = {v, 0};
            size_t rest = run - 1;
            while (rest >= 3) {
                const size_t r = std::min<size_t>(rest, 6);
                toks[nt++] = {16, (uint8_t)(r - 3)};
                rest -= r;
            }
            for (size_t k = 0; k < rest; k++) toks[nt++] = {v, 0};
            i += run;
        }
    }
    return nt;
}

void emitTokens(BitSink& sink, const DeflTables& T, const uint16_t* tv, const uint16_t* td, size_t nt,
                const uint16_t* litCode, const uint8_t* litLen, const uint16_t* distCode, const uint8_t* distLen) {
    for (size_t i = 0; i < nt; i++) {
        if (td[i] == 0) {
            sink.put(litCode[tv[i]], litLen[tv[i]]);
        } else {
            const unsigned len = tv[i], d = td[i];
            const unsigned ls = T.lenSym[len];
            sink.put(litCode[257 + ls], litLen[257 + ls]);
            if (kLenExtra[ls]) sink.put(len - kLenBase[ls], kLenExtra[ls]);
            const unsigned ds = distSymbol(T, d);
            sink.put(distCode[ds], distLen[ds]);
            if (kDistExtra[ds]) sink.put(d - kDistBase[ds], kDistExtra[ds]);
        }
    }
    sink.put(litCode[256], litLen[256]);
}

class Matcher {
public:
    Matcher(const uint8_t* in, size_t n) : in_(in), n_(n), head_(kHashSize, -1), prev_(kWindow, 0) {}

    // Longest match at `pos` (not extending past chunkEnd), nearest first, and
    // then records `pos` in the hash chains. Returns 0 for no worthwhile match.
    uint32_t find(size_t pos, size_t chunkEnd, uint32_t& bestDist) {
        bestDist = 0;
        if (pos + 3 > n_) return 0;
        const uint32_t h = hash(pos);
        int32_t cand = head_[h];
        const size_t maxLen = std::min<size_t>(258, chunkEnd - pos);
        uint32_t cur = 2;
        if (maxLen >= 3) {
            const uint8_t* p = in_ + pos;
            int chain = kChain;
            while (cand >= 0 && chain-- > 0) {
                const size_t dist = pos - (size_t)cand;
                if (dist > kWindow) break;
                const uint8_t* q = in_ + cand;
                if (q[cur] == p[cur] && q[0] == p[0] && q[1] == p[1]) {
                    uint32_t l = 2;
                    while (l < maxLen && q[l] == p[l]) l++;
                    if (l > cur) {
                        cur = l;
                        bestDist = (uint32_t)dist;
                        if (l >= maxLen || l >= kNice) break;
                    }
                }
                const int32_t nx = prev_[(size_t)cand & (kWindow - 1)];
                if (nx >= cand) break;
                cand = nx;
            }
        }
        prev_[pos & (kWindow - 1)] = head_[h];
        head_[h] = (int32_t)pos;
        if (cur < 3 || (cur == 3 && bestDist > 4096)) return 0;
        return cur;
    }

    void insert(size_t pos) {
        if (pos + 3 > n_) return;
        const uint32_t h = hash(pos);
        prev_[pos & (kWindow - 1)] = head_[h];
        head_[h] = (int32_t)pos;
    }

private:
    uint32_t hash(size_t p) const {
        const uint32_t v = (uint32_t)in_[p] | ((uint32_t)in_[p + 1] << 8) | ((uint32_t)in_[p + 2] << 16);
        return (v * 0x9E3779B1u) >> 17;
    }
    const uint8_t* in_;
    size_t n_;
    std::vector<int32_t> head_;
    std::vector<int32_t> prev_;
};

bool deflateImpl(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out) {
    const DeflTables& T = deflTables();
    const FixedCodes& F = fixedCodes();
    out.assign(std::min<size_t>(inSize / 2 + 256, (size_t)1 << 20), 0);
    BitSink sink(out);

    const bool matchable = inSize <= (size_t)0x7FFFFFF0;   // positions are held as int32
    std::unique_ptr<Matcher> matcher;
    std::vector<uint16_t> tv, td;
    if (matchable && inSize > 0) {
        matcher.reset(new Matcher(in, inSize));
        tv.resize(kChunk + 1);
        td.resize(kChunk + 1);
    }

    size_t start = 0;
    do {
        const size_t end = std::min(inSize, start + kChunk);
        const size_t n = end - start;
        const bool last = end == inSize;
        size_t nt = 0;

        if (matcher && n > 0) {
            size_t pos = start;
            uint32_t curLen = 0, curDist = 0;
            bool have = false;
            while (pos < end) {
                if (!have) curLen = matcher->find(pos, end, curDist);
                have = false;
                if (curLen >= 3) {
                    if (curLen < kLazy && pos + 1 < end) {
                        uint32_t nDist = 0;
                        const uint32_t nLen = matcher->find(pos + 1, end, nDist);
                        if (nLen > curLen) {
                            tv[nt] = in[pos]; td[nt++] = 0;
                            pos++;
                            curLen = nLen;
                            curDist = nDist;
                            have = true;
                            continue;
                        }
                        tv[nt] = (uint16_t)curLen; td[nt++] = (uint16_t)curDist;
                        for (size_t k = pos + 2; k < pos + curLen; k++) matcher->insert(k);
                    } else {
                        tv[nt] = (uint16_t)curLen; td[nt++] = (uint16_t)curDist;
                        for (size_t k = pos + 1; k < pos + curLen; k++) matcher->insert(k);
                    }
                    pos += curLen;
                } else {
                    tv[nt] = in[pos]; td[nt++] = 0;
                    pos++;
                }
            }
        } else {
            // No matching (empty chunk or huge input): literals only.
            tv.resize(kChunk + 1);
            td.resize(kChunk + 1);
            for (size_t i = start; i < end; i++) { tv[nt] = in[i]; td[nt++] = 0; }
        }

        // Symbol statistics.
        uint32_t litFreq[288] = {0}, distFreq[30] = {0};
        uint64_t extraBits = 0;
        for (size_t i = 0; i < nt; i++) {
            if (td[i] == 0) {
                litFreq[tv[i]]++;
            } else {
                const unsigned ls = T.lenSym[tv[i]];
                litFreq[257 + ls]++;
                const unsigned ds = distSymbol(T, td[i]);
                distFreq[ds]++;
                extraBits += kLenExtra[ls] + kDistExtra[ds];
            }
        }
        litFreq[256] = 1;

        // Fixed-Huffman cost.
        uint64_t fixedBits = 3 + extraBits;
        for (int s = 0; s < 286; s++) fixedBits += (uint64_t)litFreq[s] * F.litLen[s];
        for (int s = 0; s < 30; s++) fixedBits += (uint64_t)distFreq[s] * 5;

        // Dynamic-Huffman tables and cost.
        uint8_t litLen[288] = {0}, distLen[30] = {0}, clLen[19] = {0};
        uint16_t litCode[288], distCode[30], clCode[19];
        buildLengths(litFreq, 286, 15, litLen);
        buildLengths(distFreq, 30, 15, distLen);
        {
            int used = 0;
            for (int s = 0; s < 30; s++) used += distFreq[s] != 0;
            if (used == 0) { distLen[0] = 1; distLen[1] = 1; }
        }
        buildCodes(litLen, 286, litCode);
        buildCodes(distLen, 30, distCode);
        int hlit = 286;
        while (hlit > 257 && litLen[hlit - 1] == 0) hlit--;
        int hdist = 30;
        while (hdist > 1 && distLen[hdist - 1] == 0) hdist--;
        uint8_t seq[286 + 30];
        std::memcpy(seq, litLen, (size_t)hlit);
        std::memcpy(seq + hlit, distLen, (size_t)hdist);
        ClTok toks[286 + 30];
        const size_t nToks = rleLengths(seq, (size_t)(hlit + hdist), toks);
        uint32_t clFreq[19] = {0};
        for (size_t i = 0; i < nToks; i++) clFreq[toks[i].sym]++;
        buildLengths(clFreq, 19, 7, clLen);
        buildCodes(clLen, 19, clCode);
        static const uint8_t clOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        int hclen = 19;
        while (hclen > 4 && clLen[clOrder[hclen - 1]] == 0) hclen--;
        uint64_t dynBits = 3 + 14 + 3 * (uint64_t)hclen + extraBits;
        for (size_t i = 0; i < nToks; i++) {
            dynBits += clLen[toks[i].sym];
            dynBits += toks[i].sym == 16 ? 2 : toks[i].sym == 17 ? 3 : toks[i].sym == 18 ? 7 : 0;
        }
        for (int s = 0; s < 286; s++) dynBits += (uint64_t)litFreq[s] * litLen[s];
        for (int s = 0; s < 30; s++) dynBits += (uint64_t)distFreq[s] * distLen[s];

        // Stored cost, with the alignment padding it would need here.
        const uint64_t afterHeader = sink.bitCount() + 3;
        const uint64_t storedBits = 3 + ((8 - (afterHeader & 7)) & 7) + 32 + 8 * (uint64_t)n;

        const uint32_t bfinal = last ? 1u : 0u;
        if (storedBits < fixedBits && storedBits < dynBits) {
            sink.put(bfinal, 3);
            sink.align();
            uint8_t hdr[4] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)~n, (uint8_t)(~n >> 8)};
            sink.bytes(hdr, 4);
            sink.bytes(in + start, n);
        } else if (dynBits < fixedBits) {
            sink.put(bfinal | (2u << 1), 3);
            sink.put((uint32_t)(hlit - 257), 5);
            sink.put((uint32_t)(hdist - 1), 5);
            sink.put((uint32_t)(hclen - 4), 4);
            for (int i = 0; i < hclen; i++) sink.put(clLen[clOrder[i]], 3);
            for (size_t i = 0; i < nToks; i++) {
                sink.put(clCode[toks[i].sym], clLen[toks[i].sym]);
                if (toks[i].sym == 16) sink.put(toks[i].extra, 2);
                else if (toks[i].sym == 17) sink.put(toks[i].extra, 3);
                else if (toks[i].sym == 18) sink.put(toks[i].extra, 7);
            }
            emitTokens(sink, T, tv.data(), td.data(), nt, litCode, litLen, distCode, distLen);
        } else {
            sink.put(bfinal | (1u << 1), 3);
            emitTokens(sink, T, tv.data(), td.data(), nt, F.litCode, F.litLen, F.distCode, F.distLen);
        }
        start = end;
    } while (start < inSize);

    sink.finish();
    return true;
}

// Local time as DOS date and time.
void dosNow(uint16_t& dosTime, uint16_t& dosDate) {
    const std::time_t t = std::time(nullptr);
    std::tm tmv{};
#if defined(_WIN32)
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    int year = tmv.tm_year + 1900;
    if (year < 1980) year = 1980;
    if (year > 2107) year = 2107;
    dosDate = (uint16_t)(((year - 1980) << 9) | ((tmv.tm_mon + 1) << 5) | tmv.tm_mday);
    dosTime = (uint16_t)((tmv.tm_hour << 11) | (tmv.tm_min << 5) | (tmv.tm_sec / 2));
}

} // namespace

// ---------------------------------------------------------------- public: text, crc, inflate, deflate

const char* zipErrorText(ZipError e) {
    switch (e) {
    case ZipError::None:              return "no error";
    case ZipError::OpenFailed:        return "the file could not be opened";
    case ZipError::TooLarge:          return "the zip or the file in it is too large";
    case ZipError::NotZip:            return "the file is not a zip archive";
    case ZipError::Corrupt:           return "the zip archive is damaged";
    case ZipError::NoEntry:           return "the zip holds no usable file";
    case ZipError::Encrypted:         return "the file in the zip is encrypted";
    case ZipError::UnsupportedMethod: return "the file in the zip uses an unsupported compression method (only Stored and Deflate are supported)";
    case ZipError::BadData:           return "the compressed data in the zip is damaged";
    case ZipError::CrcMismatch:       return "the file in the zip failed its CRC check";
    case ZipError::BadName:           return "the file name is not allowed in a zip (empty, too long, absolute, ends in a separator or contains \"..\")";
    case ZipError::WriteFailed:       return "the zip could not be written";
    }
    return "unknown zip error";
}

const char* zipMethodName(uint16_t method) {
    // APPNOTE 4.4.5 and WinZip's additions
    switch (method) {
    case 0:  return "Stored";
    case 1:  return "Shrink";
    case 2: case 3: case 4: case 5: return "Reduce";
    case 6:  return "Implode";
    case 8:  return "Deflate";
    case 9:  return "Deflate64";
    case 10: return "PKWARE DCL Implode";
    case 12: return "bzip2";
    case 14: return "LZMA";
    case 16: return "IBM z/OS CMPSC";
    case 18: return "IBM TERSE";
    case 19: return "IBM LZ77";
    case 20: case 93: return "Zstandard";
    case 94: return "MP3";
    case 95: return "XZ";
    case 96: return "JPEG";
    case 97: return "WavPack";
    case 98: return "PPMd";
    case 99: return "AES encryption";
    default: return nullptr;
    }
}

uint32_t zipCrc32Update(uint32_t previous, const uint8_t* data, size_t size) {
    // Slicing-by-8 tables, built once; thread-safe initialisation (see fixedTables).
    static const struct Tables {
        uint32_t t[8][256];
        Tables() {
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t c = i;
                for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                t[0][i] = c;
            }
            for (uint32_t i = 0; i < 256; i++)
                for (int k = 1; k < 8; k++) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
        }
    } T;
    uint32_t c = previous ^ 0xFFFFFFFFu;
    while (size >= 8) {
        const uint32_t a = c ^ ((uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24));
        const uint32_t b = (uint32_t)data[4] | ((uint32_t)data[5] << 8) | ((uint32_t)data[6] << 16) | ((uint32_t)data[7] << 24);
        c = T.t[7][a & 0xFF] ^ T.t[6][(a >> 8) & 0xFF] ^ T.t[5][(a >> 16) & 0xFF] ^ T.t[4][a >> 24] ^
            T.t[3][b & 0xFF] ^ T.t[2][(b >> 8) & 0xFF] ^ T.t[1][(b >> 16) & 0xFF] ^ T.t[0][b >> 24];
        data += 8;
        size -= 8;
    }
    while (size--) c = T.t[0][(c ^ *data++) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

uint32_t zipCrc32(const uint8_t* data, size_t size) {
    return zipCrc32Update(0, data, size);
}

bool zipInflate(const uint8_t* in, size_t inSize, uint8_t* out, size_t outSize) {
    size_t consumed = 0;
    return zipInflate(in, inSize, out, outSize, consumed);
}

bool zipInflate(const uint8_t* in, size_t inSize, uint8_t* out, size_t outSize,
                size_t& consumed) {
    Inflater s{in, inSize, 0, 0, 0, out, outSize, 0};
    uint32_t last, type;
    do {
        if (!getBits(s, 1, last) || !getBits(s, 2, type)) return false;
        if (type == 0) {
            // Drop the rest of the current byte and hand back whole buffered bytes.
            s.inPos -= (s.cnt & ~7u) >> 3;
            s.bits = 0;
            s.cnt = 0;
            if (s.inSize - s.inPos < 4) return false;
            const uint32_t len = rd16(in + s.inPos), nlen = rd16(in + s.inPos + 2);
            s.inPos += 4;
            if ((len ^ 0xFFFFu) != nlen) return false;
            if (len > s.inSize - s.inPos || len > outSize - s.op) return false;
            if (len) std::memcpy(out + s.op, in + s.inPos, len);
            s.inPos += len;
            s.op += len;
        } else if (type == 1) {
            const FixedTables& t = fixedTables();
            if (!inflateCodes(s, t.lit, t.dist)) return false;
        } else if (type == 2) {
            if (!inflateDynamic(s)) return false;
        } else {
            return false;
        }
    } while (!last);
    if (s.op != outSize) return false;
    consumed = s.inPos - (s.cnt >> 3);
    return true;
}

bool zipDeflate(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out) {
    if (!in && inSize) return false;
    try {
        if (!deflateImpl(in, inSize, out)) {
            out.clear();
            return false;
        }
        return true;
    } catch (const std::bad_alloc&) {
        out.clear();
        return false;
    }
}

// ---------------------------------------------------------------- ZipArchive

void ZipArchive::close() {
    image_.clear();
    image_.shrink_to_fit();
    if (file_.is_open()) file_.close();
    file_.clear();
    size_ = 0;
    entries_.clear();
    error_ = ZipError::None;
    errorEntry_.clear();
    errorMethod_ = 0;
}

bool ZipArchive::open(const std::filesystem::path& zipPath) {
    close();
    file_.open(zipPath, std::ios::binary | std::ios::in);
    if (!file_.is_open()) return fail(ZipError::OpenFailed);
    file_.seekg(0, std::ios::end);
    const std::streamoff sz = file_.tellg();
    if (!file_ || sz < 0) {
        close();
        return fail(ZipError::OpenFailed);
    }
    size_ = (uint64_t)sz;
    return parse();
}

bool ZipArchive::openMemory(const uint8_t* data, size_t size) {
    close();
    if (!data && size) return fail(ZipError::NotZip);
    if (size > (size_t)kMaxZipSize) return fail(ZipError::TooLarge);
    try {
        image_.assign(data, data + size);
    } catch (const std::bad_alloc&) {
        image_.clear();
        return fail(ZipError::TooLarge);
    }
    size_ = image_.size();
    return parse();
}

bool ZipArchive::fail(ZipError e, const ZipEntry* entry) {
    error_ = e;
    errorEntry_ = entry ? entry->name : std::string();
    errorMethod_ = entry ? entry->method : 0;
    return false;
}

std::string ZipArchive::errorText() const {
    if (error_ == ZipError::UnsupportedMethod) {
        const char* name = zipMethodName(errorMethod_);
        return (errorEntry_.empty() ? std::string("the file") : errorEntry_) + " is compressed with " +
               (name ? name : "an unknown method") + " (method " + std::to_string(errorMethod_) +
               "); only Stored and Deflate are supported";
    }
    std::string text = zipErrorText(error_);
    if (!errorEntry_.empty()) text += " (" + errorEntry_ + ")";
    return text;
}

bool ZipArchive::parse() {
    std::vector<DirEntry> dir;
    bool zip64 = false;
    std::string badName;
    ZipError err = ZipError::None;
    try {
        ByteSource src;
        if (file_.is_open()) src.file = &file_; else src.mem = image_.data();
        src.size = size_;
        err = parseDirectory(src, dir, zip64, badName);
    } catch (const std::bad_alloc&) {
        err = ZipError::TooLarge;
    }
    if (err == ZipError::None) {
        try {
            entries_.reserve(dir.size());
            for (DirEntry& d : dir) {
                if (!d.name.empty() && (d.name.back() == '/' || d.name.back() == '\\')) continue;   // folder
                ZipEntry e;
                e.name = std::move(d.name);
                e.crc = d.crc;
                e.size = d.size;
                e.compressedSize = d.compressedSize;
                e.method = d.method;
                e.encrypted = (d.flags & 1) != 0 || d.method == 99;   // 99 = WinZip AES
                e.localOffset = d.localOffset;
                entries_.push_back(std::move(e));
            }
        } catch (const std::bad_alloc&) {
            err = ZipError::TooLarge;
        }
    }
    if (err != ZipError::None) {
        // A failed open leaves the archive empty, keeping only the reason.
        image_.clear();
        image_.shrink_to_fit();
        if (file_.is_open()) file_.close();
        file_.clear();
        size_ = 0;
        entries_.clear();
        error_ = err;
        errorEntry_ = badName;
        errorMethod_ = 0;
        return false;
    }
    error_ = ZipError::None;
    errorEntry_.clear();
    return true;
}

const ZipEntry* ZipArchive::find(std::string_view name) const {
    for (const ZipEntry& e : entries_)
        if (equalsPath(e.name, name)) return &e;
    if (name.find_first_of("/\\") == std::string_view::npos)
        for (const ZipEntry& e : entries_)
            if (equalsPath(baseName(e.name), name)) return &e;
    return nullptr;
}

const ZipEntry* ZipArchive::findCrc(uint32_t crc) const {
    for (const ZipEntry& e : entries_)
        if (e.crc == crc) return &e;
    return nullptr;
}

bool ZipArchive::read(const ZipEntry& e, std::vector<uint8_t>& out) {
    if (e.encrypted) return fail(ZipError::Encrypted, &e);
    if (e.method != 0 && e.method != 8) return fail(ZipError::UnsupportedMethod, &e);
    if (e.size > kMaxEntrySize) return fail(ZipError::TooLarge, &e);

    // Local header: its name and extra field lengths can differ from the
    // central directory's, so the data offset comes from here.
    ByteSource src;
    if (file_.is_open()) src.file = &file_; else src.mem = image_.data();
    src.size = size_;
    if (!src.mem && !src.file) return fail(ZipError::OpenFailed, &e);   // not open
    uint64_t dataOff = 0;
    if (!locateData(src, e.localOffset, e.compressedSize, dataOff)) return fail(ZipError::Corrupt, &e);
    const size_t size = (size_t)e.size, csize = (size_t)e.compressedSize;

    // Validate before allocating: a hostile directory must not make us reserve
    // memory the data could never fill (Deflate expands at most 1032:1).
    if (e.method == 0) {
        if (e.compressedSize != e.size) return fail(ZipError::Corrupt, &e);
    } else if ((uint64_t)e.size > (uint64_t)e.compressedSize * 1032u + 64u) {
        return fail(ZipError::BadData, &e);
    }
    // The compressed bytes: used in place for a memory image, read from the
    // file otherwise (their size is already checked against the real file size;
    // the cap keeps a hostile directory from asking for gigabytes).
    std::vector<uint8_t> packed;
    const uint8_t* data = nullptr;
    if (src.mem) {
        data = src.mem + (size_t)dataOff;
    } else {
        if (e.compressedSize > 2ull * kMaxEntrySize) return fail(ZipError::TooLarge, &e);
        try {
            packed.resize(csize);
        } catch (const std::bad_alloc&) {
            return fail(ZipError::TooLarge, &e);
        }
        if (!src.read(dataOff, packed.data(), csize)) return fail(ZipError::Corrupt, &e);
        data = packed.data();
    }

    std::vector<uint8_t> result;
    try {
        result.resize(size);
    } catch (const std::bad_alloc&) {
        return fail(ZipError::TooLarge, &e);
    }
    if (e.method == 0) {
        if (size) std::memcpy(result.data(), data, size);
    } else if (size == 0 && csize == 0) {
        // empty entry with no stream at all: accepted as empty
    } else if (!zipInflate(data, csize, result.data(), size)) {
        return fail(ZipError::BadData, &e);
    }
    if (zipCrc32(result.data(), result.size()) != e.crc) return fail(ZipError::CrcMismatch, &e);

    out = std::move(result);
    error_ = ZipError::None;
    errorEntry_.clear();
    return true;
}

// ---------------------------------------------------------------- ROM helpers

namespace {

bool readRom(ZipArchive& zip, const std::vector<std::string>& extensions,
             std::vector<uint8_t>& out, std::string* entryName, ZipError* error, std::string* errorText) {
    // First entry with a wanted extension, else the largest; encrypted entries
    // are passed over while there is another choice.
    const ZipEntry* chosen = nullptr;
    for (const ZipEntry& e : zip.entries()) {
        if (e.encrypted) continue;
        for (const std::string& ext : extensions)
            if (endsWithNoCase(e.name, ext)) { chosen = &e; break; }
        if (chosen) break;
    }
    if (!chosen)
        for (const ZipEntry& e : zip.entries())
            if (!e.encrypted && (!chosen || e.size > chosen->size)) chosen = &e;
    if (!chosen && !zip.entries().empty()) chosen = &zip.entries().front();   // all encrypted: say so
    if (!chosen) {
        if (error) *error = ZipError::NoEntry;
        if (errorText) *errorText = zipErrorText(ZipError::NoEntry);
        return false;
    }
    if (!zip.read(*chosen, out)) {
        if (error) *error = zip.error();
        if (errorText) *errorText = zip.errorText();
        return false;
    }
    if (entryName) *entryName = chosen->name;
    if (error) *error = ZipError::None;
    if (errorText) errorText->clear();
    return true;
}

} // namespace

bool zipReadRomFromMemory(const uint8_t* z, size_t zsize, const std::vector<std::string>& extensions,
                          std::vector<uint8_t>& out, std::string* entryName, ZipError* error,
                          std::string* errorText) {
    ZipArchive zip;
    if (!zip.openMemory(z, zsize)) {
        if (error) *error = zip.error();
        if (errorText) *errorText = zip.errorText();
        return false;
    }
    return readRom(zip, extensions, out, entryName, error, errorText);
}

bool zipReadRom(const std::filesystem::path& zipPath, const std::vector<std::string>& extensions,
                std::vector<uint8_t>& out, std::string* entryName, ZipError* error, std::string* errorText) {
    ZipArchive zip;
    if (!zip.open(zipPath)) {
        if (error) *error = zip.error();
        if (errorText) *errorText = zip.errorText();
        return false;
    }
    return readRom(zip, extensions, out, entryName, error, errorText);
}

// ---------------------------------------------------------------- ZipWriter

namespace {

// Rejects names a zip should not hold: empty, over 65535 bytes, ending in a
// separator, absolute ("/x", "\x", "C:x") or containing a ".." component.
bool nameAllowed(std::string_view n) {
    if (n.empty() || n.size() > 65535) return false;
    if (n.back() == '/' || n.back() == '\\') return false;
    if (n.front() == '/' || n.front() == '\\') return false;
    if (n.size() >= 2 && n[1] == ':' &&
        ((n[0] >= 'A' && n[0] <= 'Z') || (n[0] >= 'a' && n[0] <= 'z'))) return false;
    if (n.find('\0') != std::string_view::npos) return false;
    size_t i = 0;
    while (i <= n.size()) {
        size_t j = n.find_first_of("/\\", i);
        if (j == std::string_view::npos) j = n.size();
        if (n.substr(i, j - i) == "..") return false;
        i = j + 1;
    }
    return true;
}

} // namespace

struct ZipWriter::Impl {
    struct Rec {
        std::string name;
        uint16_t versionMadeBy = 20, versionNeeded = 20, flags = 0, method = 0, time = 0, date = 0, internalAttr = 0;
        uint32_t externalAttr = 0, crc = 0;
        uint64_t size = 0, compressedSize = 0;
        bool fromImage = false;         // compressed bytes are image[imageOff ...]
        size_t imageOff = 0;
        std::vector<uint8_t> data;      // compressed bytes of a new entry
        std::vector<uint8_t> extra;     // WinZip AES field of a carried-over entry
        bool descriptor = false;        // carried-over encrypted entry that had a data descriptor
        const uint8_t* bytes(const std::vector<uint8_t>& image) const {
            return fromImage ? image.data() + imageOff : data.data();
        }
    };

    std::filesystem::path path;
    bool opened = false;
    std::vector<uint8_t> image;
    std::vector<Rec> recs;
    ZipError error = ZipError::None;
    std::string detail;

    bool fail(ZipError e, const char* why = nullptr) {
        error = e;
        detail = why ? why : "";
        return false;
    }
    void reset() {
        path.clear();
        opened = false;
        image.clear();
        image.shrink_to_fit();
        recs.clear();
        error = ZipError::None;
        detail.clear();
    }

    bool load(const std::filesystem::path& zipPath) {
        std::vector<DirEntry> dir;
        const ZipError re = readWholeFile(zipPath, image);
        if (re != ZipError::None) return fail(re);
        bool zip64 = false;
        std::string badName;
        const ZipError pe = parseDirectory(image.data(), image.size(), dir, zip64, badName);
        if (pe != ZipError::None) return fail(pe, badName.empty() ? nullptr : badName.c_str());
        if (zip64) return fail(ZipError::TooLarge, "the existing zip uses Zip64 fields, which cannot be rewritten");
        if (dir.size() > 65535) return fail(ZipError::TooLarge);
        recs.reserve(dir.size());
        for (DirEntry& d : dir) {
            size_t off = 0;
            if (!locateData(image.data(), image.size(), d, off)) return fail(ZipError::Corrupt, d.name.c_str());
            if (d.name.size() > 65535) return fail(ZipError::Corrupt);
            Rec r;
            r.name = std::move(d.name);
            r.versionMadeBy = d.versionMadeBy;
            r.versionNeeded = d.versionNeeded;
            r.descriptor = (d.flags & 8) != 0 && (d.flags & 1) != 0;
            // Bit 3 (sizes in a data descriptor) is dropped because the local header will
            // carry the real sizes, except for traditionally encrypted entries whose check
            // byte depends on it.
            r.flags = r.descriptor ? d.flags : (uint16_t)(d.flags & ~8u);
            r.method = d.method;
            r.time = d.time;
            r.date = d.date;
            r.internalAttr = d.internalAttr;
            r.externalAttr = d.externalAttr;
            r.crc = d.crc;
            r.size = d.size;
            r.compressedSize = d.compressedSize;
            r.fromImage = true;
            r.imageOff = off;
            r.extra = std::move(d.aesExtra);
            recs.push_back(std::move(r));
        }
        return true;
    }
};

ZipWriter::ZipWriter() : impl_(new Impl) {}
ZipWriter::~ZipWriter() = default;

ZipError ZipWriter::error() const { return impl_->error; }

std::string ZipWriter::errorText() const {
    std::string text = zipErrorText(impl_->error);
    if (!impl_->detail.empty()) text += " (" + impl_->detail + ")";
    return text;
}

bool ZipWriter::open(const std::filesystem::path& zipPath, ZipWriteMode mode) {
    Impl& d = *impl_;
    d.reset();
    try {
        d.path = zipPath;
        if (mode == ZipWriteMode::Append) {
            std::error_code ec;
            const bool exists = std::filesystem::exists(zipPath, ec);
            if (ec) return d.fail(ZipError::OpenFailed);
            if (exists) {
                if (!d.load(zipPath)) {
                    const ZipError e = d.error;
                    const std::string why = d.detail;
                    d.reset();
                    d.error = e;
                    d.detail = why;
                    return false;
                }
            }
        }
    } catch (const std::bad_alloc&) {
        d.reset();
        return d.fail(ZipError::TooLarge);
    }
    d.opened = true;
    return true;
}

bool ZipWriter::add(std::string_view name, const uint8_t* data, size_t size) {
    Impl& d = *impl_;
    if (!d.opened) return d.fail(ZipError::OpenFailed, "the writer is not open");
    if (!nameAllowed(name)) return d.fail(ZipError::BadName);
    if (!data && size) return d.fail(ZipError::BadData);
    if ((uint64_t)size > 0xFFFFFFFEull) return d.fail(ZipError::TooLarge);
    try {
        Impl::Rec r;
        r.name.assign(name);
        std::replace(r.name.begin(), r.name.end(), '\\', '/');
        bool ascii = true;
        for (char c : r.name)
            if ((unsigned char)c >= 0x80) { ascii = false; break; }
        r.flags = ascii ? 0 : 0x0800;
        r.size = size;
        r.crc = zipCrc32(data, size);
        dosNow(r.time, r.date);

        std::vector<uint8_t> packed;
        bool deflated = false;
        if (size > 0) {
            if (!zipDeflate(data, size, packed)) return d.fail(ZipError::TooLarge, "out of memory");
            deflated = packed.size() < size;
        }
        if (deflated) {
            r.method = 8;
            r.data = std::move(packed);
        } else {
            r.method = 0;
            r.data.assign(data, data + size);
        }
        r.compressedSize = r.data.size();
        if (r.compressedSize > 0xFFFFFFFEull) return d.fail(ZipError::TooLarge);

        size_t at = d.recs.size();
        for (size_t i = 0; i < d.recs.size(); i++) {
            if (equalsPath(d.recs[i].name, r.name)) {
                if (at == d.recs.size()) at = i;
                else { d.recs.erase(d.recs.begin() + (std::ptrdiff_t)i); i--; }
            }
        }
        if (at == d.recs.size()) d.recs.push_back(std::move(r));
        else d.recs[at] = std::move(r);
    } catch (const std::bad_alloc&) {
        return d.fail(ZipError::TooLarge, "out of memory");
    }
    d.error = ZipError::None;
    d.detail.clear();
    return true;
}

bool ZipWriter::close() {
    Impl& d = *impl_;
    if (!d.opened) return d.fail(ZipError::OpenFailed, "the writer is not open");

    // Limits of the non-Zip64 format.
    if (d.recs.size() > 65535) return d.fail(ZipError::TooLarge, "more than 65535 entries");
    uint64_t total = 22;
    for (const Impl::Rec& r : d.recs) {
        if (r.size > 0xFFFFFFFEull || r.compressedSize > 0xFFFFFFFEull)
            return d.fail(ZipError::TooLarge, r.name.c_str());
        total += 30 + r.name.size() + r.extra.size() + r.compressedSize + (r.descriptor ? 16 : 0);
        total += 46 + r.name.size() + r.extra.size();
    }
    if (total > 0xFFFFFFFEull) return d.fail(ZipError::TooLarge, "the zip would be over 4 GB");

    // Unique temporary name beside the target.
    static std::atomic<unsigned> counter{0};
    const unsigned long long stamp =
        (unsigned long long)std::chrono::steady_clock::now().time_since_epoch().count();
    std::filesystem::path tmp = d.path;
    tmp += ".tmp" + std::to_string(stamp % 1000000007ull) + "_" + std::to_string(counter.fetch_add(1));

    bool ok = false;
    try {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (out) {
            std::vector<uint8_t> hdr;
            std::vector<uint32_t> offsets;
            offsets.reserve(d.recs.size());
            uint64_t pos = 0;
            auto flush = [&]() {
                if (!hdr.empty()) out.write((const char*)hdr.data(), (std::streamsize)hdr.size());
                pos += hdr.size();
                hdr.clear();
            };
            for (const Impl::Rec& r : d.recs) {
                offsets.push_back((uint32_t)pos);
                hdr.clear();
                wr32(hdr, 0x04034b50u);
                wr16(hdr, r.versionNeeded);
                wr16(hdr, r.flags);
                wr16(hdr, r.method);
                wr16(hdr, r.time);
                wr16(hdr, r.date);
                wr32(hdr, r.crc);
                wr32(hdr, (uint32_t)r.compressedSize);
                wr32(hdr, (uint32_t)r.size);
                wr16(hdr, (unsigned)r.name.size());
                wr16(hdr, (unsigned)r.extra.size());
                hdr.insert(hdr.end(), r.name.begin(), r.name.end());
                hdr.insert(hdr.end(), r.extra.begin(), r.extra.end());
                flush();
                if (r.compressedSize) {
                    out.write((const char*)r.bytes(d.image), (std::streamsize)r.compressedSize);
                    pos += r.compressedSize;
                }
                if (r.descriptor) {
                    wr32(hdr, 0x08074b50u);
                    wr32(hdr, r.crc);
                    wr32(hdr, (uint32_t)r.compressedSize);
                    wr32(hdr, (uint32_t)r.size);
                    flush();
                }
            }
            const uint64_t cdStart = pos;
            for (size_t i = 0; i < d.recs.size(); i++) {
                const Impl::Rec& r = d.recs[i];
                hdr.clear();
                wr32(hdr, 0x02014b50u);
                wr16(hdr, r.versionMadeBy);
                wr16(hdr, r.versionNeeded);
                wr16(hdr, r.flags);
                wr16(hdr, r.method);
                wr16(hdr, r.time);
                wr16(hdr, r.date);
                wr32(hdr, r.crc);
                wr32(hdr, (uint32_t)r.compressedSize);
                wr32(hdr, (uint32_t)r.size);
                wr16(hdr, (unsigned)r.name.size());
                wr16(hdr, (unsigned)r.extra.size());
                wr16(hdr, 0);                  // comment length
                wr16(hdr, 0);                  // disk number
                wr16(hdr, r.internalAttr);
                wr32(hdr, r.externalAttr);
                wr32(hdr, offsets[i]);
                hdr.insert(hdr.end(), r.name.begin(), r.name.end());
                hdr.insert(hdr.end(), r.extra.begin(), r.extra.end());
                flush();
            }
            const uint64_t cdSize = pos - cdStart;
            wr32(hdr, 0x06054b50u);
            wr16(hdr, 0);
            wr16(hdr, 0);
            wr16(hdr, (unsigned)d.recs.size());
            wr16(hdr, (unsigned)d.recs.size());
            wr32(hdr, (uint32_t)cdSize);
            wr32(hdr, (uint32_t)cdStart);
            wr16(hdr, 0);
            flush();
            out.flush();
            ok = out.good();
            out.close();
            ok = ok && !out.fail();
        }
    } catch (const std::exception&) {
        ok = false;
    }

    std::error_code ec;
    if (ok) {
        std::filesystem::rename(tmp, d.path, ec);
        ok = !ec;
    }
    if (!ok) {
        std::filesystem::remove(tmp, ec);
        return d.fail(ZipError::WriteFailed);
    }
    d.reset();
    return true;
}

bool zipAddFile(const std::filesystem::path& zipPath, std::string_view name,
                const uint8_t* data, size_t size, ZipError* error) {
    ZipWriter w;
    const bool ok = w.open(zipPath, ZipWriteMode::Append) && w.add(name, data, size) && w.close();
    if (error) *error = ok ? ZipError::None : w.error();
    return ok;
}
