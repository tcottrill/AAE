//============================================================================
// AAE is a poorly written M.A.M.E (TM) derivitave based on early MAME
// code, 0.29 through .90 mixed with code of my own. This emulator was
// created solely for my amusement and learning and is provided only
// as an archival experience.
//
// All MAME code used and abused in this emulator remains the copyright
// of the dedicated people who spend countless hours creating it. All
// MAME code should be annotated as belonging to the MAME TEAM.
//
// SOME CODE BELOW IS FROM MAME and COPYRIGHT the MAME TEAM.
//============================================================================

#include <cstring>

#include "os_input.h"
#include "osdepend.h"
#include "inptport.h"     // input_type_key(), IPT_UI_* enum values
#include "joystick.h"
#include "joy_shape_pass.h"   // joystick_get_device_shape (4-way gate eligibility)
#include "sys_input.h"
#include "os_basic.h"
#include "sys_log.h"
#include "config.h"       // config.mouse_player[] for osd_trak_read
#include "joy_codes.h"    // binding-code arithmetic, hat-aware direction reader
#include "analog_map.h"   // AnalogSource (osd_analog_source_read)
#include "cab_shift.h"    // Start 1 as shift (cabinet controls)
#include "input_settings.h"   // input_settings_frame_check

//----------------------------------------------------------------------------
// Build-time boundary test (the Phase 1 idiom, extended here in Phase 3b).
//
// os_input.cpp is aae_core code: it must build on Linux and, eventually, on a
// freestanding Teensy. Nothing it includes may drag in windows.h.
//
// This is exactly the leak that went unnoticed until Phase 3b. joystick.h
// included <windows.h> unconditionally, and Phase 2's boundary test could not
// catch it - that test works by excluding include DIRECTORIES from aae_core's
// search path, and system/input is legitimately on that path because the core
// needs sys_input.h. Only a guard inside the translation unit closes the gap.
//
// _WINDOWS_ is windows.h's own include guard, so this fires on any path that
// reaches it, however indirect. Verified to actually trigger, rather than
// assumed - three guards shipped in Phase 1 could never fire because their
// macro name was guessed.
//----------------------------------------------------------------------------
#ifdef _WINDOWS_
#error "os_input.cpp is core code and must not see windows.h - check your includes"
#endif

// Phase 4 boundary check (spec sec. 3.5): the emulation core must never see
// Vulkan headers. Mirrors the _WINDOWS_ leak guard idiom from Phase 1.
#ifdef VULKAN_H_
#error "os_input.cpp is core code and must not see vulkan.h - check your includes"
#endif

int joy_type = -1;
int use_mouse = 1;
int joystick = 1;

void os_init_input(void)
{
	//int err;

	osd_set_leds(0);    /* turn off all leds */

	if (joystick != JOY_TYPE_NONE)
	{
		if (install_joystick() != 0)
		{
			LOG_INFO("Joystick not found.\n");
			joystick = JOY_TYPE_NONE;
		}
		//}
		else if (joystick != joy_type)
		{
			if (install_joystick() != 0)
			{
				LOG_INFO("Joystick not found.\n");
				joystick = JOY_TYPE_NONE;
			}
		}

		if (joystick == JOY_TYPE_NONE)
			LOG_INFO("Joystick not found\n");
		else
			LOG_INFO("Installed Joystick");//%s %s\n",	joystick_driver->name, joystick_driver->desc);
	}

	if (use_mouse)
		use_mouse = 1;
	else
		use_mouse = 1;
}

void os_shutdown_input(void)
{
}

