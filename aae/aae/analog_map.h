#pragma once

// ----------------------------------------------------------------------
// Analog decisions: how a joystick drives an analog game control (paddle,
// dial, trackball, analog stick). Pure functions, no globals, so they are
// unit tested on their own (tests/test_analog_map.cpp). inptport.cpp reads
// the devices and the port, asks these helpers, and applies the answer.
//
// Rule: each game behaves like the original cabinet and plays exactly as it
// does today unless the stick is analog.
//
// Includes only <cstdint>, <cmath>, osdepend.h and joy_codes.h; never inptport.h.
// ----------------------------------------------------------------------

#include <cstdint>
#include <cmath>
#include "osdepend.h"
#include "joy_codes.h"

enum class AnalogMode : uint8_t { Auto = 0, Position = 1, Speed = 2 };
enum class AnalogSrcKind : uint8_t { None = 0, StickAxis = 1, Trigger = 2 };

struct AnalogSource
{
	AnalogSrcKind kind = AnalogSrcKind::None;
	int joy_index = -1;
	int stick = 0;
	int axis = 0;
	int trigger = 0;
	bool invert = false;
};

// Triggers are 0..1, every stick axis is -1..1.
inline bool analog_source_unipolar(const AnalogSource& s) { return s.kind == AnalogSrcKind::Trigger; }

// True when both name the same physical source: kind, device, stick, axis and trigger. Invert is
// not part of the identity (flipping it does not move the stick). Fields that the kind does not use
// (e.g. the trigger of a stick-axis source) are ignored. Used to notice a rebind or hot-plug.
inline bool analog_source_equal(const AnalogSource& a, const AnalogSource& b)
{
	if (a.kind != b.kind)
		return false;
	switch (a.kind)
	{
	case AnalogSrcKind::StickAxis:
		return a.joy_index == b.joy_index && a.stick == b.stick && a.axis == b.axis;
	case AnalogSrcKind::Trigger:
		return a.joy_index == b.joy_index && a.trigger == b.trigger;
	default:
		return true;   // None equals None
	}
}

// STICK AXIS capture: among the candidates (|change from rest|, one per stick axis or trigger) the
// index of the largest one that is past the threshold, or -1 when none is. A tie keeps the earlier
// candidate, so the answer is deterministic.
inline int analog_capture_pick(const float* change, int count, float threshold)
{
	int best = -1;
	float bestChange = threshold;
	for (int i = 0; i < count; ++i)
		if (change[i] > bestChange)
		{
			best = i;
			bestChange = change[i];
		}
	return best;
}

struct AnalogDev
{
	int joy_index = -1;
	bool present = false;
	bool is_gamepad = false;     // physical layout (two sticks, XInput order): the JOY2 second-stick source reads this
	bool tuned_gamepad = false;  // the resolved class is Gamepad: AUTO mode reads this
	int num_sticks = 0;
	float deadzone = 0.f;
};

// Per-control choice saved in the game's cfg. kind: 0 = no binding (AUTO source), 1 = stick axis, 2 = trigger.
struct AnalogControlCfg
{
	AnalogMode mode = AnalogMode::Auto;
	uint8_t kind = 0;
	int8_t stick = -1;
	int8_t axis = -1;
	int8_t trigger = -1;
	char dev_id[256] = "";
	uint8_t centre_speed = 0;   // self-centring analog stick ports only: 0 = DEFAULT, 1..32 stored counts per frame
	uint8_t dial_1to1 = 0;      // IPT_DIAL ports only: 1 = SPINNER 1:1 on (one device turn = one turn of the original control)
};

inline bool analog_cfg_is_default(const AnalogControlCfg& c)
{
	return c.mode == AnalogMode::Auto && c.kind == 0 && c.centre_speed == 0 && c.dial_1to1 == 0;
}

