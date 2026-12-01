// ---------------------------------------------------------------------------- -
// Legacy MAME-Derived Module
// This file contains code originally developed as part of the M.A.M.E.(TM) Project.
// Portions of this file remain under the copyright of the original MAME authors
// and contributors. It has since been adapted and merged into the AAE (Another
// Arcade Emulator) project, with modernizations and enhancements applied.
//
// Integration:
//   This module is now part of the **AAE (Another Arcade Emulator)** codebase
//   and is integrated with its rendering, input, and emulation subsystems.
//
// Licensing Notice:
//   - Original portions of this code remain @ the M.A.M.E.(TM) Project and its
//     respective contributors under their original terms of distribution.
//   - Modifications, enhancements, and new code are @ 2025 Tim Cottrill and
//     released under the GNU General Public License v3 (GPLv3) or later.
//   - Redistribution must preserve both this notice and the original MAME
//     copyright acknowledgement.
//
// License:
//   This program is free software: you can redistribute it and/or modify
//   it under the terms of the GNU General Public License as published by
//   the Free Software Foundation, either version 3 of the License, or
//   (at your option) any later version.
//
//   This program is distributed in the hope that it will be useful,
//   but WITHOUT ANY WARRANTY; without even the implied warranty of
//   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
//   GNU General Public License for more details.
//
//   You should have received a copy of the GNU General Public License
//   along with this program. If not, see <https://www.gnu.org/licenses/>.
//
// Original Copyright:
//   This file is originally part of and copyright the M.A.M.E.(TM) Project.
//   For more information about MAME licensing, see the original MAME source
//   distribution and its associated license files.
//
// -----------------------------------------------------------------------------
//============================================================================
// AAE is a poorly written M.A.M.E (TM) derivitave based on early MAME 
// code, 0.29 through .90 mixed with code of my own. This emulator was 
// created solely for my amusement and learning and is provided only 
// as an archival experience. 
// 
// All MAME code used and abused in this emulator remains the copyright
// of the dedicated people who spend countless hours creating it. All
// MAME code should be annotated as belonging to the MAME TEAM.
//============================================================================
//
// AAE-vs-MAME divergence (2026-05-29): UI hotkeys (Cancel/Exit, Reset Machine,
// Open Menu, Toggle Throttle, Toggle FPS, Snapshot, and menu navigation) are
// represented as IPT_UI_* entries in inputport_defaults[] and are rebindable
// through the in-game KEY CONFIG (GLOBAL) menu. MAME keeps these in a
// separate ui-key configuration system. AAE bindings persist alongside game
// inputs in the same binary default.cfg file via save_default_keys() /
// load_default_keys(). The previously-hardcoded pseudo_to_key_code() switch
// in os_input.cpp is replaced with a table lookup (input_type_key()).
//
// Consequence: AAE's default.cfg is no longer format- or content-compatible
// with MAME's after a save round-trip from this build forward.
//
// IMPORTANT: New IPT_* enum values added in the future MUST be appended to
// the end of the enum in inptport.h, never inserted in the middle. The cfg
// file format stores 'type' as the raw numeric enum value; mid-enum inserts
// silently corrupt every existing cfg file.
//============================================================================


/***************************************************************************

  inptport.c

  Input ports handling

TODO:	remove the 1 analog device per port limitation
		support for inputports producing interrupts
		support for extra "real" hardware (PC throttle's, spinners etc)

***************************************************************************/

#include "aae_mame_driver.h"
#include "sys_log.h"
#include <math.h>
#include <string.h>
#include "inptport.h"
#include "osdepend.h"
#include "os_input.h"
#include "config.h"     // config.debug_profile_code (analog settings log)
#include "cab_shift.h"  // CabShiftOut: cabinet Start 1 shift layer
#include "analog_map.h"       // analog control decisions (pure helpers)
#include "analog_cfg_block.h" // per-game analog cfg trailing block
#include <vector>
#include "joystick.h"         // joy[], num_joysticks, joystick_find_by_id
#include "joy_shape_pass.h"   // joystick_get_shape_settings (dead zone per device type)
#include "stick_shape.h"      // stickshape::ToInt8
#include "dial_turns.h"       // dial_original_counts_per_turn (SPINNER 1:1)
#include "input_settings.h"   // input_settings_mouse_counts_per_turn (SPINNER 1:1)


/* Use the MRU code for 4way joysticks */
#define MRU_JOYSTICK

/* header identifying the version of the game.cfg file */
#define MAMECFGSTRING "MAMECFG\4"
#define MAMEDEFSTRING "MAMEDEF\3"

static unsigned short input_port_value[MAX_INPUT_PORTS];
static unsigned short input_vblank[MAX_INPUT_PORTS];

/* Assuming a maxium of one analog input device per port BW 101297 */
static struct InputPort* input_analog[MAX_INPUT_PORTS];
static int input_analog_current_value[MAX_INPUT_PORTS], input_analog_previous_value[MAX_INPUT_PORTS];
static int input_analog_init[MAX_INPUT_PORTS];

/* Per analog port: the saved choice, this frame's resolution, the Speed remainder and last frame's stick value. */
struct AnalogPortState
{
	AnalogControlCfg cfg;
	AnalogResolved res;
	SpeedAcc acc;
	float prev_v;
	AnalogSource last_src;   /* the source used on the previous frame: a change resets prev_v and acc */
	float dial_rem;          /* SPINNER 1:1: the fraction carried between frames */
};
static AnalogPortState analog_state[MAX_INPUT_PORTS];

static void analog_state_reset_one(AnalogPortState& s)
{
	s.cfg = AnalogControlCfg();
	s.res = AnalogResolved();
	s.res.src = AnalogSource();
	s.res.mode = AnalogMode::Auto;
	s.res.is_auto_src = true;
	s.res.binding_missing = false;
	s.acc = SpeedAcc();
	s.prev_v = 0.f;
	s.last_src = AnalogSource();
	s.dial_rem = 0.f;
}

static void analog_state_reset(void)
{
	for (int i = 0; i < MAX_INPUT_PORTS; i++)
		analog_state_reset_one(analog_state[i]);
}

AnalogControlCfg* analog_control_cfg(int port)
{
	return (port >= 0 && port < MAX_INPUT_PORTS) ? &analog_state[port].cfg : 0;
}

const AnalogResolved* analog_control_resolved(int port)
{
	return (port >= 0 && port < MAX_INPUT_PORTS) ? &analog_state[port].res : 0;
}

static int mouse_delta_x[OSD_MAX_JOY_ANALOG], mouse_delta_y[OSD_MAX_JOY_ANALOG];
static int analog_current_x[OSD_MAX_JOY_ANALOG], analog_current_y[OSD_MAX_JOY_ANALOG];
static int analog_previous_x[OSD_MAX_JOY_ANALOG], analog_previous_y[OSD_MAX_JOY_ANALOG];

static const char* input_port_tag[MAX_INPUT_PORTS];

//////////////////////////////////////////////////////
//Added for AAE Counter and Spulse ///////////////////
//////////////////////////////////////////////////////
typedef struct {
	int now;
	int prev;
	int s2;
	int s3;
	int timer;
} GM_Input;
GM_Input theinput[260];

// Reset accelerating-repeat and single-pulse state.
// Call this when switching games so stale key state doesn't carry over.
void reset_custom_input_state()
{
	for (int i = 0; i < 260; i++)
	{
		theinput[i].now = 0;
		theinput[i].prev = 0;
		theinput[i].s2 = 0;
		theinput[i].s3 = 0;
		theinput[i].timer = 0;
	}
}
//////////////////////////////////////////////////////
//END of Additions.                ///////////////////
//////////////////////////////////////////////////////

/***************************************************************************

  Configuration load/save

***************************************************************************/

char ipdn_defaultstrings[][MAX_DEFSTR_LEN] =
{
	"Off", "On", "No", "Yes", "Lives", "Bonus Life", "Difficulty", "Demo Sounds",
	"Coinage", "Coin A", "Coin B", "9 Coins/1 Credit", "8 Coins/1 Credit", "7 Coins/1 Credit", "6 Coins/1 Credit", "5 Coins/1 Credit",
	"4 Coins/1 Credit", "3 Coins/1 Credit", "2 Coins/1 Credit", "3 Coins/2 Credits", "4 Coins/3 Credits", "1 Coin/1 Credit", "3 Coins/4 Credits", "2 Coins/3 Credits",
	"1 Coin/2 Credits", "2 Coins/5 Credits", "1 Coin/3 Credits", "1 Coin/4 Credits", "1 Coin/5 Credits", "1 Coin/6 Credits", "1 Coin/7 Credits", "1 Coin/8 Credits",
	"1 Coin/9 Credits", "Free Play", "Cabinet", "Upright", "Cocktail", "Flip Screen", "Service Mode", "Pause",
	"Test", "Tilt", "Version", "Region", "International", "Japan", "USA", "Europe",
	"Asia", "World", "Hispanic", "Language", "English", "Japanese", "German", "French",
	"Italian", "Spanish", "Very Easy", "Easy", "Normal", "Medium", "Hard", "Harder",
	"Hardest", "Very Hard", "Very Low", "Low", "High", "Higher", "Highest", "Very High",
	"Players", "Controls", "Dual", "Single", "Game Time", "Continue Price", "Controller", "Light Gun",
	"Joystick", "Trackball", "Continues", "Allow Continue", "Level Select", "Infinite", "Stereo", "Mono",
	"Unused", "Unknown"
};