// ---------------------------------------------------------------------------
// pseudo_to_key_code
// Translate a logical UI keycode (OSD_KEY_CANCEL, OSD_KEY_RESET_MACHINE,
// OSD_KEY_UI_LEFT, etc.) into the physical key currently bound to it.
//
// AAE (2026-05-29): the original MAME-derived hardcoded switch is replaced
// with a lookup into inputport_defaults[] via input_type_key(). The current
// binding for each pseudo-keycode is whatever the user (or the compiled-in
// default) has assigned to the corresponding IPT_UI_* row. See AAE-vs-MAME
// divergence note at the top of inptport.cpp.
//
// Removed in the same pass: the modifier-dispatch logic for SHOW_FPS /
// SHOW_PROFILE / SHOW_TOTAL_COLORS (the latter two had no consumers), and
// the seven dead pseudo-key cases (SHOW_GFX, CHEAT_TOGGLE, FRAMESKIP_INC,
// FRAMESKIP_DEC, SHOW_PROFILE, SHOW_TOTAL_COLORS, ON_SCREEN_DISPLAY).
//
// OSD_KEY_FAST_EXIT is kept as a source-compatibility alias for OSD_KEY_CANCEL
// — both resolve through IPT_UI_CANCEL.
// ---------------------------------------------------------------------------
static int pseudo_to_key_code(int keycode)
{
	switch (keycode)
	{
	case OSD_KEY_CANCEL:        return input_type_key(IPT_UI_CANCEL);
	case OSD_KEY_FAST_EXIT:     return input_type_key(IPT_UI_CANCEL);   // alias
	case OSD_KEY_RESET_MACHINE: return input_type_key(IPT_UI_RESET_MACHINE);
	case OSD_KEY_THROTTLE:      return input_type_key(IPT_UI_THROTTLE);
	case OSD_KEY_SHOW_FPS:      return input_type_key(IPT_UI_SHOW_FPS);
	case OSD_KEY_SNAPSHOT:      return input_type_key(IPT_UI_SNAPSHOT);
	case OSD_KEY_CONFIGURE:     return input_type_key(IPT_UI_CONFIGURE);
	case OSD_KEY_UI_LEFT:       return input_type_key(IPT_UI_LEFT);
	case OSD_KEY_UI_RIGHT:      return input_type_key(IPT_UI_RIGHT);
	case OSD_KEY_UI_UP:         return input_type_key(IPT_UI_UP);
	case OSD_KEY_UI_DOWN:       return input_type_key(IPT_UI_DOWN);
	case OSD_KEY_UI_SELECT:     return input_type_key(IPT_UI_SELECT);
	}
	return keycode;     // not a pseudo-key, pass through
}

// osd_key_invalid() was removed in the UI-key remap refactor (2026-05-29).
// It used to reserve a set of "system" keys (ESC/F3/F4/F5/F9/F10/F11/TAB/TILDE)
// so they couldn't be assigned to game inputs. The reservation no longer makes
// sense now that those keys are themselves rebindable through KEY CONFIG
// (GLOBAL). If you bind ESC to a game input AND leave ESC bound to "Cancel",
// both actions fire — that's the user's problem to resolve via the menu.

/*
 * Check if a key is pressed. The keycode is the standard PC keyboard
 * code, as defined in osdepend.h. Return 0 if the key is not pressed,
 * nonzero otherwise. Handle pseudo keycodes.
 */
int osd_key_pressed(int keycode)
{
	if (keycode == OSD_KEY_ANY)
		return osd_read_key_immediate();

	keycode = pseudo_to_key_code(keycode);

	if (keycode > OSD_MAX_KEY) return 0;

	if (keycode == OSD_KEY_RCONTROL) keycode = AAEKEY_RCONTROL;
	if (keycode == OSD_KEY_ALTGR) keycode = AAEKEY_ALTGR;
	if (keycode == OSD_KEY_PAUSE)
	{
		static int pressed, counter;
		int res;

		keycode = AAEKEY_PAUSE;
		res = key[keycode] ^ pressed;
		if (res)
		{
			if (counter > 0)
			{
				if (--counter == 0)
					pressed = key[keycode];
			}
			else counter = 4;
		}

		return res;
	}
	//if (key[keycode])LOG_INFO("read key immediate returning %d name: %s",keycode,osd_key_name(keycode));
	return key[keycode];
}

/*
 * Player-aware key check for GAME inputs (multi-keyboard). Routes the check
 * to the keyboard assigned to `player` in the ANALOG CONFIG menu:
 *   -2 = none, -1 = system (merged, the default -- identical to
 *   osd_key_pressed), 0.. = a specific device, resolved by PATH first so
 *   the assignment survives reboots. An assigned-but-unplugged keyboard
 *   yields no input rather than falling back to someone else's.
 * UI/menu keys and anything that isn't a per-player game bit should keep
 * calling plain osd_key_pressed().
 */
int osd_key_pressed_for(int player, int keycode)
{
	int dev = -1;   // merged by default

	if (player >= 0 && player < 4)
	{
		if (config.kbd_player_path[player][0])
		{
			dev = RawInput_FindKeyboardByPath(config.kbd_player_path[player]);
			// Assigned keyboard not attached: fall back to the merged
			// SYSTEM state (all keyboards) rather than locking the player
			// out of their digital controls entirely. Unlike a mouse, a
			// merged keyboard fallback can't feed a WRONG device's motion
			// to the player -- worst case is the classic shared-keyboard
			// behavior. The assignment self-heals when the device returns.
			if (dev < 0) dev = -1;
		}
		else
			dev = config.kbd_player[player];

		if (dev == -2) return 0;                // explicitly no keyboard
	}

	if (dev < 0)
		return osd_key_pressed(keycode);        // merged legacy path

	// specific device: same translation as osd_key_pressed
	if (keycode == OSD_KEY_ANY)
		return osd_read_key_immediate();
	keycode = pseudo_to_key_code(keycode);
	if (keycode > OSD_MAX_KEY) return 0;
	if (keycode == OSD_KEY_RCONTROL) keycode = AAEKEY_RCONTROL;
	if (keycode == OSD_KEY_ALTGR) keycode = AAEKEY_ALTGR;
	if (keycode == OSD_KEY_PAUSE) keycode = AAEKEY_PAUSE;

	return RawInput_IsKeyDownEx(dev, keycode);
}

