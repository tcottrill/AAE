//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// input_settings: loads input_devices.ini, resolves every connected joystick's
// settings (class defaults -> device -> game, see input_resolve.h) and hands the
// result to the shaping pass (joystick_set_device_shape). Main thread only;
// nothing here runs inside poll_joystick().
#pragma once

#include <string>
#include "layered_settings.h"
#include "input_resolve.h"

// Once (later calls do nothing): loads input_devices.ini (next to aae.ini; a missing file is
// normal), logs MalformedLines() when above zero, turns joystick_shape_require_resolve(true) on,
// then resolves every connected device. Called from setup_config() after the first stick push.
void input_settings_init();

// Every connected device: builds its ResolveIn, resolves, stores the result in the device slot
// (joystick_set_device_shape) and logs the device's line when its result changed. Slots of
// indices that are not connected are cleared. Does nothing until input_settings_init() ran.
void input_settings_resolve_all();

// Once per frame, after poll_joystick() (osd_poll_joysticks). Re-resolves when the set of
// connected devices changed or a connected device's slot is unresolved (a backend rescan
// cleared it). When it resolved something it also re-runs the shaping pass once on the data the
// backend just polled (the poll itself shaped an unresolved device as neutral), so a newly
// plugged device is live on the same frame. The unchanged path is MAX_JOYSTICKS x (joystick_is_connected +
// joystick_get_device_shape): array reads, no strings, no allocation, no locks.
void input_settings_frame_check();

layset::Store& input_settings_store();
void input_settings_mark_dirty();
// If dirty: Save. A failure logs one LOG_ERROR line (with the path) and the store stays dirty,
// but is not retried until the next input_settings_mark_dirty().
void input_settings_save();

// Last result for joystick index; nullptr when not connected or not resolved yet.
const ResolveOut* input_settings_device(int joy_index);

// The resolved result for a connected device WITHOUT the game layer (class defaults + device
// section), recomputed on the call: for the edit helpers' `current`. False when the index is not
// connected or input_settings_init() has not run. Menu edits only; not for per-frame use.
bool input_settings_device_base(int joy_index, ResolveOut* out);

// True when the id can be saved against: false for "XINPUT:*", "WINMM:*" and the Linux event-node
// ids (pad_legacy_event_identity); true for "DI:*" and other "EVDEV:*" ids. Empty or null: false.
bool input_settings_id_is_stable(const char* id);

// Mouse sensitivity (spinners and trackballs; both are mouse devices). Stored in input_devices.ini
// as [mouse <path>] name / sensitivity. Applies only to a player whose config.mouse_player_path is
// that device; the merged system mouse and index-only assignments are never scaled.
int   input_settings_mouse_sensitivity(const char* path);      // percent, clamped 10..400; 100 when absent or bad
// 100 erases the key (and the section when only name is left). Marks the store dirty and refreshes.
void  input_settings_set_mouse_sensitivity(const char* path, const char* display_name, int percent);
// Recomputes the per-player cached scales from config.mouse_player_path[] and the store, and resets
// the remainders. Called from init, from resolve_all, after a sensitivity edit, and by the menu.
void  input_settings_mouse_refresh();
// SPINNER 1:1: the learned counts per turn of the player's assigned mouse, as delivered (x its
// sensitivity / 100); cached, 0 when the player has no assigned mouse path or the figure is not set.
float input_settings_mouse_counts_per_turn(int player);
int   input_settings_mouse_cpt_raw(const char* path);          // learned counts per turn of that mouse, 0 = not set (menu)
void  input_settings_set_mouse_cpt(const char* path, const char* display_name, int counts);   // 0 clears; marks dirty and refreshes
float input_settings_mouse_scale(int player);                // cached; 1.0f when the player has no assigned mouse path
// osd_trak_read's hook: scales both deltas with the player's remainders; a no-op at scale 1.0f.
void  input_settings_mouse_apply(int player, int* dx, int* dy);

// Driver name of the running game; "" in the GUI or when no game is bound.
std::string input_settings_game();
