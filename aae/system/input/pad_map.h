//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#pragma once
//==============================================================================
// pad_map -- pure gamepad-normalization logic shared by the OS joystick
// backends. No OS headers: unit-tested standalone (tests/pad_map_tests.cpp).
//
// "Canonical" means the XInput layout documented in the XInput button
// layout block in joystick.h; every gamepad-class device fills joy[] in
// this order regardless of how the OS reports it.
//==============================================================================
#include <cstddef>
#include <cstdint>

#include "joystick.h"   // AAE_JOYBTN_* chord bits (Win32-free header)

// Canonical pad button indices (XInput ordering).
enum {
    PAD_BTN_A = 0, PAD_BTN_B, PAD_BTN_X, PAD_BTN_Y,
    PAD_BTN_LB, PAD_BTN_RB, PAD_BTN_BACK, PAD_BTN_START,
    PAD_BTN_LTHUMB, PAD_BTN_RTHUMB,
    PAD_BTN_DPAD_UP, PAD_BTN_DPAD_DOWN, PAD_BTN_DPAD_LEFT, PAD_BTN_DPAD_RIGHT,
    PAD_BTN_LT, PAD_BTN_RT,
    PAD_BTN_COUNT
};

// Number of buttons the Sony pad reports over DirectInput (DualSense: 15;
// the DS4's 14 are a safe prefix of the same order). The remap itself only
// reads up to index 11 -- PS/touchpad/mute (12-14) are dropped.
constexpr int PAD_SONY_RAW_BUTTONS = 15;

// True for Sony pads served by the DirectInput path: DualSense (0CE6),
// DualSense Edge (0DF2), DualShock 4 v1/v2 (05C4/09CC).
bool pad_map_is_sony(uint16_t vid, uint16_t pid);

// Reorder Sony raw DirectInput rgbButtons order into canonical slots.
// raw[i] nonzero = pressed. Writes all PAD_BTN_COUNT entries (0/1); the
// d-pad slots (10..13) are always 0 here -- the d-pad arrives via the POV
// hat and is filled by the caller. PS / touchpad / mute are dropped.
void pad_map_sony_buttons(const uint8_t raw[PAD_SONY_RAW_BUTTONS],
                          uint8_t canonical[PAD_BTN_COUNT]);

// Chord mask (AAE_JOYBTN_* bits) from canonical button states.
uint16_t pad_map_chord_mask(const uint8_t canonical[PAD_BTN_COUNT]);

// ---------------------------------------------------------------------------
// aae.ini [input] joystick_ignore = <tokens>
//
// Comma-separated list of devices that must never become a joy[] slot. Some
// peripherals (gaming keyboards, mice, RGB controllers) expose a genuine
// virtual gamepad node that no capability check can tell from a real pad, so
// the user has to be able to name them. Token forms, whitespace around a
// token ignored:
//   vvvv:pppp      USB vendor:product, hex, case-insensitive ("046d:c21d")
//   vvvv:*         every product of that vendor
//   name=<text>    case-insensitive substring of the device name
// A malformed token is skipped rather than rejecting the whole list, so one
// typo cannot un-ignore the other entries. Pure, platform-neutral: shared by
// the evdev backend and the DirectInput one.
bool pad_ignore_match(const char* list, uint16_t vid, uint16_t pid, const char* name);

// Steam's own device hiding. When Steam launches a game it exports
// SDL_GAMECONTROLLER_IGNORE_DEVICES (the PHYSICAL pads it has virtualized, as
// comma-separated "0xVVVV/0xPPPP" pairs) and sometimes
// SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT (an allow-list: everything else is
// hidden). AAE reads raw evdev rather than SDL, so without honouring them it
// sees the physical pad AND Steam's virtual pad: two players for one person.
// Returns true when the device must be skipped. Either argument may be null or
// empty; an empty/unset EXCEPT hides nothing, and so does an EXCEPT list with
// no well-formed pair. Malformed pairs are skipped. The caller must apply this
// to PHYSICAL devices only: Steam's virtual pads can share a vid:pid with a
// hidden physical pad (045e:028e), see evdev_joystick.cpp.
// IGNORE is checked first, then EXCEPT (SDL's order).
bool pad_env_ignore_match(const char* ignore, const char* except,
                          uint16_t vid, uint16_t pid);

// Pure node classification over capability booleans (the evdev code reads the
// bitsets and is only the caller), so the decision is testable without a
// device and without <linux/input.h>.
struct PadNodeCaps {
    bool hasEvKey  = false;
    bool btnGamepad  = false;   // BTN_GAMEPAD / BTN_SOUTH
    bool btnJoystick = false;   // BTN_JOYSTICK / BTN_TRIGGER
    bool btnLeft   = false;     // BTN_LEFT
    bool relX = false, relY = false;
    bool absX = false, absY = false;
    int  letters   = 0;         // letter keys present (a real keyboard has 26)
};
enum PadNodeClass { PADNODE_UNKNOWN, PADNODE_KEYBOARD, PADNODE_MOUSE, PADNODE_GAMEPAD };

// If the node looked pad-like but was refused, *vetoReason (when non-null) is
// set to a short reason; otherwise it is set to nullptr.
//
// A node is never a Gamepad if it is also a keyboard (>= 20 letter keys), has
// REL_X/REL_Y, or has BTN_LEFT: gaming keyboards and mice expose extra nodes
// with ABS_X/ABS_Y or stray BTN_* bits that the plain pad rules would take.
// Steam's virtual pads (28de:11ff, and the X360 emulation 045e:028e) carry
// none of those, so they are unaffected.
PadNodeClass pad_classify_node(const PadNodeCaps& caps, const char** vetoReason);

