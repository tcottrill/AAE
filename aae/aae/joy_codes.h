#pragma once

// ----------------------------------------------------------------------
// Joystick binding codes: arithmetic, names and state readers.
//
// The binding code stored in an input port (and in default.cfg / the
// per-game cfg files) is a small integer. Codes 1..60 are the legacy MAME
// layout from osdepend.h: four joysticks, each with four directions,
// buttons 1-10 and an "any button" code. Codes 61..148 are AAE's extension
// for buttons 11-32, 22 per joystick, appended so that every saved cfg
// keeps meaning what it meant.
//
// Nothing here touches global state, so it is unit tested on its own
// (tests/test_joy_codes.cpp).
// ----------------------------------------------------------------------

#include <cstddef>
#include "osdepend.h"
#include "joystick.h"

#define OSD_JOY_EXT_BASE     61    // joystick 1, button 11
#define OSD_JOY_EXT_PER_JOY  22    // buttons 11..32
#define OSD_JOY_CODE_LAST    148   // joystick 4, button 32

enum JoyCodeKind { JOYCODE_NONE, JOYCODE_DIR, JOYCODE_BUTTON, JOYCODE_ANY };

struct JoyCodeInfo {
	int joy;            // 0..3
	JoyCodeKind kind;
	int index;          // DIR: OSD_JOY_LEFT/RIGHT/UP/DOWN. BUTTON: 0-based, 0..31.
};

// False (and kind JOYCODE_NONE) for 0, IP_JOY_NONE and anything out of range.
bool joy_code_decode(int code, JoyCodeInfo* out);

// Binding code for button0 (0-based, 0..31) of joystick joyNum (0..3); 0 if
// either is out of range. Buttons 0..9 give the legacy codes.
int joy_code_for_button(int joyNum, int button0);

// Display name. "None" for 0, "Unknown" for anything that does not decode.
// Returns buf.
const char* joy_code_name(int code, char* buf, size_t buflen);

// Is the device pushed in this direction (OSD_JOY_LEFT/RIGHT/UP/DOWN)?
// Stick 0 always counts. On a device that is not gamepad-class, a later
// digital two-axis stick (the hat) counts as well: some arcade encoders
// report the joystick as a hat.
int joy_info_dir_pressed(const JOYSTICK_INFO* j, int dir);

// 0 for a button the device does not have.
int joy_info_button_pressed(const JOYSTICK_INFO* j, int button0);

// Any of the device's buttons.
int joy_info_any_button(const JOYSTICK_INFO* j);
