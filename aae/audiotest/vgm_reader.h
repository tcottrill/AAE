// Minimal VGM file reader: header parse and a command stream that yields
// YM2151 writes and waits. Other chips' commands are skipped by length.
// No AAE includes. Lengths follow the VGM 1.71 specification.
#pragma once
#include <cstdint>
#include <cstddef>
#include <string>

struct VgmHeader {
    uint32_t version;        // BCD, e.g. 0x151
    uint32_t ym2151_clock;   // header 0x30, low 30 bits, only for version >= 0x110 (else 0); 0 = no YM2151
    uint32_t loop_offset;    // absolute file offset, 0 = no loop
    uint32_t data_offset;    // absolute file offset of the first command
};

enum class VgmEvKind { Ym2151Write, Wait, End };

struct VgmEvent {
    VgmEvKind kind;
    int chip;                // 0 or 1 (Ym2151Write only)
    uint8_t reg, value;
    uint32_t wait_samples;   // 44,100 Hz samples (Wait only)
};

// false + message on: too short, gzip magic 1F 8B, bad "Vgm " magic.
bool vgm_parse_header(const uint8_t* d, size_t n, VgmHeader* out, std::string* err);

// Reads commands from *pos until it can return a YM2151 write, a wait or End;
// other chips' commands are skipped by length. false on truncated data or an
// unknown command. version is the header version (0x41-0x4E length depends on it).
bool vgm_next(const uint8_t* d, size_t n, uint32_t version, size_t* pos, VgmEvent* ev);
