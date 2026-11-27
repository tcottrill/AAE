//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#include "input_resolve.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using stickshape::Params;

namespace {

// Same normalisation as layset::Store::Set applies to a section name.
std::string clean(const std::string& s)
{
	std::string r = s;
	for (char& c : r)
		if (static_cast<unsigned char>(c) < 0x20) c = ' ';
	size_t b = 0, e = r.size();
	while (b < e && (r[b] == ' ' || r[b] == '\t')) ++b;
	while (e > b && (r[e - 1] == ' ' || r[e - 1] == '\t')) --e;
	return r.substr(b, e - b);
}

bool blank(const std::string& s) { return clean(s).empty(); }

const Params& class_defaults(const JoyShapeSettings& d, JoyClass c)
{
	switch (c) {
	case JoyClass::Gamepad: return d.pad;
	case JoyClass::AnalogStick: return d.analog;
	default: return d.arcade;
	}
}

const char* field_key(InputField f)
{
	switch (f) {
	case IF_DEADZONE: return "deadzone";
	case IF_SATURATION: return "saturation";
	case IF_HYSTERESIS: return "hysteresis";
	case IF_TRIGGER: return "trigger_threshold";
	default: return "threshold";
	}
}

int clamp_percent(long v) { return v < 0 ? 0 : (v > 100 ? 100 : static_cast<int>(v)); }

// Whole-string integer; false for anything else (the lower layer then applies).
bool read_percent(const layset::Store& st, const std::string& sec, const char* key, int* out)
{
	if (!st.Has(sec, key)) return false;
	const std::string v = st.GetString(sec, key);
	if (v.empty()) return false;
	const char* b = v.c_str();
	char* end = nullptr;
	errno = 0;
	long n = std::strtol(b, &end, 10);
	if (end == b || *end != '\0') return false;
	if (errno == ERANGE) n = (n < 0) ? -1 : 1000;
	*out = clamp_percent(n);
	return true;
}

bool lower_equals_custom(const std::string& v)
{
	static const char kCustom[] = "custom";
	if (v.size() != sizeof(kCustom) - 1) return false;
	for (size_t i = 0; i < v.size(); ++i)
		if (std::tolower(static_cast<unsigned char>(v[i])) != kCustom[i]) return false;
	return true;
}

bool is_custom(const layset::Store& st, const std::string& sec)
{
	return lower_equals_custom(st.GetString(sec, "settings"));
}

void apply_field(const layset::Store& st, const std::string& sec, InputField f, Params& p, bool* any)
{
	int pct;
	if (!read_percent(st, sec, field_key(f), &pct)) return;
	const float v = static_cast<float>(pct) / 100.0f;
	if (f == IF_DEADZONE) p.deadzone = v;
	else if (f == IF_SATURATION) p.saturation = v;
	else p.threshold = v;
	if (any) *any = true;
}

void ensure_name(layset::Store& st, const std::string& sec, const char* display_name)
{
	if (st.HasSection(sec)) return;
	if (display_name && *display_name) st.Set(sec, "name", display_name);
}

// Erases the section when nothing but `name` is left. Unknown keys keep it alive.
void erase_if_only_name(layset::Store& st, const std::string& sec)
{
	for (const std::string& k : st.Keys(sec))
		if (k != "name") return;
	st.EraseSection(sec);
}

void seed_missing(layset::Store& st, const std::string& sec, const Params& cur)
{
	if (!st.Has(sec, "deadzone")) st.SetInt(sec, "deadzone", input_percent(cur.deadzone));
	if (!st.Has(sec, "saturation")) st.SetInt(sec, "saturation", input_percent(cur.saturation));
	if (!st.Has(sec, "threshold")) st.SetInt(sec, "threshold", input_percent(cur.threshold));
}

// Whole non-negative decimal index (digits only, at most 3 of them) ending at `end`; false otherwise.
bool parse_index(const std::string& s, size_t b, size_t e, int* out)
{
	if (b >= e || e - b > 3) return false;
	int v = 0;
	for (size_t i = b; i < e; ++i) {
		if (s[i] < '0' || s[i] > '9') return false;
		v = v * 10 + (s[i] - '0');
	}
	*out = v;
	return true;
}

// One float field [b, e): whole, finite, no spaces or trailing text.
bool parse_float_field(const std::string& s, size_t b, size_t e, float* out)
{
	if (b >= e || e - b > 32) return false;
	const std::string f = s.substr(b, e - b);
	if (std::isspace(static_cast<unsigned char>(f[0]))) return false;
	char* end = nullptr;
	errno = 0;
	const float v = std::strtof(f.c_str(), &end);
	if (end == f.c_str() || *end != '\0' || !std::isfinite(v)) return false;
	*out = v;
	return true;
}

// Exactly `n` comma separated floats. False on any other field count or a bad field.
bool parse_float_list(const std::string& s, int n, float* out)
{
	size_t b = 0;
	for (int k = 0; k < n; ++k) {
		const size_t c = s.find(',', b);
		const bool last = (k == n - 1);
		if (last ? (c != std::string::npos) : (c == std::string::npos)) return false;
		if (!parse_float_field(s, b, last ? s.size() : c, &out[k])) return false;
		b = c + 1;
	}
	return true;
}

bool in_range(float v, float lo, float hi) { return v >= lo && v <= hi; }

bool valid_stick_cal(const stickshape::NormCal& c)
{
	return in_range(c.min, -1.05f, 1.05f) && in_range(c.centre, -1.05f, 1.05f) && in_range(c.max, -1.05f, 1.05f) &&
	       c.min + 0.05f <= c.centre && c.centre <= c.max - 0.05f;
}

bool valid_trigger_cal(float mn, float mx)
{
	return in_range(mn, -0.05f, 1.05f) && in_range(mx, -0.05f, 1.05f) && mx - mn >= 0.25f;
}

bool is_one(const std::string& v)
{
	if (v.empty()) return false;
	char* end = nullptr;
	const long n = std::strtol(v.c_str(), &end, 10);
	return *end == '\0' && n == 1;
}

// Reads cal.*, trigcal.*, invert.* and swap_xy.* from the device section into `shape`.
// Returns true when any entry was accepted. Runs on resolve (a change), never per poll.
bool read_calibration(const layset::Store& st, const std::string& sec, JoyDeviceShape& shape)
{
	bool any = false;
	for (const std::string& k : st.Keys(sec)) {
		int s = 0, a = 0, t = 0;
		if (k.compare(0, 4, "cal.") == 0) {
			const size_t dot = k.find('.', 4);
			if (dot == std::string::npos || !parse_index(k, 4, dot, &s) || !parse_index(k, dot + 1, k.size(), &a)) continue;
			if (s >= MAX_JOYSTICK_STICKS || a >= MAX_JOYSTICK_AXIS) continue;
			float v[3];
			if (!parse_float_list(st.GetString(sec, k.c_str()), 3, v)) continue;
			stickshape::NormCal c;
			c.min = v[0]; c.centre = v[1]; c.max = v[2];
			if (!valid_stick_cal(c)) continue;
			shape.cal[s][a] = c;
			any = true;
		} else if (k.compare(0, 8, "trigcal.") == 0) {
			if (!parse_index(k, 8, k.size(), &t) || t >= 2) continue;
			float v[2];
			if (!parse_float_list(st.GetString(sec, k.c_str()), 2, v) || !valid_trigger_cal(v[0], v[1])) continue;
			shape.trigger_cal[t].min = v[0];
			shape.trigger_cal[t].centre = 0.0f;
			shape.trigger_cal[t].max = v[1];
			any = true;
		} else if (k.compare(0, 7, "invert.") == 0) {
			const size_t dot = k.find('.', 7);
			if (dot == std::string::npos || !parse_index(k, 7, dot, &s) || !parse_index(k, dot + 1, k.size(), &a)) continue;
			if (s >= MAX_JOYSTICK_STICKS || a >= MAX_JOYSTICK_AXIS) continue;
			if (!is_one(st.GetString(sec, k.c_str()))) continue;
			shape.invert[s][a] = true;
			any = true;
		} else if (k.compare(0, 8, "swap_xy.") == 0) {
			if (!parse_index(k, 8, k.size(), &s) || s >= MAX_JOYSTICK_STICKS) continue;
			if (!is_one(st.GetString(sec, k.c_str()))) continue;
			shape.swap_xy[s] = true;
			any = true;
		}
	}
	return any;
}

std::string fmt4(float v)
{
	char b[32];
	std::snprintf(b, sizeof(b), "%.4f", static_cast<double>(v));
	return b;
}

bool is_cal_key(const std::string& k)
{
	return k.compare(0, 4, "cal.") == 0 || k.compare(0, 8, "trigcal.") == 0;
}

// ---- feel keys -------------------------------------------------------------

// curve=<float>: whole string, finite. <= 0 is ignored (lower layer applies); otherwise clamped to 0.5..3.0.
bool read_curve(const layset::Store& st, const std::string& sec, float* out)
{
	if (!st.Has(sec, "curve")) return false;
	const std::string v = st.GetString(sec, "curve");
	float f;
	if (!parse_float_field(v, 0, v.size(), &f) || !(f > 0.0f)) return false;
	*out = f < 0.5f ? 0.5f : (f > 3.0f ? 3.0f : f);
	return true;
}

// Nearest of 0, 5, 10, 20, 40; a tie rounds up. Negative gives 0.
int nearest_smoothing_ms(long n)
{
	if (n < 0) return 0;
	static const int kSteps[5] = { 0, 5, 10, 20, 40 };
	int best = kSteps[0];
	long best_d = n - best;
	for (int i = 1; i < 5; ++i) {
		const long d = n > kSteps[i] ? n - kSteps[i] : kSteps[i] - n;
		if (d <= best_d) { best = kSteps[i]; best_d = d; }
	}
	return best;
}

// smoothing_ms=<integer>, whole string.
bool read_smoothing_ms(const layset::Store& st, const std::string& sec, int* out)
{
	if (!st.Has(sec, "smoothing_ms")) return false;
	const std::string v = st.GetString(sec, "smoothing_ms");
	if (v.empty()) return false;
	char* end = nullptr;
	errno = 0;
	long n = std::strtol(v.c_str(), &end, 10);
	if (end == v.c_str() || *end != '\0') return false;
	if (errno == ERANGE) n = (n < 0) ? -1 : 1000;
	*out = nearest_smoothing_ms(n);
	return true;
}

// shape=circle|cross, case-insensitive.
bool read_shape(const layset::Store& st, const std::string& sec, bool* circle)
{
	if (!st.Has(sec, "shape")) return false;
	std::string v = st.GetString(sec, "shape");
	for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	if (v == "circle") { *circle = true; return true; }
	if (v == "cross") { *circle = false; return true; }
	return false;
}

// The class default shape, known only from a stored `class` key (the VID:PID table and the gamepad
// flag are not visible to the edit helpers).
bool class_known_default_shape(const layset::Store& st, const std::string& sec, bool* circle)
{
	JoyClass c = JoyClass::Arcade;
	if (!st.Has(sec, "class") ||!joy_class_parse(st.GetString(sec, "class").c_str(), &c)) return false;
	*circle = (c == JoyClass::Gamepad);
	return true;
}

// Makes the device custom (seeding the three percent fields) and returns its section.
std::string make_custom(layset::Store& st, const std::string& device_id, const char* display_name, const Params& current)
{
	const std::string sec = input_device_section(device_id);
	ensure_name(st, sec, display_name);
	if (!is_custom(st, sec)) {
		st.Set(sec, "settings", "custom");
		seed_missing(st, sec, current);
	}
	return sec;
}

int clamp_tenths(long t) { return t < 5 ? 5 : (t > 30 ? 30 : static_cast<int>(t)); }

std::string fmt_tenths(int tenths)
{
	char b[16];
	std::snprintf(b, sizeof(b), "%d.%d", tenths / 10, tenths % 10);
	return b;
}

} // namespace

