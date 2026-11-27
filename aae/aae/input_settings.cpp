//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#include "input_settings.h"
#include <cstdint>
#include <cstring>
#include <vector>
#include "aae_mame_driver.h"   // Machine
#include "aae_emulator.h"      // emulator_is_gui_active
#include "config.h"            // config_shape_settings
#include "device_class.h"
#include "joy_shape_pass.h"
#include "joystick.h"
#include "mouse_scale.h"
#include "pad_map.h"           // pad_legacy_event_identity
#include "path_helper.h"       // getpathM
#include "sys_log.h"

namespace {

struct Slot {
	bool have = false;       // a result is stored for this index
	ResolveOut out;
	std::string id;
	std::string name;
	DeviceFingerprint fp;    // the description the stored result was resolved from (see input_fingerprint_equal)
};

layset::Store s_store;
std::string   s_path;
bool          s_inited = false;
bool          s_dirty = false;
bool          s_save_failed = false;   // a save failed since the last mark_dirty: do not retry
bool          s_no_save = false;       // the file exists but could not be read: never overwrite it
Slot          s_slots[MAX_JOYSTICKS];
uint32_t      s_conn_mask = 0;         // bit i = joy index i was connected at the last resolve_all

// Mouse sensitivity, cached per player for osd_trak_read (no store access, no strings there).
// 1.0f = untouched; the remainders carry the fraction per player and axis.
constexpr int MOUSE_PLAYERS = 4;
float         s_mouse_scale[MOUSE_PLAYERS] = { 1.0f, 1.0f, 1.0f, 1.0f };
float         s_mouse_rem[MOUSE_PLAYERS][2] = {};
float         s_mouse_cpt[MOUSE_PLAYERS] = {};   // learned counts per turn x sensitivity / 100; 0 = none (SPINNER 1:1)

bool starts_with(const char* s, const char* prefix)
{
	return std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

bool same_params(const stickshape::Params& a, const stickshape::Params& b)
{
	return a.deadzone == b.deadzone && a.saturation == b.saturation && a.threshold == b.threshold &&
	       a.hysteresis == b.hysteresis && a.radial == b.radial;
}

bool same_cal(const stickshape::NormCal& a, const stickshape::NormCal& b)
{
	return a.min == b.min && a.centre == b.centre && a.max == b.max;
}

bool same_calibration(const JoyDeviceShape& a, const JoyDeviceShape& b)
{
	for (int s = 0; s < MAX_JOYSTICK_STICKS; ++s) {
		if (a.swap_xy[s] != b.swap_xy[s]) return false;
		for (int x = 0; x < MAX_JOYSTICK_AXIS; ++x)
			if (!same_cal(a.cal[s][x], b.cal[s][x]) || a.invert[s][x] != b.invert[s][x]) return false;
	}
	return same_cal(a.trigger_cal[0], b.trigger_cal[0]) && same_cal(a.trigger_cal[1], b.trigger_cal[1]);
}

bool same_result(const ResolveOut& a, const ResolveOut& b)
{
	return a.shape.cls == b.shape.cls && same_params(a.shape.params, b.shape.params) &&
	       a.shape.trigger_threshold == b.shape.trigger_threshold && a.class_src == b.class_src &&
	       a.custom == b.custom && a.game_fields == b.game_fields && a.calibrated == b.calibrated &&
	       same_calibration(a.shape, b.shape) && a.shape.feel.curve == b.shape.feel.curve &&
	       a.shape.feel.anti_deadzone == b.shape.feel.anti_deadzone &&
	       a.shape.feel.smoothing_tau == b.shape.feel.smoothing_tau;
}

// The ResolveIn of one connected device. `game` is the running game's driver name, or empty to
// leave the game layer out. Shared by resolve_all and device_base so they cannot drift.
ResolveIn make_resolve_in(int i, const JoyShapeSettings& defs, const std::string& game)
{
	ResolveIn in;
	in.store = &s_store;
	in.defs = defs;
	const char* id = joystick_get_settings_id(i);   // static buffer: copied at once
	in.device_id = id ? id : "";
	in.id_stable = input_settings_id_is_stable(in.device_id.c_str());
	in.vid = joy[i].vendor_id;
	in.pid = joy[i].product_id;
	in.is_gamepad = joy[i].is_gamepad != 0;
	in.game = game;
	return in;
}

} // namespace

std::string input_settings_game()
{
	if (emulator_is_gui_active()) return std::string();
	if (!Machine || !Machine->gamedrv || !Machine->gamedrv->name) return std::string();
	return Machine->gamedrv->name;
}

bool input_settings_id_is_stable(const char* id)
{
	if (!id || !*id) return false;
	if (starts_with(id, "WINMM:")) return false;
	if (starts_with(id, "XINPUT:")) {
		// "XINPUT:0" is a slot, not a device. "XINPUT:045e:0b13" is a model (vendor:product, hex).
		return input_id_is_xinput_model(id);
	}
	if (starts_with(id, "EVDEV:")) {
		// Same strip as the evdev backend: what follows the prefix is the identity.
		if (pad_legacy_event_identity(id + 6, nullptr)) return false;
	}
	return true;
}

void input_settings_init()
{
	if (s_inited) return;
	s_inited = true;

	s_path = getpathM(0, "input_devices.ini");
	if (!s_store.Load(s_path)) {
		s_no_save = true;
		LOG_ERROR("Input: cannot read %s; per-device settings are not loaded and the file will not be rewritten", s_path.c_str());
	} else if (s_store.MalformedLines() > 0) {
		LOG_INFO("Input: %s has %d line(s) that are not understood (kept as they are)", s_path.c_str(), s_store.MalformedLines());
	}

	joystick_shape_require_resolve(true);
	input_settings_resolve_all();
	input_settings_mouse_refresh();
}

void input_settings_resolve_all()
{
	if (!s_inited) return;

	const JoyShapeSettings defs = config_shape_settings();
	const std::string game = input_settings_game();

	std::vector<ResolveIn> table;
	std::vector<int> index;           // table[k] is joy index index[k]
	std::vector<std::string> names;   // display name of table[k]
	uint32_t mask = 0;

	for (int i = 0; i < MAX_JOYSTICKS; ++i) {
		if (!joystick_is_connected(i)) continue;
		mask |= 1u << i;

		const ResolveIn in = make_resolve_in(i, defs, game);
		table.push_back(in);
		index.push_back(i);
		const char* nm = joystick_get_display_name(i);
		names.push_back(nm ? nm : "");
	}

	const std::vector<ResolveOut> results = input_resolve_table(table);

	size_t k = 0;
	for (int i = 0; i < MAX_JOYSTICKS; ++i) {
		Slot& s = s_slots[i];
		if (k >= index.size() || index[k] != i) {
			joystick_clear_device_shape(i);
			s = Slot();
			continue;
		}
		const ResolveIn& in = table[k];
		const ResolveOut& out = results[k];
		joystick_set_device_shape(i, out.shape);

		const bool changed = !s.have || s.id != in.device_id || s.name != names[k] || !same_result(s.out, out);
		s.have = true;
		s.out = out;
		s.id = in.device_id;
		s.name = names[k];
		s.fp.connected = true;
		s.fp.is_gamepad = in.is_gamepad;
		s.fp.vid = in.vid;
		s.fp.pid = in.pid;
		if (changed) {
			LOG_INFO("Input device JOY %d '%s': class=%s (%s) vid:pid=%04x:%04x settings=%s calibrated=%s feel=%s id=%s",
			         i, s.name.c_str(), joy_class_token(out.shape.cls), joy_class_source_text(out.class_src),
			         static_cast<unsigned>(in.vid), static_cast<unsigned>(in.pid),
			         out.custom ? "custom" : "class", out.calibrated ? "yes" : "no",
			         stickshape::IsDefault(out.shape.feel) ? "default" : "custom", in.id_stable ? "stable" : "class-only");
		}
		++k;
	}
	s_conn_mask = mask;

	// Runs at the moments the player-to-mouse assignment may have changed (menu edits, game start).
	input_settings_mouse_refresh();
}

void input_settings_frame_check()
{
	if (!s_inited) return;

	uint32_t mask = 0;
	bool unresolved = false;
	bool described_differently = false;   // a connected device's description is not the one it was resolved with
	for (int i = 0; i < MAX_JOYSTICKS; ++i) {
		if (!joystick_is_connected(i)) continue;
		mask |= 1u << i;
		if (!joystick_get_device_shape(i, nullptr)) unresolved = true;
		DeviceFingerprint now;
		now.connected = true;
		now.is_gamepad = joy[i].is_gamepad != 0;
		now.vid = joy[i].vendor_id;
		now.pid = joy[i].product_id;
		if (!input_fingerprint_equal(s_slots[i].fp, now)) described_differently = true;
	}
	if (mask != s_conn_mask || unresolved || described_differently) {
		input_settings_resolve_all();
		// The poll that just ran shaped the unresolved device as neutral (require_resolve). Its raw
		// values are untouched, so shape once more now that the slot is resolved: the game reads
		// live values this frame instead of one neutral frame. Same call the backends make at the
		// end of poll_joystick. Only on a frame that resolved something, never on the unchanged path.
		joy_shape_apply(joy, num_joysticks, joystick_get_shape_settings());
	}
}

layset::Store& input_settings_store() { return s_store; }

void input_settings_mark_dirty()
{
	s_dirty = true;
	s_save_failed = false;
}

void input_settings_save()
{
	if (!s_dirty || s_save_failed || s_no_save || !s_inited) return;
	if (s_store.Save(s_path)) {
		s_dirty = false;
		return;
	}
	s_save_failed = true;   // stays dirty; one more attempt only after the next mark_dirty
	LOG_ERROR("Input: cannot write %s; per-device settings are not saved", s_path.c_str());
}

bool input_settings_device_base(int joy_index, ResolveOut* out)
{
	if (!out || !s_inited) return false;
	if (joy_index < 0 || joy_index >= MAX_JOYSTICKS || !joystick_is_connected(joy_index)) return false;
	*out = input_resolve_device(make_resolve_in(joy_index, config_shape_settings(), std::string()));
	return true;
}

int input_settings_mouse_sensitivity(const char* path)
{
	if (!path || !*path) return 100;
	return input_mouse_sensitivity_get(s_store, path);
}

void input_settings_set_mouse_sensitivity(const char* path, const char* display_name, int percent)
{
	if (!path || !*path) return;
	input_edit_set_mouse_sensitivity(s_store, path, display_name, percent);
	input_settings_mark_dirty();
	input_settings_mouse_refresh();
}

void input_settings_mouse_refresh()
{
	for (int p = 0; p < MOUSE_PLAYERS; ++p) {
		s_mouse_rem[p][0] = s_mouse_rem[p][1] = 0.0f;
		const char* path = config.mouse_player_path[p];
		float scale = 1.0f;
		float cpt = 0.0f;
		// Only an explicit device assignment is scaled; the merged mouse and index-only
		// assignments stay untouched. A device that is not attached never gets here
		// (osd_trak_read returns silence for it), so presence is not checked.
		if (s_inited && path[0]) {
			const int pct = input_mouse_sensitivity_get(s_store, path);
			if (pct != 100) scale = static_cast<float>(pct) / 100.0f;
			const int learned = input_mouse_counts_per_turn_get(s_store, path);
			if (learned > 0) cpt = static_cast<float>(learned) * static_cast<float>(pct) / 100.0f;
		}
		s_mouse_scale[p] = scale;
		s_mouse_cpt[p] = cpt;
	}
}

float input_settings_mouse_counts_per_turn(int player)
{
	return (player >= 0 && player < MOUSE_PLAYERS) ? s_mouse_cpt[player] : 0.0f;
}

int input_settings_mouse_cpt_raw(const char* path)
{
	if (!path || !*path) return 0;
	return input_mouse_counts_per_turn_get(s_store, path);
}

void input_settings_set_mouse_cpt(const char* path, const char* display_name, int counts)
{
	if (!path || !*path) return;
	input_edit_set_mouse_counts_per_turn(s_store, path, display_name, counts);
	input_settings_mark_dirty();
	input_settings_mouse_refresh();
}

float input_settings_mouse_scale(int player)
{
	return (player >= 0 && player < MOUSE_PLAYERS) ? s_mouse_scale[player] : 1.0f;
}

void input_settings_mouse_apply(int player, int* dx, int* dy)
{
	if (player < 0 || player >= MOUSE_PLAYERS) return;
	const float scale = s_mouse_scale[player];
	if (scale == 1.0f) return;
	*dx = mouse_scale_step(*dx, scale, s_mouse_rem[player][0]);
	*dy = mouse_scale_step(*dy, scale, s_mouse_rem[player][1]);
}

const ResolveOut* input_settings_device(int joy_index)
{
	if (joy_index < 0 || joy_index >= MAX_JOYSTICKS) return nullptr;
	const Slot& s = s_slots[joy_index];
	return s.have ? &s.out : nullptr;
}
