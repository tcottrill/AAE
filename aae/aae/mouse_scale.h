//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// Pure helper for the per-device mouse sensitivity (spinners and trackballs).
#pragma once

#include <cmath>

// Scales a relative count by `scale` (1.0 = unchanged), carrying the fraction in `rem` so slow
// movement is never lost. Rounds toward zero, so the result is sign-symmetric and `rem` stays
// strictly inside (-1, 1). scale == 1.0f returns `counts` unchanged and leaves rem at 0; a NaN,
// infinite or non-positive scale behaves as 1.0.
inline int mouse_scale_step(int counts, float scale, float& rem)
{
	if (!(scale > 0.0f) || !std::isfinite(scale) || scale == 1.0f) {
		rem = 0.0f;
		return counts;
	}
	const double v = static_cast<double>(counts) * static_cast<double>(scale) + static_cast<double>(rem);
	const double whole = std::trunc(v);
	rem = static_cast<float>(v - whole);
	return static_cast<int>(whole);
}