// Stored-count delta for a dial in SPINNER 1:1 mode. mouse_counts: this frame's counts from the
// player's mouse (as delivered, i.e. after the per-device SENSITIVITY). original_cpt: the game's
// original counts per turn. device_cpt: the device's counts per turn AS DELIVERED (learned counts
// per turn x device sensitivity / 100). sens_default: the port's driver-default Sensitivity percent.
// rem carries the fraction. The port's visible value is stored * sensitivity / 100, so at the
// default Sensitivity one device turn gives exactly original_cpt visible counts and the user's
// Sensitivity acts as a trim. Returns 0 and leaves rem alone when any input is not positive/finite.
inline int dial_1to1_step(int mouse_counts, int original_cpt, float device_cpt, int sens_default, float& rem)
{
	if (original_cpt <= 0 || sens_default <= 0 || !(device_cpt > 0.f) || !std::isfinite(device_cpt))
		return 0;
	double total = static_cast<double>(mouse_counts) * original_cpt / static_cast<double>(device_cpt) * 100.0 /
	               sens_default + static_cast<double>(rem);
	const double nearest = std::floor(total + 0.5);
	if (std::fabs(total - nearest) < 1e-4)   // float carry noise: a whole turn lands exactly, not one count short
		total = nearest;
	const int step = static_cast<int>(total);   // truncates toward zero
	double left = total - step;
	if (left > 0.99999994) left = 0.99999994;
	if (left < -0.99999994) left = -0.99999994;
	rem = static_cast<float>(left);
	return step;
}

// Centring step for a self-centring stick (IPF_CENTER on IPT_AD_STICK_*) with a CENTRE SPEED
// of 1..32: the signed delta (in stored counts) that moves current toward default_value by
// speed counts, never past it. 0 when already there or when speed is 0 (the caller then keeps
// its own 100 / sensitivity step).
inline int analog_centre_step(int current, int default_value, int speed)
{
	if (speed <= 0 || current == default_value)
		return 0;
	if (current > default_value)
	{
		const int dist = current - default_value;
		return -(speed < dist ? speed : dist);
	}
	const int dist = default_value - current;
	return speed < dist ? speed : dist;
}

// AUTO source: a stick reaches an analog control only through that control's
// own dec/inc joystick codes, resolved exactly as osd_joy_pressed resolves
// them. codeDev = the device resolve_joy gives the codes' joystick number
// (present = false when none); p1Dev = Player 1's.
inline AnalogSource analog_auto_source(int decjoy, int incjoy, const AnalogDev& codeDev, const AnalogDev& p1Dev)
{
	AnalogSource none;
	JoyCodeInfo d, i;
	if (!joy_code_decode(decjoy, &d) || !joy_code_decode(incjoy, &i))
		return none;
	if (d.kind != JOYCODE_DIR || i.kind != JOYCODE_DIR || d.joy != i.joy)
		return none;

	int axis;
	if ((d.index == OSD_JOY_LEFT && i.index == OSD_JOY_RIGHT) || (d.index == OSD_JOY_RIGHT && i.index == OSD_JOY_LEFT))
		axis = 0;
	else if ((d.index == OSD_JOY_UP && i.index == OSD_JOY_DOWN) || (d.index == OSD_JOY_DOWN && i.index == OSD_JOY_UP))
		axis = 1;
	else
		return none;

	AnalogSource s;
	s.kind = AnalogSrcKind::StickAxis;
	s.axis = axis;
	s.invert = (d.index == OSD_JOY_RIGHT || d.index == OSD_JOY_DOWN);   // up / left is negative

	// JOY2 with no second device (or resolving to Player 1's own): Player 1's
	// second stick, when Player 1 holds a gamepad that has one.
	if (d.joy == 1)
	{
		const bool sameAsP1 = codeDev.present && p1Dev.present && codeDev.joy_index == p1Dev.joy_index;
		if (!codeDev.present || sameAsP1)
		{
			if (p1Dev.present && p1Dev.is_gamepad && p1Dev.num_sticks >= 2)
			{
				s.joy_index = p1Dev.joy_index;
				s.stick = 1;
				return s;
			}
			return none;
		}
	}

	if (!codeDev.present)
		return none;
	s.joy_index = codeDev.joy_index;
	s.stick = 0;
	return s;
}

struct AnalogPortInfo
{
	bool is_paddle;
	bool is_speed_type;
	bool is_adstick;
	int min;
	int def;
	int max;
	bool player_joy_inputs_on_codes;
};