struct ipd inputport_defaults[] =
{
	// --- UI hotkeys (rebindable via KEY CONFIG (GLOBAL); see divergence note above) ---
	{ IPT_UI_PAUSE,         "Pause",            OSD_KEY_P,     0 },
	{ IPT_UI_CANCEL,        "Cancel / Exit",    OSD_KEY_ESC,   0 },
	{ IPT_UI_RESET_MACHINE, "Reset Machine",    OSD_KEY_F3,    0 },
	{ IPT_UI_CONFIGURE,     "Open Menu",        OSD_KEY_TAB,   0 },
	{ IPT_UI_THROTTLE,      "Toggle Throttle",  OSD_KEY_F10,   0 },
	{ IPT_UI_SHOW_FPS,      "Toggle FPS",       OSD_KEY_F11,   0 },
	{ IPT_UI_SNAPSHOT,      "Snapshot",         OSD_KEY_F12,   0 },
	{ IPT_UI_LEFT,          "Menu Left",        OSD_KEY_LEFT,  0 },
	{ IPT_UI_RIGHT,         "Menu Right",       OSD_KEY_RIGHT, 0 },
	{ IPT_UI_UP,            "Menu Up",          OSD_KEY_UP,    0 },
	{ IPT_UI_DOWN,          "Menu Down",        OSD_KEY_DOWN,  0 },
	{ IPT_UI_SELECT,        "Menu Select",      OSD_KEY_ENTER, 0 },
	// --- Game inputs ---
	{ IPT_COIN1,  "Coin 1",          OSD_KEY_5, OSD_JOY_FIRE10 },
	{ IPT_COIN2,  "Coin 2",          OSD_KEY_6, OSD_JOY_FIRE9 },
	{ IPT_COIN3,  "Coin 3",          OSD_KEY_3, 0 },
	{ IPT_COIN4,  "Coin 4",          OSD_KEY_4, 0 },
	{ IPT_TILT,   "Tilt",            OSD_KEY_T, IP_JOY_NONE },
	{ IPT_START1, "1 Player Start",  OSD_KEY_1, OSD_JOY_FIRE7 },
	{ IPT_START2, "2 Players Start", OSD_KEY_2, OSD_JOY_FIRE8 },
	{ IPT_START3, "3 Players Start", OSD_KEY_7, 0 },
	{ IPT_START4, "4 Players Start", OSD_KEY_8, 0 },

	{ IPT_JOYSTICK_UP | IPF_PLAYER1, "P1 Up",          OSD_KEY_UP,      OSD_JOY_UP    },
	{ IPT_JOYSTICK_DOWN | IPF_PLAYER1, "P1 Down",        OSD_KEY_DOWN,    OSD_JOY_DOWN  },
	{ IPT_JOYSTICK_LEFT | IPF_PLAYER1, "P1 Left",        OSD_KEY_LEFT,    OSD_JOY_LEFT  },
	{ IPT_JOYSTICK_RIGHT | IPF_PLAYER1, "P1 Right",       OSD_KEY_RIGHT,   OSD_JOY_RIGHT },
	{ IPT_BUTTON1 | IPF_PLAYER1, "P1 Button 1",    OSD_KEY_LCONTROL,OSD_JOY_FIRE1 },
	{ IPT_BUTTON2 | IPF_PLAYER1, "P1 Button 2",    OSD_KEY_ALT,     OSD_JOY_FIRE2 },
	{ IPT_BUTTON3 | IPF_PLAYER1, "P1 Button 3",    OSD_KEY_SPACE,   OSD_JOY_FIRE3 },
	{ IPT_BUTTON4 | IPF_PLAYER1, "P1 Button 4",    OSD_KEY_LSHIFT,  OSD_JOY_FIRE4 },
	{ IPT_BUTTON5 | IPF_PLAYER1, "P1 Button 5",    OSD_KEY_Z,       OSD_JOY_FIRE5 },
	{ IPT_BUTTON6 | IPF_PLAYER1, "P1 Button 6",    OSD_KEY_X,       OSD_JOY_FIRE6 },
	{ IPT_BUTTON7 | IPF_PLAYER1, "P1 Button 7",    OSD_KEY_C,       OSD_JOY_FIRE7 },
	{ IPT_BUTTON8 | IPF_PLAYER1, "P1 Button 8",    OSD_KEY_V,       OSD_JOY_FIRE8 },
	{ IPT_BUTTON9 | IPF_PLAYER1, "P1 Button 9",    OSD_KEY_B,       OSD_JOY_FIRE9 },
	{ IPT_BUTTON10 | IPF_PLAYER1, "P1 Button 10",   OSD_KEY_N,       OSD_JOY_FIRE10 },
	/* The second (fire) stick of twin-stick games defaults to the JOY2
	 * directions: the second pad if one is present, otherwise the first pad's
	 * right thumbstick (osd_joy_pressed fallback). Was buttons 1-4. A cfg
	 * saved against the old defaults is rejected by the loader (defaults
	 * differ) and the new ones apply. */
	{ IPT_JOYSTICKRIGHT_UP | IPF_PLAYER1, "P1 Right/Up",    OSD_KEY_I,       OSD_JOY2_UP },
	{ IPT_JOYSTICKRIGHT_DOWN | IPF_PLAYER1, "P1 Right/Down",  OSD_KEY_K,       OSD_JOY2_DOWN },
	{ IPT_JOYSTICKRIGHT_LEFT | IPF_PLAYER1, "P1 Right/Left",  OSD_KEY_J,       OSD_JOY2_LEFT },
	{ IPT_JOYSTICKRIGHT_RIGHT | IPF_PLAYER1, "P1 Right/Right", OSD_KEY_L,       OSD_JOY2_RIGHT },
	{ IPT_JOYSTICKLEFT_UP | IPF_PLAYER1, "P1 Left/Up",     OSD_KEY_E,       OSD_JOY_UP },
	{ IPT_JOYSTICKLEFT_DOWN | IPF_PLAYER1, "P1 Left/Down",   OSD_KEY_D,       OSD_JOY_DOWN },
	{ IPT_JOYSTICKLEFT_LEFT | IPF_PLAYER1, "P1 Left/Left",   OSD_KEY_S,       OSD_JOY_LEFT },
	{ IPT_JOYSTICKLEFT_RIGHT | IPF_PLAYER1, "P1 Left/Right",  OSD_KEY_F,       OSD_JOY_RIGHT },

	{ IPT_JOYSTICK_UP | IPF_PLAYER2, "P2 Up",          OSD_KEY_R,       OSD_JOY2_UP    },
	{ IPT_JOYSTICK_DOWN | IPF_PLAYER2, "P2 Down",        OSD_KEY_F,       OSD_JOY2_DOWN  },
	{ IPT_JOYSTICK_LEFT | IPF_PLAYER2, "P2 Left",        OSD_KEY_D,       OSD_JOY2_LEFT  },
	{ IPT_JOYSTICK_RIGHT | IPF_PLAYER2, "P2 Right",       OSD_KEY_G,       OSD_JOY2_RIGHT },
	{ IPT_BUTTON1 | IPF_PLAYER2, "P2 Button 1",    OSD_KEY_A,       OSD_JOY2_FIRE1 },
	{ IPT_BUTTON2 | IPF_PLAYER2, "P2 Button 2",    OSD_KEY_S,       OSD_JOY2_FIRE2 },
	{ IPT_BUTTON3 | IPF_PLAYER2, "P2 Button 3",    OSD_KEY_Q,       OSD_JOY2_FIRE3 },
	{ IPT_BUTTON4 | IPF_PLAYER2, "P2 Button 4",    OSD_KEY_W,       OSD_JOY2_FIRE4 },
	{ IPT_BUTTON5 | IPF_PLAYER2, "P2 Button 5",    0,               OSD_JOY2_FIRE5 },
	{ IPT_BUTTON6 | IPF_PLAYER2, "P2 Button 6",    0,               OSD_JOY2_FIRE6 },
	{ IPT_BUTTON7 | IPF_PLAYER2, "P2 Button 7",    0,               OSD_JOY2_FIRE7 },
	{ IPT_BUTTON8 | IPF_PLAYER2, "P2 Button 8",    0,               OSD_JOY2_FIRE8 },
	{ IPT_BUTTON9 | IPF_PLAYER2, "P2 Button 9",    0,				OSD_JOY_FIRE9 },
	{ IPT_BUTTON10 | IPF_PLAYER2, "P2 Button 10",   0,				OSD_JOY_FIRE10 },
	{ IPT_JOYSTICKRIGHT_UP | IPF_PLAYER2, "P2 Right/Up",    0,               0 },
	{ IPT_JOYSTICKRIGHT_DOWN | IPF_PLAYER2, "P2 Right/Down",  0,               0 },
	{ IPT_JOYSTICKRIGHT_LEFT | IPF_PLAYER2, "P2 Right/Left",  0,               0 },
	{ IPT_JOYSTICKRIGHT_RIGHT | IPF_PLAYER2, "P2 Right/Right", 0,               0 },
	{ IPT_JOYSTICKLEFT_UP | IPF_PLAYER2, "P2 Left/Up",     0,               0 },
	{ IPT_JOYSTICKLEFT_DOWN | IPF_PLAYER2, "P2 Left/Down",   0,               0 },
	{ IPT_JOYSTICKLEFT_LEFT | IPF_PLAYER2, "P2 Left/Left",   0,               0 },
	{ IPT_JOYSTICKLEFT_RIGHT | IPF_PLAYER2, "P2 Left/Right",  0,               0 },

	{ IPT_JOYSTICK_UP | IPF_PLAYER3, "P3 Up",          OSD_KEY_I,       OSD_JOY3_UP    },
	{ IPT_JOYSTICK_DOWN | IPF_PLAYER3, "P3 Down",        OSD_KEY_K,       OSD_JOY3_DOWN  },
	{ IPT_JOYSTICK_LEFT | IPF_PLAYER3, "P3 Left",        OSD_KEY_J,       OSD_JOY3_LEFT  },
	{ IPT_JOYSTICK_RIGHT | IPF_PLAYER3, "P3 Right",       OSD_KEY_L,       OSD_JOY3_RIGHT },
	{ IPT_BUTTON1 | IPF_PLAYER3, "P3 Button 1",    OSD_KEY_RCONTROL,OSD_JOY3_FIRE1 },
	{ IPT_BUTTON2 | IPF_PLAYER3, "P3 Button 2",    OSD_KEY_RSHIFT,  OSD_JOY3_FIRE2 },
	{ IPT_BUTTON3 | IPF_PLAYER3, "P3 Button 3",    OSD_KEY_ENTER,   OSD_JOY3_FIRE3 },
	{ IPT_BUTTON4 | IPF_PLAYER3, "P3 Button 4",    0,               OSD_JOY3_FIRE4 },