static char memory[256];

/* Report a key as pressed only when the user hits it, not while it is */
/* being kept pressed. */
int osd_key_pressed_memory(int keycode)
{
	int res = 0;

	keycode = pseudo_to_key_code(keycode);

	if (osd_key_pressed(keycode))
	{
		if (keycode == OSD_KEY_ANY) return 1;

		if (memory[keycode] == 0) res = 1;
		memory[keycode] = 1;
	}
	else
		memory[keycode] = 0;

	return res;
}

/* report key as pulsing while it is pressed */
int osd_key_pressed_memory_repeat(int keycode, int speed)
{
	static int counter, keydelay;
	int res = 0;

	keycode = pseudo_to_key_code(keycode);

	if (osd_key_pressed(keycode))
	{
		if (memory[keycode] == 0)
		{
			keydelay = 3;
			counter = 0;
			res = 1;
		}
		else if (++counter > keydelay * speed * 60 / 60)//Machine->drv->frames_per_second)//Machine->drv->frames_per_second
		{
			keydelay = 1;
			counter = 0;
			res = 1;
		}
		memory[keycode] = 1;
	}
	else
		memory[keycode] = 0;

	return res;
}

/* If the user presses a key return it, otherwise return OSD_KEY_NONE. */
/* DO NOT wait for the user to press a key */
int osd_read_key_immediate(void)
{
	int res;

	/* first of all, record keys which are NOT pressed */
	for (res = OSD_MAX_KEY; res > OSD_KEY_NONE; res--)
	{
		if (!osd_key_pressed(res))
		{
			memory[res] = 0;
		}
	}

	for (res = OSD_MAX_KEY; res > OSD_KEY_NONE; res--)
	{
		if (osd_key_pressed(res))
		{
			if (memory[res] == 0)
			{
				memory[res] = 1;
			}
			else res = OSD_KEY_NONE;
			break;
		}
	}

	return res;
}