// AUTO mode: Speed, except Position for a paddle driven by a gamepad whose
// default is strictly inside its range and whose codes no joystick input
// of the same player also uses.
inline AnalogMode analog_auto_mode(const AnalogPortInfo& port, const AnalogDev& srcDev)
{
	if (!port.is_paddle || port.is_speed_type || port.is_adstick)
		return AnalogMode::Speed;
	const int lo = port.min < port.max ? port.min : port.max;
	const int hi = port.min < port.max ? port.max : port.min;
	if (srcDev.tuned_gamepad && port.def > lo && port.def < hi && !port.player_joy_inputs_on_codes)
		return AnalogMode::Position;
	return AnalogMode::Speed;
}

// boundIndex: joystick_find_by_id(cfg.dev_id) result, -1 when absent or no binding.
struct AnalogResolved
{
	AnalogSource src;
	AnalogMode mode;
	bool is_auto_src;
	bool binding_missing;
	// Explicit binding to the very stick axis the AUTO source reads (invert ignored): the control's
	// own dec/inc codes already read it, so Speed must suppress them like for an AUTO source.
	bool same_as_auto = false;
};

inline AnalogResolved analog_resolve(const AnalogControlCfg& cfg, int boundIndex, const AnalogDev& boundDev,
                                     const AnalogSource& autoSrc, const AnalogDev& autoDev, const AnalogPortInfo& port)
{
	(void)boundDev;
	AnalogResolved r;
	r.mode = AnalogMode::Auto;
	r.is_auto_src = false;
	r.binding_missing = false;
	const bool positionAllowed = port.is_paddle && !port.is_speed_type && !port.is_adstick;

	if (cfg.kind != 0 && boundIndex >= 0)
	{
		r.src.joy_index = boundIndex;
		if (cfg.kind == 2)
		{
			r.src.kind = AnalogSrcKind::Trigger;
			r.src.trigger = cfg.trigger;
		}
		else
		{
			r.src.kind = AnalogSrcKind::StickAxis;
			r.src.stick = cfg.stick < 0 ? 0 : cfg.stick;
			r.src.axis = cfg.axis < 0 ? 0 : cfg.axis;
		}
		r.is_auto_src = false;
		r.binding_missing = false;
		r.same_as_auto = cfg.kind == 1 && autoSrc.kind == AnalogSrcKind::StickAxis &&
		                 autoSrc.joy_index == r.src.joy_index && autoSrc.stick == r.src.stick && autoSrc.axis == r.src.axis;
		if (cfg.mode == AnalogMode::Auto)
			r.mode = positionAllowed ?AnalogMode::Position : AnalogMode::Speed;
		else
			r.mode = (cfg.mode == AnalogMode::Position && positionAllowed) ? AnalogMode::Position : AnalogMode::Speed;
		return r;
	}

	r.src = autoSrc;
	r.is_auto_src = true;
	r.binding_missing = (cfg.kind != 0);   // a binding exists but its device is not there
	if (cfg.mode == AnalogMode::Auto)
		r.mode = analog_auto_mode(port, autoDev);
	else
		r.mode = (cfg.mode == AnalogMode::Position && positionAllowed) ? AnalogMode::Position : AnalogMode::Speed;
	return r;
}

// Applies the source's invert to a shaped stick value (-1..1) or a trigger (0..1).
inline float analog_source_value(float shapedOrTrigger, const AnalogSource& s)
{
	if (!s.invert)
		return shapedOrTrigger;
	return s.kind == AnalogSrcKind::Trigger ? 1.f - shapedOrTrigger : -shapedOrTrigger;
}

// Position mode: v (-1..1, or 0..1 when unipolar) mapped linearly across min..max, rounded to
// nearest. reverse flips the range. min may be greater than max.
inline int analog_position_value(float v, bool unipolar, int min, int max, bool reverse)
{
	double t;
	if (unipolar)
	{
		if (v < 0.f) v = 0.f;
		if (v > 1.f) v = 1.f;
		t = v;
	}
	else
	{
		if (v < -1.f) v = -1.f;
		if (v > 1.f) v = 1.f;
		t = (static_cast<double>(v) + 1.0) * 0.5;
	}
	if (reverse)
		t = 1.0 - t;
	const double x = min + t * (static_cast<double>(max) - static_cast<double>(min));
	return static_cast<int>(std::floor(x + 0.5));
}