	{ IPT_JOYSTICK_UP | IPF_PLAYER4, "P4 Up",          0,               OSD_JOY4_UP    },
	{ IPT_JOYSTICK_DOWN | IPF_PLAYER4, "P4 Down",        0,               OSD_JOY4_DOWN  },
	{ IPT_JOYSTICK_LEFT | IPF_PLAYER4, "P4 Left",        0,               OSD_JOY4_LEFT  },
	{ IPT_JOYSTICK_RIGHT | IPF_PLAYER4, "P4 Right",       0,               OSD_JOY4_RIGHT },
	{ IPT_BUTTON1 | IPF_PLAYER4, "P4 Button 1",    0,               OSD_JOY4_FIRE1 },
	{ IPT_BUTTON2 | IPF_PLAYER4, "P4 Button 2",    0,               OSD_JOY4_FIRE2 },
	{ IPT_BUTTON3 | IPF_PLAYER4, "P4 Button 3",    0,               OSD_JOY4_FIRE3 },
	{ IPT_BUTTON4 | IPF_PLAYER4, "P4 Button 4",    0,               OSD_JOY4_FIRE4 },

	{ IPT_PADDLE | IPF_PLAYER1,  "Paddle",        OSD_KEY_LEFT,  OSD_JOY_LEFT },
	{ (IPT_PADDLE | IPF_PLAYER1) + IPT_EXTENSION,             "Paddle",        OSD_KEY_RIGHT, OSD_JOY_RIGHT  },
	{ IPT_PADDLE | IPF_PLAYER2,  "Paddle 2",      OSD_KEY_D,     OSD_JOY2_LEFT },
	{ (IPT_PADDLE | IPF_PLAYER2) + IPT_EXTENSION,             "Paddle 2",      OSD_KEY_G,     OSD_JOY2_RIGHT },
	{ IPT_PADDLE | IPF_PLAYER3,  "Paddle 3",      OSD_KEY_J,     OSD_JOY3_LEFT },
	{ (IPT_PADDLE | IPF_PLAYER3) + IPT_EXTENSION,             "Paddle 3",      OSD_KEY_L,     OSD_JOY3_RIGHT },
	{ IPT_PADDLE | IPF_PLAYER4,  "Paddle 4",      0,             OSD_JOY4_LEFT },
	{ (IPT_PADDLE | IPF_PLAYER4) + IPT_EXTENSION,             "Paddle 4",      0,             OSD_JOY4_RIGHT },
	{ IPT_DIAL | IPF_PLAYER1,    "Dial",          OSD_KEY_LEFT,  OSD_JOY_LEFT },
	{ (IPT_DIAL | IPF_PLAYER1) + IPT_EXTENSION,               "Dial",          OSD_KEY_RIGHT, OSD_JOY_RIGHT },
	{ IPT_DIAL | IPF_PLAYER2,    "Dial 2",        OSD_KEY_D,     OSD_JOY2_LEFT },
	{ (IPT_DIAL | IPF_PLAYER2) + IPT_EXTENSION,               "Dial 2",      OSD_KEY_G,     OSD_JOY2_RIGHT },
	{ IPT_DIAL | IPF_PLAYER3,    "Dial 3",        OSD_KEY_J,     OSD_JOY3_LEFT },
	{ (IPT_DIAL | IPF_PLAYER3) + IPT_EXTENSION,               "Dial 3",      OSD_KEY_L,     OSD_JOY3_RIGHT },
	{ IPT_DIAL | IPF_PLAYER4,    "Dial 4",        0, 0 },
	{ (IPT_DIAL | IPF_PLAYER4) + IPT_EXTENSION,               "Dial 4",        0, 0 },

	{ IPT_TRACKBALL_X | IPF_PLAYER1, "Track X",   OSD_KEY_LEFT,  OSD_JOY_LEFT },
	{ (IPT_TRACKBALL_X | IPF_PLAYER1) + IPT_EXTENSION,                 "Track X",   OSD_KEY_RIGHT, OSD_JOY_RIGHT },
	{ IPT_TRACKBALL_X | IPF_PLAYER2, "Track X 2", OSD_KEY_D,     OSD_JOY2_LEFT },
	{ (IPT_TRACKBALL_X | IPF_PLAYER2) + IPT_EXTENSION,                 "Track X 2", OSD_KEY_G,     OSD_JOY2_RIGHT },
	{ IPT_TRACKBALL_X | IPF_PLAYER3, "Track X 3", OSD_KEY_J,     OSD_JOY3_LEFT },
	{ (IPT_TRACKBALL_X | IPF_PLAYER3) + IPT_EXTENSION,                 "Track X 3", OSD_KEY_L,     OSD_JOY3_RIGHT },
	{ IPT_TRACKBALL_X | IPF_PLAYER4, "Track X 4", 0, 0 },
	{ (IPT_TRACKBALL_X | IPF_PLAYER4) + IPT_EXTENSION,                 "Track X 4", 0, 0 },

	{ IPT_TRACKBALL_Y | IPF_PLAYER1, "Track Y",   OSD_KEY_UP,    OSD_JOY_UP },
	{ (IPT_TRACKBALL_Y | IPF_PLAYER1) + IPT_EXTENSION,                 "Track Y",   OSD_KEY_DOWN,  OSD_JOY_DOWN },
	{ IPT_TRACKBALL_Y | IPF_PLAYER2, "Track Y 2", OSD_KEY_R,     OSD_JOY2_UP },
	{ (IPT_TRACKBALL_Y | IPF_PLAYER2) + IPT_EXTENSION,                 "Track Y 2", OSD_KEY_F,     OSD_JOY2_DOWN },
	{ IPT_TRACKBALL_Y | IPF_PLAYER3, "Track Y 3", OSD_KEY_I,     OSD_JOY3_UP },
	{ (IPT_TRACKBALL_Y | IPF_PLAYER3) + IPT_EXTENSION,                 "Track Y 3", OSD_KEY_K,     OSD_JOY3_DOWN },
	{ IPT_TRACKBALL_Y | IPF_PLAYER4, "Track Y 4", 0, 0 },
	{ (IPT_TRACKBALL_Y | IPF_PLAYER4) + IPT_EXTENSION,                 "Track Y 4", 0, 0 },

	{ IPT_AD_STICK_X | IPF_PLAYER1, "AD Stick X",   OSD_KEY_LEFT,  OSD_JOY_LEFT },
	{ (IPT_AD_STICK_X | IPF_PLAYER1) + IPT_EXTENSION,                "AD Stick X",   OSD_KEY_RIGHT, OSD_JOY_RIGHT },
	{ IPT_AD_STICK_X | IPF_PLAYER2, "AD Stick X 2", OSD_KEY_D,     OSD_JOY2_LEFT },
	{ (IPT_AD_STICK_X | IPF_PLAYER2) + IPT_EXTENSION,                "AD Stick X 2", OSD_KEY_G,     OSD_JOY2_RIGHT },
	{ IPT_AD_STICK_X | IPF_PLAYER3, "AD Stick X 3", OSD_KEY_J,     OSD_JOY3_LEFT },
	{ (IPT_AD_STICK_X | IPF_PLAYER3) + IPT_EXTENSION,                "AD Stick X 3", OSD_KEY_L,     OSD_JOY3_RIGHT },
	{ IPT_AD_STICK_X | IPF_PLAYER4, "AD Stick X 4", 0, 0 },
	{ (IPT_AD_STICK_X | IPF_PLAYER4) + IPT_EXTENSION,                "AD Stick X 4", 0, 0 },

	{ IPT_AD_STICK_Y | IPF_PLAYER1, "AD Stick Y",   OSD_KEY_UP,    OSD_JOY_UP },
	{ (IPT_AD_STICK_Y | IPF_PLAYER1) + IPT_EXTENSION,                "AD Stick Y",   OSD_KEY_DOWN,  OSD_JOY_DOWN },
	{ IPT_AD_STICK_Y | IPF_PLAYER2, "AD Stick Y 2", OSD_KEY_R,     OSD_JOY2_UP },
	{ (IPT_AD_STICK_Y | IPF_PLAYER2) + IPT_EXTENSION,                "AD Stick Y 2", OSD_KEY_F,     OSD_JOY2_DOWN },
	{ IPT_AD_STICK_Y | IPF_PLAYER3, "AD Stick Y 3", OSD_KEY_I,     OSD_JOY3_UP },
	{ (IPT_AD_STICK_Y | IPF_PLAYER3) + IPT_EXTENSION,                "AD Stick Y 3", OSD_KEY_K,     OSD_JOY3_DOWN },
	{ IPT_AD_STICK_Y | IPF_PLAYER4, "AD Stick Y 4", 0, 0 },
	{ (IPT_AD_STICK_Y | IPF_PLAYER4) + IPT_EXTENSION,                "AD Stick Y 4", 0, 0 },

	{ IPT_UNKNOWN,             "UNKNOWN",         IP_KEY_NONE,     IP_JOY_NONE },
	{ IPT_EXIT,                "Exit",            IP_KEY_NONE,     IP_JOY_NONE },
	{ IPT_SPULSE,              "GUI Input",       IP_KEY_NONE,     IP_JOY_NONE },
	{ IPT_END,                 0,                 0,     0 }	/* returned when there is no match */
};

// ---------------------------------------------------------------------------
// input_type_key
// Returns the current keyboard binding for an input type with a row in
// inputport_defaults[]. Returns OSD_KEY_NONE if no row found. Used by
// os_input.cpp's pseudo_to_key_code() to route logical UI keycodes through
// the user-rebindable table instead of a hardcoded switch.
// ---------------------------------------------------------------------------
int input_type_key(int type)
{
	for (int i = 0; inputport_defaults[i].type != IPT_END; ++i) {
		if (inputport_defaults[i].type == (UINT32)type)
			return inputport_defaults[i].keyboard;
	}
	return OSD_KEY_NONE;
}

// ---------------------------------------------------------------------------
// input_type_joy
// The joystick counterpart: the current joystick binding for an input type
// with a row in inputport_defaults[], or 0 (none) if there is no row. Used
// for Open Menu / Pause / Cancel and for the cabinet Start 1 shift layer.
// ---------------------------------------------------------------------------
int input_type_joy(int type)
{
	for (int i = 0; inputport_defaults[i].type != IPT_END; ++i) {
		if (inputport_defaults[i].type == (UINT32)type)
			return inputport_defaults[i].joystick;
	}
	return 0;
}