/* return the name of a key */ //--ERROR KEY NAMES NEED TO GO TO 200
// ---------------------------------------------------------------------------
// osd_key_name
//
// Keyed by Windows virtual-key code, because that is what OSD_KEY_*/AAEKEY_*
// have been since the keyboard remap (osdepend.h / sys_input.h): OSD_KEY_1 is
// 0x31, OSD_KEY_F2 is 0x71, OSD_KEY_LCONTROL is 0xa2.
//
// What this replaced was the MAME/Allegro SCANCODE-ordered list ("ESC","1",
// "2",...) read as keynames[keycode - 1]. Once the codes became VK codes that
// mapping was meaningless -- OSD_KEY_1 came out "N", OSD_KEY_5 "SLASH",
// OSD_KEY_F2 "/ PAD". Worse, it held 115 entries while the guard allowed
// anything up to OSD_MAX_KEY (199), so every modifier read off the end of the
// array: OSD_KEY_LCONTROL (0xa2) indexed keynames[161] and returned whatever
// static happened to follow it in memory (in practice a string out of
// osd_joy_name's table).
//
// A code with no entry returns "None" rather than indexing anything, and the
// table is keyed by code instead of by position so it cannot silently shift
// again if a key is added.
// ---------------------------------------------------------------------------
const char* osd_key_name(int keycode)
{
	struct KeyName { unsigned char code; const char* name; };

	static const KeyName keynames[] =
	{
		{ 0x08, "BKSPACE" }, { 0x09, "TAB"     }, { 0x0d, "ENTER"  },
		{ 0x10, "SHIFT"   }, { 0x11, "CTRL"    }, { 0x12, "MENU"   },
		{ 0x13, "PAUSE"   }, { 0x14, "CAPSLOCK"}, { 0x1b, "ESC"    },
		{ 0x20, "SPACE"   },

		{ 0x21, "PGUP"    }, { 0x22, "PGDN"    }, { 0x23, "END"    },
		{ 0x24, "HOME"    }, { 0x25, "LEFT"    }, { 0x26, "UP"     },
		{ 0x27, "RIGHT"   }, { 0x28, "DOWN"    }, { 0x2c, "PRTSCR" },
		{ 0x2d, "INS"     }, { 0x2e, "DEL"     },

		{ 0x30, "0" }, { 0x31, "1" }, { 0x32, "2" }, { 0x33, "3" }, { 0x34, "4" },
		{ 0x35, "5" }, { 0x36, "6" }, { 0x37, "7" }, { 0x38, "8" }, { 0x39, "9" },

		{ 0x41, "A" }, { 0x42, "B" }, { 0x43, "C" }, { 0x44, "D" }, { 0x45, "E" },
		{ 0x46, "F" }, { 0x47, "G" }, { 0x48, "H" }, { 0x49, "I" }, { 0x4a, "J" },
		{ 0x4b, "K" }, { 0x4c, "L" }, { 0x4d, "M" }, { 0x4e, "N" }, { 0x4f, "O" },
		{ 0x50, "P" }, { 0x51, "Q" }, { 0x52, "R" }, { 0x53, "S" }, { 0x54, "T" },
		{ 0x55, "U" }, { 0x56, "V" }, { 0x57, "W" }, { 0x58, "X" }, { 0x59, "Y" },
		{ 0x5a, "Z" },

		{ 0x5b, "LWIN" }, { 0x5c, "RWIN" },

		{ 0x60, "0 PAD" }, { 0x61, "1 PAD" }, { 0x62, "2 PAD" }, { 0x63, "3 PAD" },
		{ 0x64, "4 PAD" }, { 0x65, "5 PAD" }, { 0x66, "6 PAD" }, { 0x67, "7 PAD" },
		{ 0x68, "8 PAD" }, { 0x69, "9 PAD" },
		{ 0x6a, "* PAD" }, { 0x6b, "+ PAD" }, { 0x6c, "ENTER PAD" },
		{ 0x6d, "- PAD" }, { 0x6e, ". PAD" }, { 0x6f, "/ PAD" },

		{ 0x70, "F1"  }, { 0x71, "F2"  }, { 0x72, "F3"  }, { 0x73, "F4"  },
		{ 0x74, "F5"  }, { 0x75, "F6"  }, { 0x76, "F7"  }, { 0x77, "F8"  },
		{ 0x78, "F9"  }, { 0x79, "F10" }, { 0x7a, "F11" }, { 0x7b, "F12" },

		{ 0x90, "NUMLOCK" }, { 0x91, "SCRLOCK" },

		{ 0xa0, "LSHIFT" }, { 0xa1, "RSHIFT" }, { 0xa2, "LCTRL" },
		{ 0xa3, "RCTRL"  }, { 0xa4, "ALT"    }, { 0xa5, "ALTGR" },

		{ 0xba, "COLON"     }, { 0xbb, "EQUAL"     }, { 0xbc, "COMMA" },
		{ 0xbd, "MINUS"     }, { 0xbe, "."         }, { 0xbf, "SLASH" },
		{ 0xc0, "TILDE"     }, { 0xc1, "ABNT_C1"   },
		{ 0xdb, "OPBRACE"   }, { 0xdc, "BACKSLASH" }, { 0xdd, "CLBRACE" },
		{ 0xde, "QUOTE"     },
	};

	static const char* const nonedefined = "None";

	// UI pseudo-codes (OSD_KEY_CANCEL and friends, 200+) name whichever
	// physical key is currently bound to them, the same resolution
	// osd_key_pressed does.
	keycode = pseudo_to_key_code(keycode);

	if (keycode <= 0 || keycode > 0xff) return nonedefined;

	// Direct index, built once from the table above so the sparse VK space
	// still resolves in constant time.
	static const char* byCode[256] = { nullptr };
	static const bool built = []() {
		for (const KeyName& k : keynames) byCode[k.code] = k.name;
		return true;
	}();
	(void)built;

	const char* name = byCode[(unsigned char)keycode];
	return name ? name : nonedefined;
}

/* return the name of a joystick button */
const char* osd_joy_name(int joycode)
{
	/* Names live with the code arithmetic in joy_codes.cpp. One buffer per
	   call site would be tidier, but every caller copies the result at once
	   (menu rows build a std::string from it). */
	static char name[32];
	return joy_code_name(joycode, name, sizeof(name));
}

void osd_poll_joysticks(void)
{
	if (joystick > JOY_TYPE_NONE)
	{
		poll_joystick();
		/* After the poll, on the main thread, every frame (the menu may be closed):
		   re-resolves per-device settings when the connected set changed or a
		   backend rescan cleared a device's slot. Never called from inside the poll. */
		input_settings_frame_check();
	}
}

static int resolve_joy(int n);   /* defined below, near osd_analogjoy_read */

