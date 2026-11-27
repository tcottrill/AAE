//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// joy_shape_pass: the shared shaping pass both joystick backends call at the
// end of poll_joystick(). Platform neutral; the math lives in stick_shape.
#pragma once
#include "joystick.h"
#include "stick_shape.h"
#include "device_class.h"   // JoyClass only

// constexpr so the settings object is constant-initialised: it holds the defaults
// from program start, before any dynamic initialiser or setup_config() runs.
constexpr stickshape::Params joy_shape_arcade_params()
{
    return stickshape::Params{ 0.0f, 1.0f, 0.5f, 0.0f, false };
}

struct JoyShapeSettings {
    stickshape::Params pad;                                  // gamepads (is_gamepad == 1); Params' own defaults
    stickshape::Params arcade = joy_shape_arcade_params();   // arcade sticks / encoders / WinMM devices
    stickshape::Params analog = joy_shape_arcade_params();   // analog sticks (UltraStik): arcade values
    float trigger_threshold = 0.12f;
};

// One device's resolved shaping parameters (a "slot"). The pass uses the slot of
// joystick index i when it is resolved; the round dead zone is used when
// params.radial and the stick has exactly 2 axes.
struct JoyDeviceShape {
    JoyClass cls = JoyClass::Arcade;
    stickshape::Params params = joy_shape_arcade_params();
    float trigger_threshold = 0.12f;
    // Calibration, invert and swap (applied before the thresholds and the dead zone).
    // has_cal is computed by joystick_set_device_shape: true when any cal is not the
    // identity, any invert or swap_xy is set, or a trigger is calibrated. When false the
    // pass never reads the arrays below.
    bool has_cal = false;
    stickshape::NormCal cal[MAX_JOYSTICK_STICKS][MAX_JOYSTICK_AXIS];   // identity by default
    // Triggers are 0..1: the identity is min 0, max 1 (centre unused), not NormCal's bipolar default.
    stickshape::NormCal trigger_cal[2] = { stickshape::NormCal{ 0.0f, 0.0f, 1.0f }, stickshape::NormCal{ 0.0f, 0.0f, 1.0f } };
    bool invert[MAX_JOYSTICK_STICKS][MAX_JOYSTICK_AXIS] = {};
    bool swap_xy[MAX_JOYSTICK_STICKS] = {};
    // Feel: response curve, anti-dead-zone and smoothing, applied after the dead zone and
    // saturation. has_feel is computed by joystick_set_device_shape (!IsDefault(SanitizeFeel(feel)));
    // when false the pass never enters the feel code (rule 2: the step 2 path, unchanged).
    stickshape::Feel feel;
    bool has_feel = false;
};

// Test hook: replaces the monotonic clock (seconds) the smoothing reads. nullptr restores
// std::chrono::steady_clock. The clock is read at most once per joy_shape_apply call and only
// when a resolved slot in range has smoothing on.
void joy_shape_set_clock_for_test(double (*now_seconds)());

// Global Constraints defaults (pad dz .10 thr .25; arcade dz 0 thr .5, not radial; trigger .12).
JoyShapeSettings joy_shape_default_settings();

// Copied and sanitised (NaN or a zero saturation fall back to the defaults, values are clamped,
// trigger_threshold ends in (0,1]); takes effect on the next poll. Before the first call the
// defaults apply. Set and get run on the main thread (the loop that polls), so no lock is needed.
void joystick_set_shape_settings(const JoyShapeSettings& s);
JoyShapeSettings joystick_get_shape_settings();

// Per-device slots, indexed by joystick index (main thread only, no lock; the poll does an
// array lookup, nothing else). set: stores a sanitised copy (params fall back to the class's
// defaults, trigger_threshold ends in (0,1]) and marks the slot resolved. get: false when the
// slot is unresolved or the index is out of range. clear: back to unresolved.
void joystick_set_device_shape(int index, const JoyDeviceShape&);
bool joystick_get_device_shape(int index, JoyDeviceShape* out);
void joystick_clear_device_shape(int index);
// Default false. On: a device whose slot is unresolved reads neutral (signed axes 0, latches
// reset, D-pad overlay and trigger buttons skipped) - only inside the poll: the input_settings
// glue resolves the slot right after the poll and shapes the same raw data again on that frame,
// so the game never reads the neutral values. Off: unresolved devices use the class
// settings exactly as in phase 1.
void joystick_shape_require_resolve(bool on);

// Fills shaped / pos / d1 / d2 of every has_raw stick, overlays the D-pad on stick 0,
// writes trigger_shaped and ORs the analog triggers into buttons 14/15. Reads the backend's
// raw and trigger[] and never writes them, so running it twice on the same data is idempotent.
void joy_shape_apply(JOYSTICK_INFO* joys, int count, const JoyShapeSettings& s);

// Disconnect: zero raw/shaped/has_raw/pos/d1/d2 of every axis, dpad, triggers,
// slot `index`'s hysteresis latches and its device shape slot.
void joy_shape_clear(JOYSTICK_INFO& j, int index);