/* The compiled default table as built, captured once before default.cfg is
 * applied. default.cfg used to overwrite every entry of inputport_defaults[]
 * wholesale and was re-saved at every exit, so once the file existed no
 * change to the compiled defaults could ever reach the user (the Black Widow
 * fire-stick default was pinned to the old buttons this way). Format 4 stores,
 * next to each saved binding, the compiled default it was saved against; on
 * load only bindings the user actually changed from that baseline are
 * applied, so a binding still at its old compiled default follows the new
 * compiled default. Format 3 files (no baseline) are applied as before. */
#define MAMEDEFSTRING_V4 "MAMEDEF\4"
#define MAX_COMPILED_DEFAULTS 1024
static UINT16 compiled_def_key[MAX_COMPILED_DEFAULTS], compiled_def_joy[MAX_COMPILED_DEFAULTS];
static int compiled_def_count = -1;

static void capture_compiled_defaults(void)
{
	if (compiled_def_count >= 0) return;
	int i = 0;
	while (inputport_defaults[i].type != IPT_END && i < MAX_COMPILED_DEFAULTS)
	{
		compiled_def_key[i] = inputport_defaults[i].keyboard;
		compiled_def_joy[i] = inputport_defaults[i].joystick;
		i++;
	}
	compiled_def_count = i;
}

int input_default_binding(UINT32 type, int* keyboard, int* joystick)
{
	capture_compiled_defaults();
	for (int i = 0; i < compiled_def_count && inputport_defaults[i].type != IPT_END; i++)
	{
		if (inputport_defaults[i].type == type)
		{
			if (keyboard) *keyboard = compiled_def_key[i];
			if (joystick) *joystick = compiled_def_joy[i];
			return 1;
		}
	}
	return 0;
}

static void load_default_keys(void)
{
	void* f;

	capture_compiled_defaults();

	if ((f = osd_fopen("default", 0, OSD_FILETYPE_CONFIG, 0)) != 0)
	{
		char buf[8];
		int v4;

		/* read header */
		if (osd_fread(f, buf, 8) != 8)
			goto getout;
		if (memcmp(buf, MAMEDEFSTRING_V4, 8) == 0)
			v4 = 1;
		else if (memcmp(buf, MAMEDEFSTRING, 8) == 0)
			v4 = 0;
		else
			goto getout;	/* header invalid */

		for (;;)
		{
			UINT32 type;
			UINT16 keyboard, joystick, base_keyboard = 0, base_joystick = 0;
			int i;

			if (readint(f, &type) != 0)
				goto getout;
			if (readword(f, &keyboard) != 0)
				goto getout;
			if (readword(f, &joystick) != 0)
				goto getout;
			if (v4)
			{
				if (readword(f, &base_keyboard) != 0)
					goto getout;
				if (readword(f, &base_joystick) != 0)
					goto getout;
				/* never customized from its baseline: let the compiled default stand */
				if (keyboard == base_keyboard && joystick == base_joystick)
					continue;
			}

			i = 0;
			while (inputport_defaults[i].type != IPT_END)
			{
				if (inputport_defaults[i].type == type)
				{
					inputport_defaults[i].keyboard = keyboard;
					inputport_defaults[i].joystick = joystick;
				}
				i++;
			}
		}

	getout:
		osd_fclose(f);
	}
}

static void save_default_keys(void)
{
	void* f;

	if ((f = osd_fopen("default", 0, OSD_FILETYPE_CONFIG, 1)) != 0)
	{
		int i;

		capture_compiled_defaults();

		/* write header (format 4: binding + the compiled baseline it was saved against) */
		osd_fwrite(f, MAMEDEFSTRING_V4, 8);

		i = 0;
		while (inputport_defaults[i].type != IPT_END)
		{
			writeint(f, inputport_defaults[i].type);
			writeword(f, inputport_defaults[i].keyboard);
			writeword(f, inputport_defaults[i].joystick);
			writeword(f, (i < compiled_def_count) ? compiled_def_key[i] : inputport_defaults[i].keyboard);
			writeword(f, (i < compiled_def_count) ? compiled_def_joy[i] : inputport_defaults[i].joystick);
			i++;
		}

		osd_fclose(f);
	}
}

static int readip(void* f, struct InputPort* in)
{
	if (readint(f, &in->type) != 0)
		return -1;
	if (readword(f, &in->mask) != 0)
		return -1;
	if (readword(f, &in->default_value) != 0)
		return -1;
	if (readword(f, &in->keyboard) != 0)
		return -1;
	if (readword(f, &in->joystick) != 0)
		return -1;

	return 0;
}

static void writeip(void* f, struct InputPort* in)
{
	writeint(f, in->type);
	writeword(f, in->mask);
	writeword(f, in->default_value);
	writeword(f, in->keyboard);
	writeword(f, in->joystick);
}

/* Which input_analog[] ports hold an analog control (input_analog[] itself is not filled at load time). */
static int analog_ports_of_machine(bool* is_analog /* MAX_INPUT_PORTS */)
{
	int port = -1;
	for (int i = 0; i < MAX_INPUT_PORTS; i++)
		is_analog[i] = false;
	for (struct InputPort* in = Machine->input_ports; in->type != IPT_END; in++)
	{
		if (in->type == IPT_PORT)
		{
			port++;
			continue;
		}
		const int t = in->type & ~IPF_MASK;
		if (port >= 0 && port < MAX_INPUT_PORTS && t > IPT_ANALOG_START && t < IPT_ANALOG_END)
			is_analog[port] = true;
	}
	return port + 1;
}

/* Reads the optional trailing analog block (after both port arrays) and applies its valid entries. */
static void load_analog_cfg_block(void* f)
{
	std::vector<uint8_t> buf;
	uint8_t chunk[1024];
	while (buf.size() < 65536)
	{
		const int n = osd_fread(f, chunk, sizeof(chunk));
		if (n <= 0)
			break;
		buf.insert(buf.end(), chunk, chunk + n);
	}
	if (buf.empty())
		return;

	std::vector<AnalogCfgEntry> entries;
	if (!analog_cfg_decode(buf.data(), buf.size(), entries))
	{
		LOG_INFO("analog cfg block ignored (unreadable)");
		return;
	}
	bool is_analog[MAX_INPUT_PORTS];
	const int port_count = analog_ports_of_machine(is_analog);
	for (size_t i = 0; i < entries.size(); i++)
	{
		if (!analog_cfg_entry_valid(entries[i], is_analog, port_count < MAX_INPUT_PORTS ? port_count : MAX_INPUT_PORTS))
			continue;
		*analog_control_cfg(entries[i].port) = entries[i].cfg;
	}
}

int load_input_port_settings(void)
{
	void* f;

	LOG_INFO("Setting Default Keys");

	analog_state_reset();   // every path, including no cfg file

	load_default_keys();

	// Reset accelerating-repeat and single-pulse state for the new game.
	reset_custom_input_state();


	LOG_INFO("opening File");

	if ((f = osd_fopen(Machine->gamedrv->name, 0, OSD_FILETYPE_CONFIG, 0)) != 0)
	{
		struct InputPort* in;
		unsigned int total, savedtotal;
		char buf[8];
		//int i;

		in = Machine->gamedrv->input_ports;
		
		/* calculate the size of the array */
		total = 0;
		while (in->type != IPT_END)
		{
			total++;
			in++;
		}

		/* read header */
		if (osd_fread(f, buf, 8) != 8)
			goto getout;
		if (memcmp(buf, MAMECFGSTRING, 8) != 0)
			goto getout;	/* header invalid */

		/* read array size */
		if (readint(f, &savedtotal) != 0)
			goto getout;
		if (total != savedtotal)
			goto getout;	/* different size */

		/* read the original settings and compare them with the ones defined in the driver */
		in = Machine->gamedrv->input_ports;
		while (in->type != IPT_END)
		{
			struct InputPort saved;

			if (readip(f, &saved) != 0)
				goto getout;

			if (in->mask != saved.mask ||
				in->default_value != saved.default_value ||
				in->type != saved.type ||
				in->keyboard != saved.keyboard ||
				in->joystick != saved.joystick)
				goto getout;	/* the default values are different */

			in++;
		}

		/* read the current settings */
		in = Machine->input_ports;
		while (in->type != IPT_END)
		{
			if (readip(f, in) != 0)
				goto getout;
			in++;
		}

		/* optional trailing block: per-game analog control choices */
		load_analog_cfg_block(f);

	getout:
		osd_fclose(f);
	}

	// Debug: digital bindings the cfg changed away from the driver defaults
	// (keyboard / joystick codes), so a stale per-game cfg is visible.
	if (config.debug_profile_code)
	{
		struct InputPort* p = Machine->input_ports;
		struct InputPort* base = Machine->gamedrv->input_ports;
		while (p->type != IPT_END)
		{
			struct InputPort* d = base + (p - Machine->input_ports);
			if (p->keyboard != d->keyboard || p->joystick != d->joystick)
				LOG_INFO("binding '%s': cfg key %d joy %d (driver default key %d joy %d; resolved default key %d joy %d)",
					input_port_name(p), p->keyboard, p->joystick, d->keyboard, d->joystick,
					input_port_key(d), input_port_joy(d));
			p++;
		}
	}

	// Debug: the EFFECTIVE analog settings after the cfg load. The cfg's
	// "current settings" pass above overwrites each port entry wholesale,
	// including an analog extension entry's type word, which carries the
	// sensitivity and key-delta bits - so a value changed in the menu and
	// saved to cfg silently overrides the driver's defaults on every later run.
	if (config.debug_profile_code)
	{
		struct InputPort* p = Machine->input_ports;
		struct InputPort* base = Machine->gamedrv->input_ports;
		while (p->type != IPT_END)
		{
			/* IP_GET_SENSITIVITY / IP_GET_DELTA take the ANALOG entry and read
			 * the extension entry that follows it */
			if ((p->type & ~IPF_MASK) == IPT_EXTENSION && p > Machine->input_ports)
			{
				struct InputPort* a = p - 1;
				struct InputPort* d = base + (a - Machine->input_ports);
				LOG_INFO("analog port '%s': effective sensitivity %d%% keydelta %d (driver default %d%% / %d)",
					input_port_name(a), IP_GET_SENSITIVITY(a), IP_GET_DELTA(a),
					IP_GET_SENSITIVITY(d), IP_GET_DELTA(d));
			}
			p++;
		}
	}

	//Update the input port tags regardless if there is a save file or not.
	memset(&input_port_tag, 0, sizeof(input_port_tag));
	struct InputPort* in = Machine->input_ports;
	LOG_INFO("Gamenum here in input ports is %d", gamenum);
	int temp = 0;

	while (in->type != IPT_END)
	{
		//Update input port definitions
		if (in->tag)
		{
			input_port_tag[temp] = in->tag;
			//LOG_INFO("Tag %s :: Num %d", in->tag, temp);
			temp++;
		}

		in++;
	}

	/* All analog ports need initialization */
	{
		int i;
		for (i = 0; i < MAX_INPUT_PORTS; i++)
			input_analog_init[i] = 1;
	}

	update_input_ports();

	/* if we didn't find a saved config, return 0 so the main core knows that it */
	/* is the first time the game is run and it should diplay the disclaimer. */
	if (f) return 1;
	else return 0;
}