/* Player 1's device's RIGHT thumbstick, as a digital direction. `dir` is one
   of OSD_JOY_LEFT/RIGHT/UP/DOWN. 0 when Player 1 has no two-stick device. */
static int p1_right_stick_pressed(int dir)
{
	const int p1 = resolve_joy(0);
	if (p1 < 0 || p1 >= num_joysticks || joy[p1].num_sticks < 2)
		return 0;

	switch (dir)
	{
	case OSD_JOY_LEFT:  return joy[p1].stick[1].axis[0].d1;
	case OSD_JOY_RIGHT: return joy[p1].stick[1].axis[0].d2;
	case OSD_JOY_UP:    return joy[p1].stick[1].axis[1].d1;
	case OSD_JOY_DOWN:  return joy[p1].stick[1].axis[1].d2;
	}
	return 0;
}

/* Joystick check for Player 1's second (fire) stick of a twin-stick panel,
   IPT_JOYSTICKRIGHT_*. Its default binding is a JOY2 direction, which plain
   osd_joy_pressed only hands to Player 1's right thumbstick when there is no
   second device. A second device is often present and is not a fire stick:
   another player's pad, or Steam's virtual pad on SteamOS Desktop, which can
   mirror the real pad so that its LEFT stick would fire. So when Player 1
   holds a gamepad (canonical two-stick layout) a JOY2 direction on this input
   means that pad's right thumbstick and nothing else - one pad carries both
   sticks, as in current MAME. With a non-gamepad device for Player 1 (arcade
   stick, encoder) JOY2 is the second device, as before. Any other binding is
   read as it is. */
int osd_joy_pressed_fire_stick(int joycode)
{
	if (joycode >= OSD_JOY2_LEFT && joycode <= OSD_JOY2_DOWN)
	{
		const int p1 = resolve_joy(0);
		if (p1 >= 0 && p1 < num_joysticks && joy[p1].is_gamepad && joy[p1].num_sticks >= 2)
			return p1_right_stick_pressed(joycode - OSD_JOY2_LEFT + OSD_JOY_LEFT);
	}
	return osd_joy_pressed(joycode);
}

/* check if the joystick is moved in the specified direction, defined in */
/* osdepend.h. Return 0 if it is not pressed, nonzero otherwise. */
int osd_joy_pressed(int joycode)
{
	/* Which joystick, and which control on it? Codes 1-60 are the legacy
	   layout, 61-148 are buttons 11-32 (see joy_codes.h). */
	JoyCodeInfo ci;
	if (!joy_code_decode(joycode, &ci))
		return 0;

	int joy_num = ci.joy;

	if (joy_num == 0)
	{
		/* special case for mouse buttons */
		if (ci.kind == JOYCODE_BUTTON && ci.index < 3 && (mouse_b & (1 << ci.index)))
			return 1;
		if (ci.kind == JOYCODE_ANY && mouse_b) /* any mouse button */
			return 1;
	}

	/* route through the INPUT DEVICES per-player assignment */
	const int requested = joy_num;
	joy_num = resolve_joy(joy_num);

	/* Twin-stick on one gamepad. The OSD code space has no right-thumbstick
	 * codes; an XInput pad's right stick lives in stick[1] of the same
	 * device. When a JOY2 DIRECTION is asked for and there is no second
	 * device to answer it, read player 1's device's second stick instead.
	 * The two twin-stick games, Black Widow and Robotron, default their
	 * fire stick to the JOY2 directions, so one pad plays them twin-stick;
	 * with two pads present, JOY2 still means the second pad, as before.
	 *
	 * "No second device" includes JOY2 resolving to the very device Player 1
	 * uses: with Player 1 assigned to slot 1 in INPUT DEVICES and Player 2
	 * left on AUTO, JOY2 is also slot 1, and reading its LEFT stick made one
	 * stick both move and fire. */
	if (requested == 1 && ci.kind == JOYCODE_DIR &&
		(joy_num < 0 || joy_num + 1 > num_joysticks || joy_num == resolve_joy(0)))
	{
		return p1_right_stick_pressed(ci.index);
	}

	if (joy_num < 0)
		return 0;

	/* do we have as many sticks? */
	if (joy_num + 1 > num_joysticks)
		return 0;

	switch (ci.kind)
	{
	case JOYCODE_DIR:
		/* stick 0, plus the hat on devices that are not gamepad-class */
		return joy_info_dir_pressed(&joy[joy_num], ci.index);

	case JOYCODE_BUTTON:
		return joy_info_button_pressed(&joy[joy_num], ci.index);

	case JOYCODE_ANY:
		/* "Any button" stays the first ten, as it always was. A gamepad
		   reports its D-pad and triggers as buttons 11-16, and counting
		   those would make moving count as firing. */
		for (int i = 0; i < 10; i++)
			if (joy_info_button_pressed(&joy[joy_num], i))
				return 1;
		return 0;

	default:
		break;
	}
	return 0;
}