bool input_id_is_xinput_model(const char* id)
{
	if (!id || std::strncmp(id, "XINPUT:", 7) != 0) return false;
	const char* r = id + 7;
	for (int k = 0; k < 9; ++k) {
		if (k == 4) { if (r[k] != ':') return false; }
		else if (!std::isxdigit(static_cast<unsigned char>(r[k]))) return false;
	}
	return r[9] == 0;
}

std::string input_device_section(const std::string& device_id)
{
	return clean("device " + device_id);
}

std::string input_game_section(const std::string& game, JoyClass cls)
{
	return clean("game " + game + " " + joy_class_token(cls));
}

std::string input_mouse_section(const std::string& path)
{
	return clean("mouse " + path);
}

int input_mouse_sensitivity_get(const layset::Store& st, const std::string& path)
{
	if (blank(path)) return 100;
	const std::string sec = input_mouse_section(path);
	if (!st.Has(sec, "sensitivity")) return 100;
	const int v = st.GetInt(sec, "sensitivity", 100);
	return v < 10 ? 10 : (v > 400 ? 400 : v);
}

void input_edit_set_mouse_sensitivity(layset::Store& st, const std::string& path, const char* display_name, int percent)
{
	if (blank(path)) return;
	const std::string sec = input_mouse_section(path);
	if (percent == 100) {
		st.Erase(sec, "sensitivity");
		erase_if_only_name(st, sec);
		return;
	}
	ensure_name(st, sec, display_name);
	st.SetInt(sec, "sensitivity", percent < 10 ? 10 : (percent > 400 ? 400 : percent));
}