void save_input_port_settings(void)
{
	void* f;

	save_default_keys();
	LOG_INFO("Saving input port settings (in function)");
	if ((f = osd_fopen(Machine->gamedrv->name, 0, OSD_FILETYPE_CONFIG, 1)) != 0)
	{
		struct InputPort* in;
		int total;

		in = Machine->gamedrv->input_ports;
		/* calculate the size of the array */
		total = 0;
		while (in->type != IPT_END)
		{
			total++;
			in++;
		}

		/* write header */
		osd_fwrite(f, MAMECFGSTRING, 8);
		/* write array size */
		writeint(f, total);
		/* write the original settings as defined in the driver */
		in = Machine->gamedrv->input_ports;
		while (in->type != IPT_END)
		{
			writeip(f, in);
			in++;
		}
		/* write the current settings */
		in = Machine->input_ports;
		while (in->type != IPT_END)
		{
			writeip(f, in);
			in++;
		}

		/* trailing analog block, only when a control is not at its default */
		{
			std::vector<AnalogCfgEntry> entries;
			for (int p = 0; p < MAX_INPUT_PORTS; p++)
			{
				const AnalogControlCfg* c = analog_control_cfg(p);
				if (c && !analog_cfg_is_default(*c))
				{
					AnalogCfgEntry e;
					e.port = static_cast<uint8_t>(p);
					e.cfg = *c;
					entries.push_back(e);
				}
			}
			if (!entries.empty())
			{
				std::vector<uint8_t> block;
				analog_cfg_encode(entries.data(), static_cast<int>(entries.size()), block);
				osd_fwrite(f, block.data(), static_cast<int>(block.size()));
			}
		}
		osd_fclose(f);
	}
}

/* Note that the following 3 routines have slightly different meanings with analog ports */
const char* input_port_name(const struct InputPort* in)
{
	int i, type;

	if (in->name != IP_NAME_DEFAULT) return in->name;

	i = 0;

	if ((in->type & ~IPF_MASK) == IPT_EXTENSION)
		type = (in - 1)->type & (~IPF_MASK | IPF_PLAYERMASK);
	else
		type = in->type & (~IPF_MASK | IPF_PLAYERMASK);

	while (inputport_defaults[i].type != IPT_END &&
		inputport_defaults[i].type != (UINT32)type)
		i++;

	if ((in->type & ~IPF_MASK) == IPT_EXTENSION)
		return inputport_defaults[i + 1].name;
	else
		return inputport_defaults[i].name;
}

int input_port_type_key(int type)
{
	int i;

	i = 0;

	while (inputport_defaults[i].type != IPT_END &&
		inputport_defaults[i].type != (UINT32)type)
		i++;

	return inputport_defaults[i].keyboard;
}

int input_port_type_joy(int type)
{
	int i;

	i = 0;

	while (inputport_defaults[i].type != IPT_END &&
		inputport_defaults[i].type != (UINT32)type)
		i++;

	return inputport_defaults[i].joystick;
}

int input_port_key(const struct InputPort* in)
{
	int i, type;

	while (in->keyboard == IP_KEY_PREVIOUS) in--;

	if ((in->type & ~IPF_MASK) == IPT_EXTENSION)
	{
		type = (in - 1)->type & (~IPF_MASK | IPF_PLAYERMASK);
		/* if port is disabled, or cheat with cheats disabled, return no key */
		if (((in - 1)->type & IPF_UNUSED))//|| (!options.cheat && ((in - 1)->type & IPF_CHEAT)))
			return IP_KEY_NONE;
	}
	else
	{
		type = in->type & (~IPF_MASK | IPF_PLAYERMASK);
		/* if port is disabled, or cheat with cheats disabled, return no key */
		if ((in->type & IPF_UNUSED))//|| (!options.cheat && (in->type & IPF_CHEAT)))
			return IP_KEY_NONE;
	}

	if (in->keyboard != IP_KEY_DEFAULT) return in->keyboard;

	i = 0;

	while (inputport_defaults[i].type != IPT_END &&
		inputport_defaults[i].type != (UINT32)type)
		i++;

	if ((in->type & ~IPF_MASK) == IPT_EXTENSION)
		return inputport_defaults[i + 1].keyboard;
	else
		return inputport_defaults[i].keyboard;
}

/* Joystick check for a digital port bit. Player 1's IPT_JOYSTICKRIGHT_* (the
   fire stick of Black Widow / Robotron) goes through the twin-stick rule in
   osd_joy_pressed_fire_stick; everything else is a plain osd_joy_pressed. */
static int port_joy_pressed(const struct InputPort* in, int joy)
{
	const int basetype = (in->type & ~IPF_MASK);
	if (basetype >= IPT_JOYSTICKRIGHT_UP && basetype <= IPT_JOYSTICKRIGHT_RIGHT &&
		(in->type & IPF_PLAYERMASK) == IPF_PLAYER1)
		return osd_joy_pressed_fire_stick(joy);
	/* 4-way direction inputs: an analog stick reports one direction at a time. */
	if (basetype >= IPT_JOYSTICK_UP && basetype <= IPT_JOYSTICKLEFT_RIGHT && (in->type & IPF_4WAY))
		return osd_joy_pressed_4way(joy);
	return osd_joy_pressed(joy);
}

/* The joystick half of a digital port bit as the GAME should see it, with the
   cabinet Start 1 shift layer applied (cab_shift.h, osd_cab_shift_poll):

     - Start 1 is not passed on while it is held. If it is released without
       having been used as shift, the game gets a short press at that moment.
     - While Start 1 is held, Start 2 and Player 1's stick are withheld: they
       are the second half of a shift combination, not game input.

   Only a Start 1 bound to the same joystick code as the global table is
   substituted - that is the button the shift layer is watching. With the
   layer off this is exactly port_joy_pressed. Keyboard bindings are not
   touched. */
static int cab_port_joy_pressed(const struct InputPort* in, int joy)
{
	if (joy == 0 || joy == IP_JOY_NONE)
		return 0;

	if (osd_cab_shift_active())
	{
		const CabShiftOut* cab = osd_cab_shift();
		const int basetype = (in->type & ~IPF_MASK);

		if (basetype == IPT_START1 && joy == input_type_joy(IPT_START1))
			return cab->start1_to_game ? 1 : 0;

		if (cab->swallow)
		{
			if (basetype == IPT_START2)
				return 0;
			if (basetype >= IPT_JOYSTICK_UP && basetype <= IPT_JOYSTICKLEFT_RIGHT &&
				(in->type & IPF_PLAYERMASK) == IPF_PLAYER1)
				return 0;
		}
	}

	return port_joy_pressed(in, joy);
}

int input_port_joy(const struct InputPort* in)
{
	int i, type;

	while (in->joystick == IP_JOY_PREVIOUS) in--;

	if ((in->type & ~IPF_MASK) == IPT_EXTENSION)
	{
		type = (in - 1)->type & (~IPF_MASK | IPF_PLAYERMASK);
		/* if port is disabled, or cheat with cheats disabled, return no joy */
		if (((in - 1)->type & IPF_UNUSED) || (!options.cheat && ((in - 1)->type & IPF_CHEAT)))
			return IP_JOY_NONE;
	}
	else
	{
		type = in->type & (~IPF_MASK | IPF_PLAYERMASK);
		/* if port is disabled, or cheat with cheats disabled, return no joy */
		if ((in->type & IPF_UNUSED) || (!options.cheat && (in->type & IPF_CHEAT)))
			return IP_JOY_NONE;
	}

	if (in->joystick != IP_JOY_DEFAULT) return in->joystick;

	i = 0;

	while (inputport_defaults[i].type != IPT_END &&
		inputport_defaults[i].type != (UINT32)type)
		i++;

	if ((in->type & ~IPF_MASK) == IPT_EXTENSION)
		return inputport_defaults[i + 1].joystick;
	else
		return inputport_defaults[i].joystick;
}

void inputport_vblank_begin(void)
{
	int port;

	for (port = 0; port < MAX_INPUT_PORTS; port++)
	{
		if (input_vblank[port])
		{
			input_port_value[port] ^= input_vblank[port];
		}
	}
}

static AnalogDev analog_dev_from_index(int idx)
{
	AnalogDev d;
	if (idx < 0 || idx >= num_joysticks || idx >= MAX_JOYSTICKS)
		return d;
	d.joy_index = idx;
	d.present = true;
	d.is_gamepad = joy[idx].is_gamepad != 0;
	d.num_sticks = joy[idx].num_sticks;
	JoyDeviceShape shape;
	if (joystick_get_device_shape(idx, &shape))
	{
		// The device's resolved class and dead zone (class, device and game layers).
		d.tuned_gamepad = shape.cls == JoyClass::Gamepad;
		d.deadzone = shape.params.deadzone;
	}
	else
	{
		const JoyShapeSettings ss = joystick_get_shape_settings();
		d.tuned_gamepad = d.is_gamepad;
		d.deadzone = d.is_gamepad ? ss.pad.deadzone : ss.arcade.deadzone;
	}
	return d;
}