/* Which device and stick osd_joy_pressed reads for a stick-direction code, for
   the 4-way gate. Same resolution as osd_joy_pressed: resolve_joy, and the
   JOY2 direction with no second device reads Player 1's right stick (stick 1
   of Player 1's device). False when the code is not a stick direction or
   names no device. */
static bool gate4_target(int joycode, int* dev, int* stick, int* dir)
{
	JoyCodeInfo ci;
	if (!joy_code_decode(joycode, &ci) || ci.kind != JOYCODE_DIR)
		return false;
	if (ci.index < OSD_JOY_LEFT || ci.index > OSD_JOY_DOWN)
		return false;

	const int requested = ci.joy;
	const int j = resolve_joy(requested);
	*dir = ci.index;
	if (requested == 1 && (j < 0 || j + 1 > num_joysticks || j == resolve_joy(0)))
	{
		const int p1 = resolve_joy(0);
		if (p1 < 0 || p1 >= num_joysticks || joy[p1].num_sticks < 2)
			return false;
		*dev = p1; *stick = 1;
		return true;
	}
	if (j < 0 || j + 1 > num_joysticks || j >= MAX_JOYSTICKS)
		return false;
	*dev = j; *stick = 0;
	return true;
}

/* Like osd_joy_pressed, but for the direction inputs of 4-way games: a
   gamepad thumbstick or an analog arcade stick reports ONE direction (the
   axis pushed hardest, sticky near the diagonal; see stickshape::Gate4), like
   a 4-way stick with a restrictor plate. Everything else (D-pad, hats, buttons,
   arcade encoders, non-direction codes, the gate switched off) reads exactly
   as osd_joy_pressed does. The values of Gate4 equal OSD_JOY_LEFT..DOWN. */
int osd_joy_pressed_4way(int joycode)
{
	if (!config.stick_4way_gate)
		return osd_joy_pressed(joycode);

	int dev, stick, dir;
	if (!gate4_target(joycode, &dev, &stick, &dir))
		return osd_joy_pressed(joycode);

	const JOYSTICK_INFO& j = joy[dev];
	if (stick >= j.num_sticks || stick >= MAX_JOYSTICK_STICKS)
		return osd_joy_pressed(joycode);

	JoyDeviceShape shape;
	const bool have_shape = joystick_get_device_shape(dev, &shape);
	const bool analog_class = have_shape
		? (shape.cls == JoyClass::Gamepad || shape.cls == JoyClass::AnalogStick)
		: (j.is_gamepad != 0);
	if (!analog_class)
		return osd_joy_pressed(joycode);

	const JOYSTICK_STICK_INFO& st = j.stick[stick];
	if (!st.has_raw || (st.flags & JOYFLAG_UNSIGNED) || st.num_axis != 2)
		return osd_joy_pressed(joycode);
	if (stick == 0 && (j.dpad_x != 0 || j.dpad_y != 0))
		return osd_joy_pressed(joycode);

	/* A device that is not gamepad-class may also answer a direction with a
	   digital hat (joy_info_dir_pressed): leave such a device on the plain path. */
	if (stick == 0 && !j.is_gamepad)
	{
		for (int s = 1; s < j.num_sticks && s < MAX_JOYSTICK_STICKS; ++s)
			if (j.stick[s].num_axis == 2 && (j.stick[s].flags & JOYFLAG_ANALOGUE) == 0)
				return osd_joy_pressed(joycode);
	}
	return st.gate4 == dir ? 1 : 0;
}

/* Map a player-facing joystick number through the INPUT DEVICES assignment.
   A stable id string ("DI:{guid}" / "XINPUT:n") wins when set: the device is
   found wherever it currently sits, and an unplugged device yields no input.
   Otherwise: -1 = AUTO (stick N drives player N), -2 = none, 0.. = a
   specific slot. Returns -1 for "no stick". */
