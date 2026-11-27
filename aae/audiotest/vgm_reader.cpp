#include "vgm_reader.h"
#include <cstring>

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool vgm_parse_header(const uint8_t* d, size_t n, VgmHeader* out, std::string* err) {
    if (n >= 2 && d[0] == 0x1F && d[1] == 0x8B) {
        if (err) *err = "compressed .vgz: gunzip it first";
        return false;
    }
    if (n < 0x40) {
        if (err) *err = "file too short for a VGM header";
        return false;
    }
    if (memcmp(d, "Vgm ", 4) != 0) {
        if (err) *err = "not a VGM file (bad magic)";
        return false;
    }
    VgmHeader h;
    h.version = rd32(d + 8);
    h.ym2151_clock = (h.version >= 0x110) ? (rd32(d + 0x30) & 0x3FFFFFFFu) : 0;
    uint32_t loop = rd32(d + 0x1C);
    h.loop_offset = loop ? loop + 0x1C : 0;
    uint32_t rel = rd32(d + 0x34);
    h.data_offset = (h.version >= 0x150 && rel) ? rel + 0x34 : 0x40;
    *out = h;
    return true;
}

// Operand bytes after the opcode for commands that are skipped, from the
// VGM 1.71 specification. -1 = not a known skippable command.
static int skip_operands(uint8_t op, uint32_t version) {
    if (op >= 0x30 && op <= 0x3F) return 1;
    if (op >= 0x41 && op <= 0x4E) return version >= 0x160 ? 2 : 1;
    if (op == 0x40) return 2;           // 0x40 is a 1.60+ reserved slot too; same range length
    if (op == 0x4F || op == 0x50) return 1;
    if (op >= 0x51 && op <= 0x5F) return 2;
    if (op == 0x64) return 3;           // wait override: command + 16-bit samples
    if (op == 0x68) return 11;
    switch (op) {
    case 0x90: case 0x91: case 0x95: return 4;
    case 0x92: return 5;
    case 0x93: return 10;
    case 0x94: return 1;
    default: break;
    }
    if (op >= 0xA0 && op <= 0xBF) return 2;
    if (op >= 0xC0 && op <= 0xDF) return 3;
    if (op >= 0xE0) return 4;
    return -1;
}

bool vgm_next(const uint8_t* d, size_t n, uint32_t version, size_t* pos, VgmEvent* ev) {
    size_t p = *pos;
    for (;;) {
        if (p >= n) return false;
        uint8_t op = d[p];
        size_t left = n - p - 1;
        if (op == 0x54 || op == 0xA4) {
            if (left < 2) return false;
            ev->kind = VgmEvKind::Ym2151Write;
            ev->chip = (op == 0xA4) ? 1 : 0;
            ev->reg = d[p + 1];
            ev->value = d[p + 2];
            ev->wait_samples = 0;
            *pos = p + 3;
            return true;
        }
        if (op == 0x66) {
            ev->kind = VgmEvKind::End;
            ev->chip = 0; ev->reg = ev->value = 0; ev->wait_samples = 0;
            *pos = p + 1;
            return true;
        }
        uint32_t w = 0; size_t len = 0; bool wait = false;
        if (op == 0x61) {
            if (left < 2) return false;
            w = (uint32_t)d[p + 1] | ((uint32_t)d[p + 2] << 8); len = 3; wait = true;
        } else if (op == 0x62) { w = 735; len = 1; wait = true; }
        else if (op == 0x63) { w = 882; len = 1; wait = true; }
        else if (op >= 0x70 && op <= 0x7F) { w = (op & 0x0F) + 1u; len = 1; wait = true; }
        else if (op >= 0x80 && op <= 0x8F) { w = op & 0x0F; len = 1; wait = true; }
        if (wait) {
            ev->kind = VgmEvKind::Wait;
            ev->chip = 0; ev->reg = ev->value = 0; ev->wait_samples = w;
            *pos = p + len;
            return true;
        }
        if (op == 0x67) {
            // 67 66 tt ssssssss data...; bit 31 of the size flags a second chip.
            if (left < 6) return false;
            uint32_t size = rd32(d + p + 3) & 0x7FFFFFFFu;
            if ((uint64_t)size > left - 6) return false;
            p += 7 + (size_t)size;
            continue;
        }
        int k = skip_operands(op, version);
        if (k < 0) return false;
        if (left < (size_t)k) return false;
        p += 1 + (size_t)k;
    }
}