/* True when an IPT_JOYSTICK* input of the same player uses decjoy or incjoy as its joystick code. */
static bool player_joystick_input_uses_codes(int playerBits, int decjoy, int incjoy)
{
	if (!Machine || !Machine->input_ports)
		return false;
	for (const struct InputPort* p = Machine->input_ports; p->type != IPT_END; ++p)
	{
		const int t = p->type & ~IPF_MASK;
		if (t < IPT_JOYSTICK_UP || t > IPT_JOYSTICKLEFT_RIGHT)
			continue;
		if ((p->type & IPF_PLAYERMASK) != playerBits)
			continue;
		const int c = input_port_joy(p);
		if (c != 0 && c != IP_JOY_NONE && (c == decjoy || c == incjoy))
			return true;
	}
	return false;
}

/* Once per frame per analog port: which stick drives it, and how. Runs again every frame, so a
   device that is plugged or unplugged is picked up (or dropped) on the next one. */
static void resolve_analog_port(int port)
{
	AnalogPortState& st = analog_state[port];
	const struct InputPort* in = input_analog[port];
	if (!in || (in->type & IPF_CHEAT))
		return;

	const int type = in->type & ~IPF_MASK;
	const int decjoy = input_port_joy(in);
	const int incjoy = input_port_joy(in + 1);

	/* the device the codes' joystick number resolves to, and Player 1's */
	AnalogDev codeDev;
	JoyCodeInfo dci;
	if (joy_code_decode(decjoy, &dci))
		codeDev = analog_dev_from_index(osd_joy_resolve(dci.joy));
	const AnalogDev p1Dev = analog_dev_from_index(osd_joy_resolve(0));

	AnalogPortInfo pi;
	pi.is_paddle = (type == IPT_PADDLE);
	pi.is_speed_type = (type == IPT_DIAL || type == IPT_TRACKBALL_X || type == IPT_TRACKBALL_Y);
	pi.is_adstick = (type == IPT_AD_STICK_X || type == IPT_AD_STICK_Y);
	pi.min = IP_GET_MIN(in);
	pi.max = IP_GET_MAX(in);
	if (pi.min > pi.max)
		pi.min -= (in->mask > 0xff) ? 0x10000 : 0x100;
	pi.def = in->default_value;
	pi.player_joy_inputs_on_codes = player_joystick_input_uses_codes(in->type & IPF_PLAYERMASK, decjoy, incjoy);

	const AnalogSource autoSrc = analog_auto_source(decjoy, incjoy, codeDev, p1Dev);
	const AnalogDev autoDev = analog_dev_from_index(autoSrc.joy_index);

	const int boundIndex = (st.cfg.kind != 0) ? joystick_find_by_id(st.cfg.dev_id) : -1;
	const AnalogDev boundDev = analog_dev_from_index(boundIndex);

	st.res = analog_resolve(st.cfg, boundIndex, boundDev, autoSrc, autoDev, pi);
}

void update_analog_port(int port)
{
	struct InputPort* in;
	int current, delta, type, sensitivity, min, max, default_value;
	int axis, is_stick, check_bounds;
	int inckey, deckey, keydelta, incjoy, decjoy;
	int player;

	/* get input definition */
	in = input_analog[port];

	/* if this is a cheat-only port, bail */
	if (in->type & IPF_CHEAT) return;
	type = (in->type & ~IPF_MASK);

	deckey = input_port_key(in);
	inckey = input_port_key(in + 1);
	decjoy = input_port_joy(in);
	incjoy = input_port_joy(in + 1);

	keydelta = IP_GET_DELTA(in);

	switch (type)
	{
	case IPT_PADDLE:
		axis = X_AXIS; is_stick = 0; check_bounds = 1; break;
	case IPT_DIAL:
		axis = X_AXIS; is_stick = 0; check_bounds = 0; break;
	case IPT_TRACKBALL_X:
		axis = X_AXIS; is_stick = 0; check_bounds = 0; break;
	case IPT_TRACKBALL_Y:
		axis = Y_AXIS; is_stick = 0; check_bounds = 0; break;
	case IPT_AD_STICK_X:
		axis = X_AXIS; is_stick = 1; check_bounds = 1; break;
	case IPT_AD_STICK_Y:
		axis = Y_AXIS; is_stick = 1; check_bounds = 1; break;
	default:
		/* Use some defaults to prevent crash */
		axis = X_AXIS; is_stick = 0; check_bounds = 0;
	}

	sensitivity = IP_GET_SENSITIVITY(in);
	min = IP_GET_MIN(in);
	max = IP_GET_MAX(in);
	default_value = in->default_value * 100 / sensitivity;

	/* extremes can be either signed or unsigned */
	if (min > max)
	{
		if (in->mask > 0xff) min = min - 0x10000;
		else min = min - 0x100;
	}

	input_analog_previous_value[port] = input_analog_current_value[port];

	/* if IPF_CENTER go back to the default position, but without */
	/* throwing away sub-precision movements which might have been done. */
	/* sticks are handled later... */
	if ((in->type & IPF_CENTER) && (!is_stick))
		input_analog_current_value[port] -=
		(input_analog_current_value[port] * sensitivity / 100 - in->default_value) * 100 / sensitivity;

	current = input_analog_current_value[port];

	delta = 0;

	switch (in->type & IPF_PLAYERMASK)
	{
	case IPF_PLAYER2:          player = 1; break;
	case IPF_PLAYER3:          player = 2; break;
	case IPF_PLAYER4:          player = 3; break;
	case IPF_PLAYER1: default: player = 0; break;
	}

	if (axis == X_AXIS)
		delta = mouse_delta_x[player];
	else
		delta = mouse_delta_y[player];
	delta *= analog_mouse_scale(in->mask, is_stick != 0);   /* wide absolute sticks: mouse scaled to port width */

	/* SPINNER 1:1 (a dial only): this mouse's counts become the stored delta that makes one turn of the
	   user's spinner equal one turn of the original control. Everything else runs as before. */
	if (type == IPT_DIAL)
	{
		AnalogPortState& dst = analog_state[port];
		bool applied = false;
		if (dst.cfg.dial_1to1 == 1)
		{
			const int original = dial_original_counts_per_turn(Machine->gamedrv->name);
			const float device_cpt = input_settings_mouse_counts_per_turn(player);
			const struct InputPort* drv_in = Machine->gamedrv->input_ports + (in - Machine->input_ports);
			const int sens_default = IP_GET_SENSITIVITY(drv_in);
			if (original > 0 && device_cpt > 0.f && sens_default > 0)
			{
				delta = dial_1to1_step(mouse_delta_x[player], original, device_cpt, sens_default, dst.dial_rem);
				applied = true;
			}
		}
		if (!applied)
			dst.dial_rem = 0.f;
	}

	/* The stick that drives this control (resolved this frame): its value, and what it does to the control. */
	AnalogPortState& ast = analog_state[port];
	const bool has_src = ast.res.src.kind != AnalogSrcKind::None;
	float stick_v = 0.f;
	if (has_src)
	{
		int present = 0;
		const float raw = osd_analog_source_read(ast.res.src, &present);
		stick_v = present ? analog_source_value(raw, ast.res.src) : 0.f;
	}
	/* A different source than last frame (rebind, hot-plug, unplug): nothing has "just moved", and the
	   Speed remainder of the old source must not leak into the new one. */
	if (!analog_source_equal(ast.last_src, ast.res.src))
	{
		ast.prev_v = stick_v;
		ast.acc = SpeedAcc();
		ast.last_src = ast.res.src;
	}
	const float stick_prev_v = ast.prev_v;
	ast.prev_v = stick_v;

	AnalogStep step;
	if (type == IPT_PADDLE || type == IPT_DIAL || type == IPT_TRACKBALL_X || type == IPT_TRACKBALL_Y)
	{
		const bool unipolar = has_src && analog_source_unipolar(ast.res.src);
		const AnalogDev sdev = analog_dev_from_index(ast.res.src.joy_index);
		const float floor_v = (ast.res.src.kind == AnalogSrcKind::Trigger || (sdev.present && sdev.deadzone <= 0.f)) ? 0.05f : 0.f;

		AnalogStepIn si = { ast.res.mode, has_src, ast.res.is_auto_src || ast.res.same_as_auto, stick_v, stick_prev_v,
		                    keydelta, floor_v, (in->type & IPF_REVERSE) != 0, sensitivity, min, max, unipolar };
		step = analog_port_step(si, ast.acc);

		if (step.absolute)
		{
			current = step.stored;
			if (check_bounds)
			{
				if (current * sensitivity / 100 < min)
					current = min * 100 / sensitivity;
				if (current * sensitivity / 100 > max)
					current = max * 100 / sensitivity;
			}
			input_analog_current_value[port] = current;
			return;
		}
	}

	if (osd_key_pressed_for(player, deckey)) delta -= keydelta;
	if (osd_key_pressed_for(player, inckey)) delta += keydelta;
	if (!step.suppress_codes)
	{
		if (osd_joy_pressed(decjoy)) delta -= keydelta;
		if (osd_joy_pressed(incjoy)) delta += keydelta;
	}
	delta += step.stick_delta;   /* before the IPF_REVERSE negation below */

	if (in->type & IPF_REVERSE) delta = -delta;

	if (is_stick)
	{
		int new1, prev;

		/* center stick */
		if ((delta == 0) && (in->type & IPF_CENTER))
		{
			if (ast.cfg.centre_speed != 0)
			{
				/* CENTRE SPEED: that many stored counts per frame, never past the default */
				delta = analog_centre_step(current, default_value, ast.cfg.centre_speed);
			}
			else
			{
				if (current > default_value)
					delta = -100 / sensitivity;
				if (current < default_value)
					delta = 100 / sensitivity;
			}
		}

		/* An analog joystick which is not at zero position (or has just */
		/* moved there) takes precedence over all other computations */
		/* analog_x/y holds values from -127 to 127 (ToInt8) */

		if (axis == X_AXIS)
		{
			new1 = analog_current_x[player];
			prev = analog_previous_x[player];
		}
		else
		{
			new1 = analog_current_y[player];
			prev = analog_previous_y[player];
		}

		/* An explicit stick-axis binding replaces the player's analog stick input. */
		if (has_src && !ast.res.is_auto_src)
		{
			new1 = stickshape::ToInt8(stick_v);
			prev = stickshape::ToInt8(stick_prev_v);
		}

		if ((new1 != 0) || (new1 - prev != 0))
		{
			delta = 0;

			if (in->type & IPF_REVERSE)
			{
				new1 = -new1;
				prev = -prev;
			}

			/* apply sensitivity using a logarithmic scale (8-bit stick, any port width) */
			current = analog_stick_to_stored(new1, sensitivity, min, max, in->default_value);
		}
	}

	current += delta;

	if (check_bounds)
	{
		if (current * sensitivity / 100 < min)
			current = min * 100 / sensitivity;
		if (current * sensitivity / 100 > max)
			current = max * 100 / sensitivity;
	}

	input_analog_current_value[port] = current;
}

