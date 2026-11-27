#include "joy_codes.h"

#include <cstdio>

namespace {

	// Legacy block: 15 codes per joystick, starting at 1.
	constexpr int LEGACY_PER_JOY = 15;
	constexpr int LEGACY_LAST = 60;

	const char* const kDirNames[4] = { "Left", "Right", "Up", "Down" };

}  // namespace

bool joy_code_decode(int code, JoyCodeInfo* out)
{
	out->joy = 0;
	out->kind = JOYCODE_NONE;
	out->index = 0;

	if (code >= 1 && code <= LEGACY_LAST)
	{
		const int ofs = (code - 1) % LEGACY_PER_JOY;   // 0..14
		out->joy = (code - 1) / LEGACY_PER_JOY;
		if (ofs < 4) {
			out->kind = JOYCODE_DIR;
			out->index = OSD_JOY_LEFT + ofs;
		}
		else if (ofs < 14) {
			out->kind = JOYCODE_BUTTON;
			out->index = ofs - 4;
		}
		else {
			out->kind = JOYCODE_ANY;
		}
		return true;
	}

	if (code >= OSD_JOY_EXT_BASE && code <= OSD_JOY_CODE_LAST)
	{
		const int rel = code - OSD_JOY_EXT_BASE;
		out->joy = rel / OSD_JOY_EXT_PER_JOY;
		out->kind = JOYCODE_BUTTON;
		out->index = 10 + (rel % OSD_JOY_EXT_PER_JOY);
		return true;
	}

	return false;
}

int joy_code_for_button(int joyNum, int button0)
{
	if (joyNum < 0 || joyNum > 3 || button0 < 0 || button0 >= MAX_JOYSTICK_BUTTONS)
		return 0;
	if (button0 < 10)
		return joyNum * LEGACY_PER_JOY + OSD_JOY_FIRE1 + button0;
	return OSD_JOY_EXT_BASE + joyNum * OSD_JOY_EXT_PER_JOY + (button0 - 10);
}

const char* joy_code_name(int code, char* buf, size_t buflen)
{
	if (!buf || buflen == 0) return "";

	JoyCodeInfo i;
	if (code == 0) {
		snprintf(buf, buflen, "None");
		return buf;
	}
	if (!joy_code_decode(code, &i)) {
		snprintf(buf, buflen, "Unknown");
		return buf;
	}

	// Joystick 1 has no prefix, as in the legacy name table.
	char prefix[8] = "";
	if (i.joy > 0) snprintf(prefix, sizeof(prefix), "J%d ", i.joy + 1);

	switch (i.kind)
	{
	case JOYCODE_DIR:
		snprintf(buf, buflen, "%s%s", prefix, kDirNames[i.index - OSD_JOY_LEFT]);
		break;
	case JOYCODE_BUTTON:
		snprintf(buf, buflen, "%sButton %d", prefix, i.index + 1);
		break;
	case JOYCODE_ANY:
		snprintf(buf, buflen, "%sAny Button", prefix);
		break;
	default:
		snprintf(buf, buflen, "Unknown");
		break;
	}
	return buf;
}

static int stick_dir(const JOYSTICK_STICK_INFO& s, int dir)
{
	switch (dir)
	{
	case OSD_JOY_LEFT:  return s.axis[0].d1;
	case OSD_JOY_RIGHT: return s.axis[0].d2;
	case OSD_JOY_UP:    return s.axis[1].d1;
	case OSD_JOY_DOWN:  return s.axis[1].d2;
	}
	return 0;
}

int joy_info_dir_pressed(const JOYSTICK_INFO* j, int dir)
{
	if (!j) return 0;

	if (stick_dir(j->stick[0], dir)) return 1;

	// A gamepad's second stick is its right thumbstick, never a hat: its
	// D-pad is already folded into stick 0 by the backend.
	if (j->is_gamepad) return 0;

	for (int s = 1; s < j->num_sticks && s < MAX_JOYSTICK_STICKS; ++s)
	{
		const JOYSTICK_STICK_INFO& st = j->stick[s];
		if (st.num_axis == 2 && (st.flags & JOYFLAG_ANALOGUE) == 0 && stick_dir(st, dir))
			return 1;
	}
	return 0;
}

int joy_info_button_pressed(const JOYSTICK_INFO* j, int button0)
{
	if (!j || button0 < 0 || button0 >= j->num_buttons || button0 >= MAX_JOYSTICK_BUTTONS)
		return 0;
	return j->button[button0].b ? 1 : 0;
}

int joy_info_any_button(const JOYSTICK_INFO* j)
{
	if (!j) return 0;
	for (int b = 0; b < j->num_buttons && b < MAX_JOYSTICK_BUTTONS; ++b)
		if (j->button[b].b) return 1;
	return 0;
}