static int resolve_joy(int n)
{
	if (n < 0 || n >= 4) return n;

	if (config.joy_player_id[n][0])
	{
		const int found = joystick_find_by_id(config.joy_player_id[n]);
		if (found >= 0)
			return found;

		/* Linux: older builds saved a pad that has no /dev/input/by-id entry
		   (Bluetooth pads) by its event number, "EVDEV:_dev_input_event29".
		   That number changes between boots, so when no pad answers to it the
		   assignment is treated as AUTO rather than leaving the player with
		   no controller. Picking the device again in INPUT DEVICES saves the
		   new, stable id. Any other id that is absent means unplugged. */
		static const char kLegacy[] = "EVDEV:_dev_input_event";
		if (strncmp(config.joy_player_id[n], kLegacy, sizeof(kLegacy) - 1) == 0)
			return n;
		return -1;
	}

	int v = config.joy_player[n];
	if (v == -1) return n;      /* AUTO */
	if (v < 0)  return -1;      /* NONE */
	return v;
}

int osd_joy_resolve(int player)
{
	return resolve_joy(player);
}

/* Shaped value of a stick axis (-1..1) or an analog trigger (0..1) on joy[s.joy_index].
   *present = 0 (and 0 returned) when the device, stick, axis or trigger does not exist. */
float osd_analog_source_read(const AnalogSource& s, int* present)
{
	if (present) *present = 0;
	if (s.kind == AnalogSrcKind::None || s.joy_index < 0 || s.joy_index >= num_joysticks || s.joy_index >= MAX_JOYSTICKS)
		return 0.f;

	const JOYSTICK_INFO& j = joy[s.joy_index];
	if (s.kind == AnalogSrcKind::Trigger)
	{
		if (s.trigger < 0 || s.trigger >= j.num_triggers || s.trigger > 1)
			return 0.f;
		if (present) *present = 1;
		return j.trigger_shaped[s.trigger];
	}

	if (s.stick < 0 || s.stick >= j.num_sticks || s.stick >= MAX_JOYSTICK_STICKS)
		return 0.f;
	const JOYSTICK_STICK_INFO& st = j.stick[s.stick];
	if (s.axis < 0 || s.axis >= st.num_axis || s.axis >= MAX_JOYSTICK_AXIS)
		return 0.f;
	if (present) *present = 1;
	return st.axis[s.axis].shaped;
}

/* The joy[] slot that drives the menu and the exit-confirm dialog: Player 1's
   pad, as the INPUT DEVICES assignment (or AUTO) resolves it, so the menu is
   navigated with the same pad that plays the game rather than whatever
   happens to sit at joy[0] (a keyboard/mouse peripheral's virtual pad can
   take that slot). Falls back to the first connected gamepad-class device,
   then to 0. With AUTO and one pad at slot 0 this is 0, as before. */
int osd_menu_joy_index(void)
{
	const int p1 = resolve_joy(0);
	if (p1 >= 0 && p1 < MAX_JOYSTICKS && joystick_is_connected(p1))
		return p1;

	for (int i = 0; i < MAX_JOYSTICKS; i++)
		if (joystick_is_connected(i) && joy[i].is_gamepad)
			return i;

	return 0;
}

/* Direction on the pad that drives the menu: its stick, or its hat when it is
   a raw (non-gamepad) device. `dir` is OSD_JOY_LEFT/RIGHT/UP/DOWN. */
int osd_menu_dir_pressed(int dir)
{
	const int m = osd_menu_joy_index();
	if (m < 0 || m >= MAX_JOYSTICKS)
		return 0;
	return joy_info_dir_pressed(&joy[m], dir);
}

/* ---------------------------------------------------------------------------
   Joystick bindings for the three UI functions a cabinet needs without a
   keyboard: Open Menu, Pause and Cancel / Exit. They are ordinary rows in
   inputport_defaults[] (JOY CONFIG (GLOBAL) binds them); this is the reader.

   osd_ui_joy_poll() runs once per frame and latches a press edge for each.
   osd_ui_joy_pressed() reports that edge, so each press acts once.
   --------------------------------------------------------------------------- */
static const int s_uiJoyTypes[3] = { IPT_UI_CONFIGURE, IPT_UI_PAUSE, IPT_UI_CANCEL };
static unsigned char s_uiJoyDown[3] = { 0, 0, 0 };
static unsigned char s_uiJoyEdge[3] = { 0, 0, 0 };

void osd_ui_joy_poll(void)
{
	for (int i = 0; i < 3; i++)
	{
		const int code = input_type_joy(s_uiJoyTypes[i]);
		const unsigned char down =
			(code != 0 && code != IP_JOY_NONE && osd_joy_pressed(code)) ? 1 : 0;
		s_uiJoyEdge[i] = (down && !s_uiJoyDown[i]) ? 1 : 0;
		s_uiJoyDown[i] = down;
	}
}

int osd_ui_joy_pressed(int ipt_type)
{
	for (int i = 0; i < 3; i++)
		if (s_uiJoyTypes[i] == ipt_type)
			return s_uiJoyEdge[i];
	return 0;
}

