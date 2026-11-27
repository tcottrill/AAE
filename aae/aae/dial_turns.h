#pragma once

// ----------------------------------------------------------------------
// Counts per full turn of the ORIGINAL control of a game's dial (spinner
// / knob), used by SPINNER 1:1 so one turn of the user's spinner equals one
// turn of the cabinet's. Pure, header-only, unit tested in
// tests/test_analog_map.cpp. Only figures with a source are listed; a game
// that is not listed returns 0 and gets no SPINNER 1:1.
// ----------------------------------------------------------------------

#include <cstring>

// Returns the counts per full turn of the original control, or 0 when not known (or name is null).
inline int dial_original_counts_per_turn(const char* driver_name)
{
	if (!driver_name)
		return 0;

	// Tempest family (every set in drivers/tempest.cpp, all on the same IPT_DIAL port definition).
	// 72 counts per turn: the figure used in the MAME spinner turn-count charts, cross-checked
	// against the Tempest disassembly: the game adds each encoder count to the cursor position
	// unscaled, 16 counts per well segment and 256 per lap, so 72 counts = 4.5 segments per
	// turn, matching the cabinet's "about five lanes per turn".
	static const char* const tempest_sets[] = {
		"tempest", "tempest1", "tempest2", "tempest3", "temptube", "tempmg", "aliensv", "vbrakout", "vortex"
	};
	for (const char* n : tempest_sets)
		if (strcmp(driver_name, n) == 0)
			return 72;

	return 0;
}
