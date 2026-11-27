#pragma once

// ----------------------------------------------------------------------
// Per-game storage of the analog control choices (AnalogControlCfg): a
// trailing block appended after the two port arrays of the game's binary
// cfg. Old cfg files have no block and keep loading; old builds stop after
// the arrays and ignore it. Pure functions, unit tested on their own
// (tests/test_analog_cfg_block.cpp).
//
// Block layout (little endian):
//   "AAEX" (4), version (1) = 3, count (1)
//   count x entry of 264 bytes (version 2: 263 bytes, no dial_1to1; version 1: 262 bytes, no centre_speed):
//     port (1), mode (1), kind (1), stick (1), axis (1), trigger (1),
//     dev_id (256, NUL terminated), centre_speed (1, version 2+; above 32 reads as 0),
//     dial_1to1 (1, version 3; any value other than 1 reads as 0)
// The decoder accepts versions 1, 2 and 3; the encoder writes version 3.
// ----------------------------------------------------------------------

#include <cstdint>
#include <cstddef>
#include <vector>
#include "analog_map.h"

struct AnalogCfgEntry
{
	uint8_t port = 0;          // input_analog[] index 0..15
	AnalogControlCfg cfg;
};

enum { ANALOG_CFG_ENTRY_SIZE_V1 = 262, ANALOG_CFG_ENTRY_SIZE_V2 = 263, ANALOG_CFG_ENTRY_SIZE = 264, ANALOG_CFG_HEADER_SIZE = 6,
       ANALOG_CFG_MAX_ENTRIES = 16, ANALOG_CFG_VERSION = 3, ANALOG_CFG_MAX_CENTRE_SPEED = 32 };

// Appends the block to out. An entry whose dev_id does not fit (no NUL in 256) is skipped.
void analog_cfg_encode(const AnalogCfgEntry* e, int count, std::vector<uint8_t>& out);

// Decodes a version 1, 2 or 3 block (version 1 entries get centre_speed 0, versions 1 and 2 get dial_1to1 0). Returns false for an empty/short/wrong-tag/wrong-version/truncated block
// or an entry whose dev_id has no NUL, mode > 2, kind > 2, or a count above ANALOG_CFG_MAX_ENTRIES. out is cleared first.
bool analog_cfg_decode(const uint8_t* data, size_t size, std::vector<AnalogCfgEntry>& out);

// True when the entry names a port below port_count that is analog.
bool analog_cfg_entry_valid(const AnalogCfgEntry& e, const bool* port_is_analog, int port_count);
