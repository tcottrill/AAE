// Text for the INPUT DEVICES "Player N Joystick" rows. Pure (no joystick
// calls) so it can be unit tested: the caller looks the device up.
//
//   v             -3 assigned but not attached, -2 none, -1 AUTO, 0.. specific index
//   p             player 0..3
//   device_count  number of attached devices (unused for the text today, kept
//                 so callers pass one consistent set of facts)
//   name/connected  for index v when v >= 0; for index p when v == -1 and
//                 p < device_count; otherwise nullptr/false.
#pragma once
#include <string>

inline std::string joy_row_text(int v, int p, int device_count, const char* name, bool connected)
{
	(void)device_count;
	if (v == -3) return "ASSIGNED DEVICE NOT ATTACHED";
	if (v == -2) return "NONE";

	const bool has_name = (name != nullptr && name[0] != 0);
	if (v == -1) {
		std::string s = "AUTO (JOY " + std::to_string(p + 1);
		if (has_name) { s += ": "; s += name; }
		s += connected ? " *)" : " - NOT CONNECTED)";
		return s;
	}
	std::string s = "JOY " + std::to_string(v + 1);
	if (has_name) { s += ": "; s += name; }
	s += connected ? " *" : " (NOT CONNECTED)";
	return s;
}
