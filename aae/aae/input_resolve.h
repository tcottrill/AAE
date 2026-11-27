//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#pragma once

// ----------------------------------------------------------------------
// Device settings resolver and store edit helpers. Pure logic: no AAE
// globals, no file I/O, no joystick calls. Unit tested on their own
// (tests/test_input_resolve.cpp).
//
// Layers, later wins, field by field:
//   class defaults -> [device <id>] (shaping fields only with settings=custom,
//   class= always; stable ids only) -> [game <driver> <class token>]
// ----------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>
#include "layered_settings.h"
#include "device_class.h"
#include "joy_shape_pass.h"
#include "stick_shape.h"

enum InputField : uint32_t { IF_DEADZONE = 1, IF_SATURATION = 2, IF_THRESHOLD = 4, IF_CURVE = 8,
                             IF_HYSTERESIS = 16, IF_TRIGGER = 32 };   // the last two are device fields only, never in game_fields

struct ResolveIn {
    const layset::Store* store = nullptr;   // nullptr = no file
    JoyShapeSettings defs;                  // class defaults (pad / arcade / analog, trigger threshold)
    std::string device_id;                  // joystick_get_id
    bool id_stable = false;
    uint16_t vid = 0, pid = 0;
    bool is_gamepad = false;
    std::string game;                       // driver name; empty = no game running
};

struct ResolveOut {
    JoyDeviceShape shape;
    JoyClassSource class_src = JoyClassSource::Default;
    bool custom = false;                    // device section supplies shaping fields
    uint32_t game_fields = 0;               // InputField bits the game layer supplied
    bool calibrated = false;                // any valid cal.*, trigcal.*, invert.* or swap_xy.* key was applied
};

ResolveOut  input_resolve_device(const ResolveIn&);

// What a device's resolved class depended on, kept per slot at the last resolve and compared every
// frame (integers only). A backend that fills the joy[] description after the device first reports
// connected would otherwise leave the slot resolved from an empty description (class decided
// without is_gamepad or the VID:PID) until something else triggered a re-resolve.
struct DeviceFingerprint {
    bool connected = false;
    bool is_gamepad = false;
    uint16_t vid = 0, pid = 0;
};

// True when `now` needs no re-resolve of a slot resolved with `resolved`. A device that is not
// connected is equal to any other not-connected one (its other fields are not looked at).
inline bool input_fingerprint_equal(const DeviceFingerprint& resolved, const DeviceFingerprint& now)
{
    if (resolved.connected != now.connected) return false;
    if (!now.connected) return true;
    return resolved.is_gamepad == now.is_gamepad && resolved.vid == now.vid && resolved.pid == now.pid;
}

// The loop body of input_settings_resolve_all(), factored out so it can be tested: element k of the
// result is input_resolve_device(table[k]). Each device is resolved from its own entry only, so a
// result follows the device it was built for, not the table position.
std::vector<ResolveOut> input_resolve_table(const std::vector<ResolveIn>& table);

// Section names use the same normalisation as layset::Store::Set (control characters
// become spaces, ends trimmed), so a lookup after a save/load round trip still matches.
// True for the settings id of an XInput pad whose model is known: "XINPUT:vvvv:pppp" (vendor and
// product id, four hex digits each). "XINPUT:0" (a slot number) and anything else is false.
bool input_id_is_xinput_model(const char* id);
std::string input_device_section(const std::string& device_id);            // "device " + id
std::string input_game_section(const std::string& game, JoyClass cls);     // "game " + game + " " + token
std::string input_mouse_section(const std::string& path);                  // "mouse " + path, normalised like the device section

// Mouse sensitivity (spinners and trackballs), percent 10..400, default 100. A bad or missing value reads as 100.
int  input_mouse_sensitivity_get(const layset::Store&, const std::string& path);
// Clamps to 10..400; 100 erases the key (and the section when only name is left). Writes the store only.
void input_edit_set_mouse_sensitivity(layset::Store&, const std::string& path, const char* display_name, int percent);