/* ---------------------------------------------------------------------------
   Cabinet controls: Start 1 as a shift key (see cab_shift.h for the rules).

   Which devices get the layer is config.cabinet_controls:
     AUTO      on when Player 1's device is NOT gamepad-class (an arcade
               encoder in joystick mode); gamepads keep their chords.
     SOFTWARE  on whatever the device is, and the gamepad chords are switched
               off for Player 1's and Player 2's devices so that
               Start 1 + Start 2 means "back" and never "pause".
     APAC/OFF  off.

   "Start 1" and "Start 2" are whatever joystick codes the global binding
   table gives those two inputs, so the pair works when the buttons sit on
   different devices of a dual encoder.
   --------------------------------------------------------------------------- */
static CabShiftState s_cabState = {};
static CabShiftOut   s_cabOut = {};
static int           s_cabActive = 0;

void osd_cab_shift_poll(void)
{
	const int p1 = resolve_joy(0);
	const bool p1ok = (p1 >= 0 && p1 < MAX_JOYSTICKS && p1 < num_joysticks &&
		joystick_is_connected(p1));

	CabShiftIn in = {};
	switch (config.cabinet_controls)
	{
	case CAB_CONTROLS_SOFTWARE: in.active = true; break;
	case CAB_CONTROLS_AUTO:     in.active = p1ok && !joy[p1].is_gamepad; break;
	default:                    in.active = false; break;
	}

	const int s1 = input_type_joy(IPT_START1);
	const int s2 = input_type_joy(IPT_START2);
	in.start1 = (s1 != 0 && s1 != IP_JOY_NONE && osd_joy_pressed(s1));
	in.start2 = (s2 != 0 && s2 != IP_JOY_NONE && osd_joy_pressed(s2));
	if (p1ok)
	{
		in.right = joy_info_dir_pressed(&joy[p1], OSD_JOY_RIGHT) != 0;
		in.down  = joy_info_dir_pressed(&joy[p1], OSD_JOY_DOWN) != 0;
	}

	s_cabActive = in.active ? 1 : 0;
	s_cabOut = cab_shift_step(&s_cabState, in);

	uint32_t exclude = 0;
	if (config.cabinet_controls == CAB_CONTROLS_SOFTWARE)
	{
		const int p2 = resolve_joy(1);
		if (p1 >= 0 && p1 < MAX_JOYSTICKS) exclude |= (1u << p1);
		if (p2 >= 0 && p2 < MAX_JOYSTICKS) exclude |= (1u << p2);
	}
	joystick_set_combo_exclude(exclude);
}

const CabShiftOut* osd_cab_shift(void) { return &s_cabOut; }
int osd_cab_shift_active(void) { return s_cabActive; }

/* return a value in the range -128 .. 128 (yes, 128, not 127) */
void osd_analogjoy_read(int player, int* analog_x, int* analog_y)
{
	*analog_x = *analog_y = 0;

	player = resolve_joy(player);

	/* is there an analog joystick at all? */
	if (player < 0 || player + 1 > num_joysticks || joystick == JOY_TYPE_NONE)
		return;

	*analog_x = joy[player].stick[0].axis[0].pos;
	*analog_y = joy[player].stick[0].axis[1].pos;
}

void osd_trak_read(int player, int* deltax, int* deltay)
{
	// Route each player's trackball/paddle to its assigned mouse device
	// (set in the ANALOG CONFIG menu):
	//   -2 = no device, -1 = merged system mouse, 0.. = specific mouse.
	// A specific assignment is resolved by DEVICE PATH (stable identity)
	// first, so it survives reboots and enumeration-order changes; if the
	// device is unplugged the player gets no input rather than someone
	// else's mouse. Note the merged read (-1) resets the shared deltas,
	// so only one player should use it at a time -- the defaults do.
	int dev = -2;

	if (player >= 0 && player < 4)
	{
		if (config.mouse_player_path[player][0])
			dev = RawInput_FindMouseByPath(config.mouse_player_path[player]);  // -1 if absent
		else
			dev = config.mouse_player[player];

		// path set but device absent: FindMouseByPath returned -1, which
		// would fall through to the merged mouse -- force silence instead
		if (config.mouse_player_path[player][0] && dev < 0)
			dev = -2;
	}

	if (dev == -2)
	{
		*deltax = *deltay = 0;
		return;
	}

	get_mouse_mickeys_ex(dev, deltax, deltay);

	// Per-device sensitivity: only for an explicit device assignment (the merged mouse and
	// index-only assignments are untouched). The scale is a cached float; 1.0f returns at once.
	if (config.mouse_player_path[player][0])
		input_settings_mouse_apply(player, deltax, deltay);
}