void scale_analog_port(int port)
{
	struct InputPort* in;
	int delta, current, sensitivity;

	in = input_analog[port];
	sensitivity = IP_GET_SENSITIVITY(in);

	delta = cpu_scale_by_cycles(input_analog_current_value[port] - input_analog_previous_value[port], Machine->gamedrv->cpu[0].cpu_freq); // Machine->cpu[0].cpu_clock);

	current = input_analog_previous_value[port] + delta;

	input_port_value[port] &= ~in->mask;
	input_port_value[port] |= (current * sensitivity / 100) & in->mask;
}

//////////////////////////////////////////////////////
//Added for AAE Counter and Spulse ///////////////////
//////////////////////////////////////////////////////
int KeyFlip(int keynum, int state)
{
	static int keys[256] = {};
	static int init = 0;

	if (init == 0) //INIT
	{
		for (int i = 0; i < 256; i++)
		{
			keys[i] = 0;
		}
		init = 1;
	}
	if (!keys[keynum] && state) //Return True if not in queue
	{
		keys[keynum] = 1;
		return 1;
	}
	else if (keys[keynum] && !state) //Return False if in queue
		keys[keynum] = 0;
	return 0;
}

int Check_Input(int in, int state)
{
	int out = 0;
	int val = in;// = p+in;
	//Is the key already pressed? Check to see if it's time for  keyup
	//LOG_INFO("Check Input Called %d port, %d state",in,state);

	if (state)
	{
		theinput[val].now = 1; //Enable the key

		if (!theinput[val].s2) //Is the latch set? if not, start the countdown.
		{
			//Set latch and start process
			theinput[val].s2 = 5; //Ramp up Time       //5
			theinput[val].s3 = 5; //Final Speed Time   //5
			theinput[val].timer = (3 * theinput[val].s2);
			out = 1; //Key is considered pressed at this point.
		}

		//Check for repeat input (PHASE 2)
		if (theinput[val].s2) //Is this a repeater?
		{
			theinput[val].timer--;
			if (theinput[val].timer < 1)
			{
				//Reset for next round;
				theinput[val].s2--;
				//Cascading counters
				if (theinput[val].s2 < 1) {
					theinput[val].s3 -= 1;
					if (theinput[val].s3 < 1)
					{
						theinput[val].s3 = 1;
					}
					theinput[val].s2 = theinput[val].s3; //Shorten time each pass
				}
				//Reset timer
				theinput[val].timer = (3 * theinput[val].s3);

				out = 1;  //Key is returned press this time.
			}
		}
	}
	else {
		theinput[val].now = 0;
		theinput[val].s2 = 0;
	} //Key is not pressed, make sure variables are clear.

	return out;
}

// Spinner (Player 1's mouse X) as up/down steps for the settings menu and the
// game list. Reads this frame's counts that update_input_ports already
// collected, so it takes nothing away from a game. accum carries the counts
// left over between frames for the caller; turning back drops them so a
// reversal answers at once. Positive = spun right.
int input_ui_dial_steps(int* accum)
{
	const int kCountsPerRow = 24;   // a small turn per row, so rows are not skipped
	const int dx = mouse_delta_x[0];
	if ((dx > 0 && *accum < 0) || (dx < 0 && *accum > 0))
		*accum = 0;
	*accum += dx;
	int steps = *accum / kCountsPerRow;
	*accum -= steps * kCountsPerRow;
	if (steps > 4)  steps = 4;      // a hard spin still moves only a few rows a frame
	if (steps < -4) steps = -4;
	return steps;
}
//////////////////////////////////////////////////////
//END of Additions.                ///////////////////
//////////////////////////////////////////////////////

void update_input_ports(void)
{
	//////////////////////////////////////////////////////
	//Added for AAE Counter and Spulse ///////////////////
	//////////////////////////////////////////////////////
	int set = 0;
	//////////////////////////////////////////////////////
	//END of Additions.                ///////////////////
	//////////////////////////////////////////////////////
	int port, ib;
	struct InputPort* in;
#define MAX_INPUT_BITS 1024
	static int impulsecount[MAX_INPUT_BITS];
	static int waspressed[MAX_INPUT_BITS];
#define MMAX_JOYSTICKS 3
#define MAX_PLAYERS 4
#ifdef MRU_JOYSTICK
	static int update_serial_number = 1;
	static int joyserial[MMAX_JOYSTICKS * MAX_PLAYERS][4];
#else
	int joystick[MMAX_JOYSTICKS * MAX_PLAYERS][4];
#endif

	/* clear all the values before proceeding */
	for (port = 0; port < MAX_INPUT_PORTS; port++)
	{
		input_port_value[port] = 0;
		input_vblank[port] = 0;
		input_analog[port] = 0;
	}

#ifndef MRU_JOYSTICK
	for (i = 0; i < 4 * MMAX_JOYSTICKS * MAX_PLAYERS; i++)
		joystick[i / 4][i % 4] = 0;
#endif

	in = Machine->input_ports;

	if (in->type == IPT_END) return; 	/* nothing to do */

	/* make sure the InputPort definition is correct */
	if (in->type != IPT_PORT)
	{
		LOG_INFO("Error in InputPort definition: expecting PORT_START\n");
		return;
	}
	else in++;

#ifdef MRU_JOYSTICK
	/* scan all the joystick ports */
	port = 0;
	while (in->type != IPT_END && port < MAX_INPUT_PORTS)
	{
		while (in->type != IPT_END && in->type != IPT_PORT)
		{
			if ((in->type & ~IPF_MASK) >= IPT_JOYSTICK_UP &&
				(in->type & ~IPF_MASK) <= IPT_JOYSTICKLEFT_RIGHT)
			{
				int key, joy;

				key = input_port_key(in);
				joy = input_port_joy(in);

				if ((key != 0 && key != IP_KEY_NONE) ||
					(joy != 0 && joy != IP_JOY_NONE))
				{
					int joynum, joydir, player;

					player = 0;
					if ((in->type & IPF_PLAYERMASK) == IPF_PLAYER2)
						player = 1;
					else if ((in->type & IPF_PLAYERMASK) == IPF_PLAYER3)
						player = 2;
					else if ((in->type & IPF_PLAYERMASK) == IPF_PLAYER4)
						player = 3;

					joynum = player * MMAX_JOYSTICKS +
						((in->type & ~IPF_MASK) - IPT_JOYSTICK_UP) / 4;
					joydir = ((in->type & ~IPF_MASK) - IPT_JOYSTICK_UP) % 4;

					if ((key != 0 && key != IP_KEY_NONE && osd_key_pressed_for(player, key)) ||
						(joy != 0 && joy != IP_JOY_NONE && port_joy_pressed(in, joy)))
					{
						if (joyserial[joynum][joydir] == 0)
							joyserial[joynum][joydir] = update_serial_number;
					}
					else
						joyserial[joynum][joydir] = 0;
				}
			}
			in++;
		}

		port++;
		if (in->type == IPT_PORT) in++;
	}
	update_serial_number += 1;

	in = Machine->input_ports;

	/* already made sure the InputPort definition is correct */
	in++;
#endif

	/* scan all the input ports */
	port = 0;
	ib = 0;
	while (in->type != IPT_END && port < MAX_INPUT_PORTS)
	{
		struct InputPort* start;

		/* first of all, scan the whole input port definition and build the */
		/* default value. I must do it before checking for input because otherwise */
		/* multiple keys associated with the same input bit wouldn't work (the bit */
		/* would be reset to its default value by the second entry, regardless if */
		/* the key associated with the first entry was pressed) */
		start = in;
		while (in->type != IPT_END && in->type != IPT_PORT)
		{
			if ((in->type & ~IPF_MASK) != IPT_DIPSWITCH_SETTING &&	/* skip dipswitch definitions */
				(in->type & ~IPF_MASK) != IPT_EXTENSION)			/* skip analog extension fields */
			{
				input_port_value[port] =
					(input_port_value[port] & ~in->mask) | (in->default_value & in->mask);
			}

			in++;
		}

		/* now get back to the beginning of the input port and check the input bits. */
		for (in = start;
			in->type != IPT_END && in->type != IPT_PORT;
			in++, ib++)
		{
			if ((in->type & ~IPF_MASK) != IPT_DIPSWITCH_SETTING &&	/* skip dipswitch definitions */
				(in->type & ~IPF_MASK) != IPT_EXTENSION)		/* skip analog extension fields */
			{
				if ((in->type & ~IPF_MASK) == IPT_VBLANK)
				{
					input_vblank[port] ^= in->mask;

					// Once per run, not once per frame: Warlords put 30 of
					// these a second in the log, 4,690 lines in one session.
					if (Machine->drv->vblank_duration == 0)
					{
						static bool s_warned = false;
						if (!s_warned)
						{
							s_warned = true;
							LOG_DEBUG("Warning: you are using IPT_VBLANK with vblank_duration = 0. You need to increase vblank_duration for IPT_VBLANK to work.\n");
						}
					}
				}

				/* If it's an analog control, handle it appropriately */
				else if (((in->type & ~IPF_MASK) > IPT_ANALOG_START)
					&& ((in->type & ~IPF_MASK) < IPT_ANALOG_END)) /* LBO 120897 */
				{
					input_analog[port] = in;
					/* reset the analog port on first access */
					if (input_analog_init[port])
					{
						input_analog_init[port] = 0;
						input_analog_current_value[port] = input_analog_previous_value[port]
							= in->default_value * 100 / IP_GET_SENSITIVITY(in);
					}
				}
				else
				{
					int key, joy, kplayer;

					key = input_port_key(in);
					joy = input_port_joy(in);

					// multi-keyboard: route this bit's key check to the
					// keyboard assigned to the bit's player (bits without a
					// player tag carry IPF_PLAYER1 and follow player 1)
					switch (in->type & IPF_PLAYERMASK)
					{
					case IPF_PLAYER2:          kplayer = 1; break;
					case IPF_PLAYER3:          kplayer = 2; break;
					case IPF_PLAYER4:          kplayer = 3; break;
					case IPF_PLAYER1: default: kplayer = 0; break;
					}

					int basetype = (in->type & ~IPF_MASK);

					//////////////////////////////////////////////////////
					// IPT_SPULSE handling (standalone type for GUI)
					// Accelerating auto-repeat: immediate on first press,
					// then repeats with increasing speed while held.
					//////////////////////////////////////////////////////
					if (basetype == IPT_SPULSE)
					{
						int pressed = 0;
						if ((key != 0 && key != IP_KEY_NONE && osd_key_pressed_for(kplayer, key)) ||
							(joy != 0 && joy != IP_JOY_NONE && osd_joy_pressed(joy)))
						{
							pressed = 1;
						}

						set = Check_Input(ib, pressed);

						if (set)
							input_port_value[port] ^= in->mask;

						waspressed[ib] = pressed;
					}
					//////////////////////////////////////////////////////
					// Standard MAME input handling for all other types
					//////////////////////////////////////////////////////
					else if ((key != 0 && key != IP_KEY_NONE && osd_key_pressed_for(kplayer, key)) ||
						cab_port_joy_pressed(in, joy))
					{
						/* skip if coin input and it's locked out
						if ((in->type & ~IPF_MASK) >= IPT_COIN1 &&
							(in->type & ~IPF_MASK) <= IPT_COIN4 &&
							coinlockedout[(in->type & ~IPF_MASK) - IPT_COIN1])
						{
							continue;
						}*/

						/* if IPF_RESET set, reset the first CPU */
						if ((in->type & IPF_RESETCPU) && waspressed[ib] == 0) 
								cpu_reset(0);

						if (in->type & IPF_IMPULSE)
						{
							//if (errorlog && IP_GET_IMPULSE(in) == 0)
							//	fprintf(errorlog,"error in input port definition: IPF_IMPULSE with length = 0\n");
							if (waspressed[ib] == 0)
								impulsecount[ib] = IP_GET_IMPULSE(in);
							/* the input bit will be toggled later */
						}
						else if (in->type & IPF_TOGGLE)
						{
							if (waspressed[ib] == 0)
							{
								in->default_value ^= in->mask;
								input_port_value[port] ^= in->mask;
							}
						}
						else if (basetype >= IPT_JOYSTICK_UP &&
							basetype <= IPT_JOYSTICKLEFT_RIGHT)
						{
#ifndef MAME_NET
							int joynum, joydir, mask, player;

							player = 0;
							if ((in->type & IPF_PLAYERMASK) == IPF_PLAYER2) player = 1;
							else if ((in->type & IPF_PLAYERMASK) == IPF_PLAYER3) player = 2;
							else if ((in->type & IPF_PLAYERMASK) == IPF_PLAYER4) player = 3;
#else
							int joynum, joydir, mask;
#endif /* !MAME_NET */
							joynum = player * MMAX_JOYSTICKS +
								(basetype - IPT_JOYSTICK_UP) / 4;
							joydir = (basetype - IPT_JOYSTICK_UP) % 4;

							mask = in->mask;

#ifndef MRU_JOYSTICK
							/* avoid movement in two opposite directions */
							if (joystick[joynum][joydir ^ 1] != 0)
								mask = 0;
							else if (in->type & IPF_4WAY)
							{
								int dir;

								/* avoid diagonal movements */
								for (dir = 0; dir < 4; dir++)
								{
									if (joystick[joynum][dir] != 0)
										mask = 0;
								}
							}

							joystick[joynum][joydir] = 1;
#else
							/* avoid movement in two opposite directions */
							if (joyserial[joynum][joydir ^ 1] != 0)
								mask = 0;
							else if (in->type & IPF_4WAY)
							{
								int mru_dir = joydir;
								int mru_serial = 0;
								int dir;

								/* avoid diagonal movements, use mru button */
								for (dir = 0; dir < 4; dir++)
								{
									if (joyserial[joynum][dir] > mru_serial)
									{
										mru_serial = joyserial[joynum][dir];
										mru_dir = dir;
									}
								}

								if (mru_dir != joydir)
									mask = 0;
							}
#endif

							input_port_value[port] ^= mask;
						}
						else
							input_port_value[port] ^= in->mask;

						waspressed[ib] = 1;
					}
					else
						waspressed[ib] = 0;

					//////////////////////////////////////////////////////
					// IPF_COUNTER flag: accelerating repeat on any type
					//////////////////////////////////////////////////////
					if (in->type & IPF_COUNTER)
					{
						set = Check_Input(ib, waspressed[ib]);
						if (waspressed[ib] != set)
						{
							input_port_value[port] ^= in->mask;
							waspressed[ib] = set;
						}
					}

					//////////////////////////////////////////////////////
					// IPF_SPULSE flag: single-pulse on any type
					//////////////////////////////////////////////////////
					if (in->type & IPF_SPULSE)
					{
						set = KeyFlip(ib, waspressed[ib]);
						if (waspressed[ib] != set)
						{
							input_port_value[port] ^= in->mask;
							waspressed[ib] = set;
						}
					}

					if ((in->type & IPF_IMPULSE) && impulsecount[ib] > 0)
					{
						impulsecount[ib]--;
						waspressed[ib] = 1;
						input_port_value[port] ^= in->mask;
					}
				}
			}
		}

		port++;
		if (in->type == IPT_PORT) in++;
	}
}