int input_mouse_counts_per_turn_get(const layset::Store& st, const std::string& path)
{
	if (blank(path)) return 0;
	const std::string sec = input_mouse_section(path);
	if (!st.Has(sec, "counts_per_turn")) return 0;
	const int v = st.GetInt(sec, "counts_per_turn", 0);
	return (v < MOUSE_CPT_MIN || v > MOUSE_CPT_MAX) ? 0 : v;
}

void input_edit_set_mouse_counts_per_turn(layset::Store& st, const std::string& path, const char* display_name, int counts)
{
	if (blank(path)) return;
	const std::string sec = input_mouse_section(path);
	if (counts <= 0) {
		st.Erase(sec, "counts_per_turn");
		erase_if_only_name(st, sec);
		return;
	}
	ensure_name(st, sec, display_name);
	st.SetInt(sec, "counts_per_turn", counts < MOUSE_CPT_MIN ? MOUSE_CPT_MIN : (counts > MOUSE_CPT_MAX ? MOUSE_CPT_MAX : counts));
}

int input_percent(float fraction)
{
	if (!(fraction > 0.0f)) return 0;   // also NaN
	if (fraction >= 1.0f) return 100;
	return clamp_percent(std::lround(fraction * 100.0f));
}

ResolveOut input_resolve_device(const ResolveIn& in)
{
	ResolveOut out;
	const layset::Store* st = in.store;
	const bool use_dev = st && in.id_stable && !blank(in.device_id);
	const std::string dsec = use_dev ? input_device_section(in.device_id) : std::string();

	int user_choice = -1;
	if (use_dev && st->Has(dsec, "class")) {
		JoyClass c;
		if (joy_class_parse(st->GetString(dsec, "class").c_str(), &c)) user_choice = static_cast<int>(c);
	}
	const JoyClassResult cr = joy_classify(user_choice, in.vid, in.pid, in.is_gamepad);
	out.class_src = cr.src;
	out.shape.cls = cr.cls;

	Params fb = class_defaults(in.defs, cr.cls);
	fb.radial = (cr.cls == JoyClass::Gamepad);
	Params p = fb;
	stickshape::Feel feel;
	bool radial = fb.radial;
	float trigger_threshold = in.defs.trigger_threshold;

	if (use_dev && is_custom(*st, dsec)) {
		out.custom = true;
		int hp, tp;
		if (read_percent(*st, dsec, "hysteresis", &hp)) p.hysteresis = static_cast<float>(hp) / 100.0f;
		if (read_percent(*st, dsec, "trigger_threshold", &tp) && tp > 0) trigger_threshold = static_cast<float>(tp) / 100.0f;
		apply_field(*st, dsec, IF_DEADZONE, p, nullptr);
		apply_field(*st, dsec, IF_SATURATION, p, nullptr);
		apply_field(*st, dsec, IF_THRESHOLD, p, nullptr);
		read_shape(*st, dsec, &radial);
		read_curve(*st, dsec, &feel.curve);
		int pct, ms;
		if (read_percent(*st, dsec, "anti_deadzone", &pct)) feel.anti_deadzone = static_cast<float>(pct > 50 ? 50 : pct) / 100.0f;
		if (read_smoothing_ms(*st, dsec, &ms)) feel.smoothing_tau = static_cast<float>(ms) / 1000.0f;
	}

	if (st && !blank(in.game)) {
		const std::string gsec = input_game_section(in.game, cr.cls);
		const InputField fields[3] = { IF_DEADZONE, IF_SATURATION, IF_THRESHOLD };
		for (InputField f : fields) {
			bool any = false;
			apply_field(*st, gsec, f, p, &any);
			if (any) out.game_fields |= f;
		}
		if (read_curve(*st, gsec, &feel.curve)) out.game_fields |= IF_CURVE;
	}

	if (!(p.saturation > 0.0f)) p.saturation = fb.saturation;
	p.radial = radial;
	out.shape.params = stickshape::Sanitize(p, fb);
	out.shape.feel = stickshape::SanitizeFeel(feel);
	out.shape.trigger_threshold = trigger_threshold;

	// Calibration, invert and swap: stable ids only, whatever `settings` says.
	if (use_dev) out.calibrated = read_calibration(*st, dsec, out.shape);
	return out;
}