// Counts per full turn of a spinner (a mouse device), learned on the mouse page; key counts_per_turn.
// 16..100000; a missing or out of range value reads as 0 (not set).
enum { MOUSE_CPT_MIN = 16, MOUSE_CPT_MAX = 100000 };
int  input_mouse_counts_per_turn_get(const layset::Store&, const std::string& path);
// 0 (or less) erases the key (and the section when only name is left); other values clamp to 16..100000. Writes the store only.
void input_edit_set_mouse_counts_per_turn(layset::Store&, const std::string& path, const char* display_name, int counts);

// Edit helpers used by the menus. Each writes the store only; the caller re-resolves.
// A new section gets `name` (the display name) first; null or empty writes no name key.
void input_edit_set_class(layset::Store&, const std::string& device_id, const char* display_name, int cls_or_minus1);   // -1 erases "class"
// Sets one percent field on the device. If the device is not custom yet: writes settings=custom and seeds
// deadzone, saturation and threshold from `current` (the resolved params WITHOUT the game layer) first.
void input_edit_set_device_field(layset::Store&, const std::string& device_id, const char* display_name,
                                 InputField field, int percent, const stickshape::Params& current);
void input_edit_set_custom(layset::Store&, const std::string& device_id, const char* display_name,
                           bool custom, const stickshape::Params& current);   // false erases "settings" only; numbers are kept
void input_edit_reset_device(layset::Store&, const std::string& device_id);   // erases the section
// Calibration, invert and swap (stable ids only, independent of settings=custom). Values are written
// with 4 decimals. Indices outside the joystick array bounds write nothing.
void input_edit_set_cal(layset::Store&, const std::string& device_id, const char* display_name, int stick, int axis, const stickshape::NormCal&);
void input_edit_set_trigger_cal(layset::Store&, const std::string& device_id, const char* display_name, int trigger, float min01, float max01);
void input_edit_clear_cal(layset::Store&, const std::string& device_id);      // erases every cal.* and trigcal.* key, then the section if only name is left
void input_edit_set_invert(layset::Store&, const std::string& device_id, const char* display_name, int stick, int axis, bool on);   // off erases the key
void input_edit_set_swap(layset::Store&, const std::string& device_id, const char* display_name, int stick, bool on);
// Feel. Device keys need settings=custom, which these helpers write first like input_edit_set_device_field.
// A value equal to the default erases its key. The shape default is the class's own, known here only
// from a stored `class` key; without one the shape key is always stored.
// Hysteresis 0..100 and trigger threshold 1..100 (percent); device keys hysteresis and trigger_threshold, custom devices only.
void input_edit_set_device_hysteresis(layset::Store&, const std::string& device_id, const char* display_name, int percent, const stickshape::Params& current);
void input_edit_set_device_trigger_threshold(layset::Store&, const std::string& device_id, const char* display_name, int percent, const stickshape::Params& current);
void input_edit_set_device_shape(layset::Store&, const std::string& device_id, const char* display_name, bool circle, const stickshape::Params& current);
void input_edit_set_device_curve(layset::Store&, const std::string& device_id, const char* display_name, int tenths, const stickshape::Params& current);          // 5..30
void input_edit_set_device_anti_deadzone(layset::Store&, const std::string& device_id, const char* display_name, int percent, const stickshape::Params& current); // 0..50
void input_edit_set_device_smoothing(layset::Store&, const std::string& device_id, const char* display_name, int ms, const stickshape::Params& current);         // 0,5,10,20,40
void input_edit_set_game_curve(layset::Store&, const std::string& game, JoyClass, int tenths_or_minus1);   // -1 erases
int  input_curve_tenths(float exponent);   // lround(exponent * 10), clamped 5..30
void input_edit_set_game_field(layset::Store&, const std::string& game, JoyClass, InputField, int percent_or_minus1);   // -1 erases the key
void input_edit_reset_game(layset::Store&, const std::string& game, JoyClass);
int  input_percent(float fraction);   // lround(fraction * 100), clamped 0..100