/* used the the CPU interface to notify that VBlank has ended, so we can update */
/* IPT_VBLANK input ports. */
void inputport_vblank_end(void)
{
	int port;
	int i;

	cpu_clear_vblank();

	for (port = 0; port < MAX_INPUT_PORTS; port++)
	{
		if (input_vblank[port])
		{
			input_port_value[port] ^= input_vblank[port];
			input_vblank[port] = 0;
		}
	}

	/* poll all the analog joysticks */
	osd_poll_joysticks();

	/* update the analog devices */
	for (i = 0; i < OSD_MAX_JOY_ANALOG; i++)
	{
		/* update the analog joystick position */
		analog_previous_x[i] = analog_current_x[i];
		analog_previous_y[i] = analog_current_y[i];
		osd_analogjoy_read(i, &(analog_current_x[i]), &(analog_current_y[i]));

		/* update mouse/trackball position */
		osd_trak_read(i, &mouse_delta_x[i], &mouse_delta_y[i]);
	}

	for (i = 0; i < MAX_INPUT_PORTS; i++)
	{
		struct InputPort* in;

		in = input_analog[i];
		if (in)
		{
			resolve_analog_port(i);   /* once per frame: hotplug-safe */
			update_analog_port(i);
		}
	}
}

int readinputport(int port)
{
	struct InputPort* in;

	/* Update analog ports on demand */
	in = input_analog[port];
	if (in)
	{
		scale_analog_port(port);
	}

	return input_port_value[port];
}

int port_tag_to_index(const char* tag)
{
	int port;

	/* find the matching tag */
	for (port = 0; port < MAX_INPUT_PORTS; port++)
	{
		//LOG_INFO("INPUT PORT NAME %s",input_port_tag[port]);
		if (input_port_tag[port] != NULL && !strcmp(input_port_tag[port], tag))
			return port;
	}
	return -1;
}

UINT32 readinputportbytag(const char* tag)
{
	int port = port_tag_to_index(tag);

	if (port != -1)
	{
		//LOG_INFO("Returning INPUT PORT NAME %s", input_port_tag[port]);
		return readinputport(port);
	}
	/* otherwise fail horribly */
	//osd_die("Unable to locate input port '%s'", tag);
	LOG_INFO("Unable to locate input port '%s' ------->>>>>>>CRAP", tag);
	return -1;
}

int input_port_0_r(int offset) { return readinputport(0); }
int input_port_1_r(int offset) { return readinputport(1); }
int input_port_2_r(int offset) { return readinputport(2); }
int input_port_3_r(int offset) { return readinputport(3); }
int input_port_4_r(int offset) { return readinputport(4); }
int input_port_5_r(int offset) { return readinputport(5); }
int input_port_6_r(int offset) { return readinputport(6); }
int input_port_7_r(int offset) { return readinputport(7); }
int input_port_8_r(int offset) { return readinputport(8); }
int input_port_9_r(int offset) { return readinputport(9); }
int input_port_10_r(int offset) { return readinputport(10); }
int input_port_11_r(int offset) { return readinputport(11); }
int input_port_12_r(int offset) { return readinputport(12); }
int input_port_13_r(int offset) { return readinputport(13); }
int input_port_14_r(int offset) { return readinputport(14); }
int input_port_15_r(int offset) { return readinputport(15); }

//Added for ease of compatibility to aae
UINT8 ip_port_0_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(0); }
UINT8 ip_port_1_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(1); }
UINT8 ip_port_2_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(2); }
UINT8 ip_port_3_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(3); }
UINT8 ip_port_4_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(4); }
UINT8 ip_port_5_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(5); }
UINT8 ip_port_6_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(6); }
UINT8 ip_port_7_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(7); }
UINT8 ip_port_8_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(8); }
UINT8 ip_port_9_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(9); }
UINT8 ip_port_10_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(10); }
UINT8 ip_port_11_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(11); }
UINT8 ip_port_12_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(12); }
UINT8 ip_port_13_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(13); }
UINT8 ip_port_14_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(14); }
UINT8 ip_port_15_r(UINT32 address, struct MemoryReadByte* psMemRead) { return readinputport(15); }

UINT16 ip_port_0_word_r(UINT32 address, struct MemoryReadWord* psMemRead)
{
	return readinputport(0);
}

UINT16 ip_port_1_word_r(UINT32 address, struct MemoryReadWord* psMemRead)
{
	return readinputport(1);
}
UINT16 ip_port_2_word_r(UINT32 address, struct MemoryReadWord* psMemRead)
{
	return readinputport(2);
}
UINT16 ip_port_3_word_r(UINT32 address, struct MemoryReadWord* psMemRead)
{
	return readinputport(3);
}
UINT16 ip_port_4_word_r(UINT32 address, struct MemoryReadWord* psMemRead)
{
	return readinputport(4);
}
UINT16 ip_port_5_word_r(UINT32 address, struct MemoryReadWord* psMemRead)
{
	return readinputport(5);
}