std::vector<ResolveOut> input_resolve_table(const std::vector<ResolveIn>& table)
{
	std::vector<ResolveOut> out;
	out.reserve(table.size());
	for (const ResolveIn& in : table)
		out.push_back(input_resolve_device(in));
	return out;
}

void input_edit_set_class(layset::Store& st, const std::string& device_id, const char* display_name, int cls_or_minus1)
{
	if (blank(device_id)) return;
	const std::string sec = input_device_section(device_id);
	if (cls_or_minus1 >= 0 && cls_or_minus1 <= 2) {
		ensure_name(st, sec, display_name);
		st.Set(sec, "class", joy_class_token(static_cast<JoyClass>(cls_or_minus1)));
	} else {
		st.Erase(sec, "class");
		erase_if_only_name(st, sec);
	}
}

void input_edit_set_device_field(layset::Store& st, const std::string& device_id, const char* display_name,
                                 InputField field, int percent, const Params& current)
{
	if (blank(device_id)) return;
	const std::string sec = input_device_section(device_id);
	ensure_name(st, sec, display_name);
	if (!is_custom(st, sec)) {
		st.Set(sec, "settings", "custom");
		seed_missing(st, sec, current);
	}
	st.SetInt(sec, field_key(field), clamp_percent(percent));
}