// What an evdev node advertises that decides its joy[] slot order. Plain
// booleans so the ranking is unit-testable without <linux/input.h>.
struct PadCaps {
    bool btnSouth  = false;   // BTN_GAMEPAD / BTN_SOUTH / BTN_A
    bool btnJoystick = false; // BTN_JOYSTICK / BTN_TRIGGER (flight stick)
    bool absRx = false, absRy = false;
    bool absZ = false, absRz = false;
    bool absHat0X = false;
    bool btnDpadUp = false;
};

// True when the right stick arrives on ABS_Z/ABS_RZ instead of ABS_RX/ABS_RY:
// the HID gamepad layout (an Xbox Wireless Controller over Bluetooth,
// 045e:0b13, and most DirectInput-style pads). There the triggers are
// ABS_BRAKE (left) / ABS_GAS (right). xpad-style pads have RX/RY and use Z/RZ
// for the triggers, so the two readings of Z/RZ are mutually exclusive.
bool pad_right_stick_on_z_rz(const PadCaps& caps);

// Slot ranking, lowest first:
//   0 full pad (south button + right stick + a trigger/hat/d-pad)
//   1 any other BTN_GAMEPAD device
//   2 BTN_JOYSTICK device
//   3 axis-only
// Real pads sort ahead of the odd gamepad-class nodes keyboards and mice
// expose, so Player 1 lands on the pad the user is actually holding.
int pad_rank(const PadCaps& caps);

// True for the ids Steam Input gives its uinput pads: 28de:11ff, and the X360
// emulation 045e:028e. The second is also a real wired 360 pad, so the caller
// must have established that the node is virtual (sysfs) before asking.
bool pad_is_steam_virtual_id(uint16_t vid, uint16_t pid);

// A Steam virtual pad is a stand-in only when Steam launched us: it then
// exports its device-hiding variables and the physical pad is skipped. With
// neither variable set (SteamOS Desktop, AAE started outside Steam) the
// physical pad is still visible and is the one that reports the user's input
// as-is; the virtual pad carries Steam's desktop layout (mouse/keys), so it
// must not take Player 1 ahead of it. `ignoreEnv`/`exceptEnv` may be null.
bool pad_demote_steam_virtual(bool isVirtualNode, uint16_t vid, uint16_t pid,
                              const char* ignoreEnv, const char* exceptEnv);

// Slot order of two newly found pads: physical gamepads (rank 0, then 1),
// then demoted pads (see above), then rank 2 and 3; event number breaks ties.
// Strict weak ordering for std::stable_sort.
bool pad_slot_before(int rankA, bool demotedA, int evnumA,
                     int rankB, bool demotedB, int evnumB);

// Slot for a pad that appears when slots are already handed out (hotplug, or
// a later scan). Normally it appends (returns numSlots) and nothing moves. The
// one exception keeps pad_slot_before's order true after a hotplug: a physical
// gamepad (rank 0 or 1, not demoted) goes in at the first demoted slot, and
// the caller shifts the demoted pads from there down by one. Without it a
// second real pad plugged in on SteamOS Desktop landed behind the first pad's
// Steam virtual twin, so Player 2 was that twin and the new pad was Player 3.
// `slotDemoted[i]` says whether slot i holds a demoted pad.
int pad_hotplug_slot(const bool* slotDemoted, int numSlots, int newRank, bool newDemoted);

// A demoted pad (Steam's virtual copy of a pad Steam is not hiding) gets NO
// slot while a physical gamepad is connected. It repeats the physical pad's
// input a moment later, so as a second device it played Player 2 - and on a
// SteamOS desktop that put a late second hand on the controls: double moves
// in the frontend and lag in games. With no physical gamepad (Steam Deck
// built-in controls on the desktop: only the virtual pad is readable) it is
// the controller and is kept.
bool pad_leave_out_steam_copy(bool demoted, bool physicalGamepadPresent);

// Identity for a pad with no /dev/input/by-id entry (Bluetooth pads, uinput
// pads). Older builds used the event number, which the kernel hands out in
// probe order: a saved Player assignment could come back on another device,
// and a pad that reconnected could take another pad's slot. This is built
// from what does not change: "pad_vvvv_pppp_" then the device's unique id
// (a Bluetooth pad's address) or, without one, its name. Only letters, digits,
// '_' and '-', so it is safe in aae.ini. `out` is always terminated.
void pad_stable_identity(uint16_t vid, uint16_t pid, const char* uniq,
                         const char* name, char* out, size_t outSize);

// True for an identity of the old event-number form, "_dev_input_event<N>"
// (what joy_playerN_id holds in an aae.ini written by an older build);
// *evnum gets N. evnum may be null.
bool pad_legacy_event_identity(const char* identity, int* evnum);

// Combos must be held this many consecutive polls to fire.
constexpr int PAD_COMBO_CONFIRM_FRAMES = 2;

// Advance one (device, combo) hold counter. Returns true exactly once, on
// the poll where the count reaches PAD_COMBO_CONFIRM_FRAMES; the combo must
// be fully released before it can fire again.
bool pad_map_combo_step(bool held, int* holdFrames);