// update_analog_port keeps input_analog_current_value as "stored", where the port value is
// stored * sensitivity / 100 (C integer division, truncating toward zero). Returns the stored value
// of smallest magnitude that reads back as portValue. When none does (read-back steps larger than 1,
// sensitivity above 100) the largest magnitude that does not pass portValue.
inline int analog_to_stored(int portValue, int sensitivity)
{
	if (sensitivity <= 0)
		return portValue;
	const int sign = portValue < 0 ? -1 : 1;
	const int a = portValue < 0 ? -portValue : portValue;
	const int base = a * 100 / sensitivity;
	int best = -1;        // largest k whose read-back does not pass a
	for (int k = (base > 2 ? base - 2 : 0); k <= base + 3; ++k)
	{
		const int back = k * sensitivity / 100;
		if (back == a)
			return sign * k;
		if (back < a)
			best = k;
	}
	return sign * (best < 0 ? 0 : best);
}

struct SpeedAcc { float rem = 0.f; };

// Speed mode: whole counts to add this frame, v x keydelta with the fraction carried in acc.
// Truncates toward zero. |v| below floor (or 0) gives 0 and drops the carry.
inline int analog_speed_step(float v, int keydelta, float floor, SpeedAcc& acc)
{
	const float av = v < 0.f ? -v : v;
	if (v == 0.f || av < floor)
	{
		acc.rem = 0.f;
		return 0;
	}
	acc.rem += v * static_cast<float>(keydelta);
	const int step = static_cast<int>(acc.rem);   // truncates toward zero
	acc.rem -= static_cast<float>(step);
	return step;
}

inline bool analog_stick_active(float cur, float prev) { return cur != 0.f || cur != prev; }

// Absolute analog stick (IPT_AD_STICK_*): the stick position pos (-127..127,
// the 8-bit value the OSD layer delivers) to the control's stored value
// (port units * 100 / sensitivity), on a logarithmic sensitivity curve from
// def toward max (pos > 0) or min (pos <= 0). Width-agnostic: the same
// formula serves 8-bit and 12-bit ports.
inline int analog_stick_to_stored(int pos, int sensitivity, int min, int max, int def)
{
	if (pos > 0)
		return (int)(pow(pos / 128.0, 100.0 / sensitivity) * (max - def) + def) * 100 / sensitivity;
	return (int)(pow(-pos / 128.0, 100.0 / sensitivity) * (min - def) + def) * 100 / sensitivity;
}

// Mouse movement multiplier: an absolute stick wider than 8 bits gets the
// mouse scaled to its width ((mask+1)/256, 16 for 0xfff) so it feels as on an
// 8-bit port. Relative controls (dial, trackball) report counts: never scaled.
inline int analog_mouse_scale(unsigned mask, bool is_stick)
{
	return (is_stick && mask > 0xff) ? (int)((mask + 1) / 256) : 1;
}

// unipolar is last so that aggregate initialisation of the first twelve fields keeps working.
struct AnalogStepIn
{
	AnalogMode mode;
	bool has_source;
	bool is_auto_src;     // the caller passes is_auto_src || same_as_auto: the codes read this source too
	float v;
	float prev_v;
	int keydelta;
	float floor;
	bool reverse;
	int sensitivity;
	int min;
	int max;
	bool unipolar = false;
};

// stick_delta is signed in the dec -> inc direction; the caller adds it to delta before
// update_analog_port's IPF_REVERSE negation. stored is the value to put into the port's
// current value when absolute.
struct AnalogStep
{
	bool absolute = false;
	int stored = 0;
	int stick_delta = 0;
	bool suppress_codes = false;
};

inline AnalogStep analog_port_step(const AnalogStepIn& in, SpeedAcc& acc)
{
	AnalogStep out;
	if (!in.has_source)
		return out;

	if (in.mode == AnalogMode::Position)
	{
		// A centred stick that did not just move leaves the control to its keys, so a
		// held D-pad moves it at key speed instead of jumping.
		if (!analog_stick_active(in.v, in.prev_v))
			return out;
		out.absolute = true;
		out.stored = analog_to_stored(analog_position_value(in.v, in.unipolar, in.min, in.max, in.reverse), in.sensitivity);
		out.suppress_codes = true;
		return out;
	}

	out.stick_delta = analog_speed_step(in.v, in.keydelta, in.floor, acc);
	const float av = in.v < 0.f ? -in.v : in.v;
	out.suppress_codes = in.is_auto_src && in.v != 0.f && av >= in.floor;
	return out;
}