void input_edit_set_device_hysteresis(layset::Store& st, const std::string& device_id, const char* display_name,
                                      int percent, const Params& current)
{
	if (blank(device_id)) return;
	const std::string sec = make_custom(st, device_id, display_name, current);
	st.SetInt(sec, "hysteresis", clamp_percent(percent));
}

void input_edit_set_device_trigger_threshold(layset::Store& st, const std::string& device_id, const char* display_name,
                                             int percent, const Params& current)
{
	if (blank(device_id)) return;
	const std::string sec = make_custom(st, device_id, display_name, current);
	st.SetInt(sec, "trigger_threshold", percent < 1 ? 1 : (percent > 100 ? 100 : percent));
}

void input_edit_set_device_shape(layset::Store& st, const std::string& device_id, const char* display_name,
                                 bool circle, const Params& current)
{
	if (blank(device_id)) return;
	const std::string sec = make_custom(st, device_id, display_name, current);
	bool class_circle;
	if (class_known_default_shape(st, sec, &class_circle) && class_circle == circle)
		st.Erase(sec, "shape");
	else
		st.Set(sec, "shape", circle ? "circle" : "cross");
}

void input_edit_set_device_curve(layset::Store& st, const std::string& device_id, const char* display_name,
                                 int tenths, const Params& current)
{
	if (blank(device_id)) return;
	const std::string sec = make_custom(st, device_id, display_name, current);
	const int t = clamp_tenths(tenths);
	if (t == 10) st.Erase(sec, "curve");
	else st.Set(sec, "curve", fmt_tenths(t));
}

void input_edit_set_device_anti_deadzone(layset::Store& st, const std::string& device_id, const char* display_name,
                                         int percent, const Params& current)
{
	if (blank(device_id)) return;
	const std::string sec = make_custom(st, device_id, display_name, current);
	const int p = percent < 0 ? 0 : (percent > 50 ? 50 : percent);
	if (p == 0) st.Erase(sec, "anti_deadzone");
	else st.SetInt(sec, "anti_deadzone", p);
}

void input_edit_set_device_smoothing(layset::Store& st, const std::string& device_id, const char* display_name,
                                     int ms, const Params& current)
{
	if (blank(device_id)) return;
	const std::string sec = make_custom(st, device_id, display_name, current);
	const int v = nearest_smoothing_ms(ms);
	if (v == 0) st.Erase(sec, "smoothing_ms");
	else st.SetInt(sec, "smoothing_ms", v);
}

void input_edit_set_custom(layset::Store& st, const std::string& device_id, const char* display_name,
                           bool custom, const Params& current)
{
	if (blank(device_id)) return;
	const std::string sec = input_device_section(device_id);
	if (custom) {
		ensure_name(st, sec, display_name);
		st.Set(sec, "settings", "custom");
		seed_missing(st, sec, current);
	} else {
		st.Erase(sec, "settings");
		erase_if_only_name(st, sec);
	}
}

void input_edit_reset_device(layset::Store& st, const std::string& device_id)
{
	if (blank(device_id)) return;
	st.EraseSection(input_device_section(device_id));
}

void input_edit_set_cal(layset::Store& st, const std::string& device_id, const char* display_name,
                        int stick, int axis, const stickshape::NormCal& c)
{
	if (blank(device_id) || stick < 0 || stick >= MAX_JOYSTICK_STICKS || axis < 0 || axis >= MAX_JOYSTICK_AXIS) return;
	const std::string sec = input_device_section(device_id);
	ensure_name(st, sec, display_name);
	st.Set(sec, "cal." + std::to_string(stick) + "." + std::to_string(axis),
	       fmt4(c.min) + "," + fmt4(c.centre) + "," + fmt4(c.max));
}

void input_edit_set_trigger_cal(layset::Store& st, const std::string& device_id, const char* display_name,
                                int trigger, float min01, float max01)
{
	if (blank(device_id) || trigger < 0 || trigger > 1) return;
	const std::string sec = input_device_section(device_id);
	ensure_name(st, sec, display_name);
	st.Set(sec, "trigcal." + std::to_string(trigger), fmt4(min01) + "," + fmt4(max01));
}

void input_edit_clear_cal(layset::Store& st, const std::string& device_id)
{
	if (blank(device_id)) return;
	const std::string sec = input_device_section(device_id);
	if (!st.HasSection(sec)) return;
	for (const std::string& k : st.Keys(sec))
		if (is_cal_key(k)) st.Erase(sec, k.c_str());
	erase_if_only_name(st, sec);
}

void input_edit_set_invert(layset::Store& st, const std::string& device_id, const char* display_name,
                           int stick, int axis, bool on)
{
	if (blank(device_id) || stick < 0 || stick >= MAX_JOYSTICK_STICKS || axis < 0 || axis >= MAX_JOYSTICK_AXIS) return;
	const std::string sec = input_device_section(device_id);
	const std::string key = "invert." + std::to_string(stick) + "." + std::to_string(axis);
	if (on) {
		ensure_name(st, sec, display_name);
		st.Set(sec, key, "1");
	} else {
		st.Erase(sec, key.c_str());
		erase_if_only_name(st, sec);
	}
}

void input_edit_set_swap(layset::Store& st, const std::string& device_id, const char* display_name, int stick, bool on)
{
	if (blank(device_id) || stick < 0 || stick >= MAX_JOYSTICK_STICKS) return;
	const std::string sec = input_device_section(device_id);
	const std::string key = "swap_xy." + std::to_string(stick);
	if (on) {
		ensure_name(st, sec, display_name);
		st.Set(sec, key, "1");
	} else {
		st.Erase(sec, key.c_str());
		erase_if_only_name(st, sec);
	}
}

void input_edit_set_game_field(layset::Store& st, const std::string& game, JoyClass cls, InputField field, int percent_or_minus1)
{
	if (blank(game)) return;
	const std::string sec = input_game_section(game, cls);
	if (percent_or_minus1 < 0) {
		st.Erase(sec, field_key(field));
		if (st.Keys(sec).empty()) st.EraseSection(sec);
	} else {
		st.SetInt(sec, field_key(field), clamp_percent(percent_or_minus1));
	}
}

void input_edit_set_game_curve(layset::Store& st, const std::string& game, JoyClass cls, int tenths_or_minus1)
{
	if (blank(game)) return;
	const std::string sec = input_game_section(game, cls);
	if (tenths_or_minus1 < 0) {
		st.Erase(sec, "curve");
		if (st.Keys(sec).empty()) st.EraseSection(sec);
	} else {
		st.Set(sec, "curve", fmt_tenths(clamp_tenths(tenths_or_minus1)));
	}
}

int input_curve_tenths(float exponent)
{
	if (std::isnan(exponent)) return 10;
	if (exponent <= 0.5f) return 5;
	if (exponent >= 3.0f) return 30;
	return clamp_tenths(std::lround(exponent * 10.0f));
}

void input_edit_reset_game(layset::Store& st, const std::string& game, JoyClass cls)
{
	if (blank(game)) return;
	st.EraseSection(input_game_section(game, cls));
}
