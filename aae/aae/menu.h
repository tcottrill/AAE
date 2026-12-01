#pragma once

#ifndef MENU_H
#define MENU_H

// ----------------------------------------------------------------------
// Artwork Availability Flags
// ----------------------------------------------------------------------
// These flags must be set by your texture/artwork loading code after it
// attempts to load each piece of art. When a flag is 0, the corresponding
// menu item will be shown as disabled (grayed, "NOT LOADED") and will not
// accept user input. The menu re-queries these flags each time the Video
// submenu is opened, so they always reflect the current load state.
//
// Usage in your texture/artwork loader:
//
//   #include "menu.h"
//
//   // After attempting to load artwork:
//   g_artworkAvailable = (texture_loaded_ok) ? 1 : 0;
//   g_overlayAvailable = (overlay_loaded_ok) ? 1 : 0;
//   g_bezelAvailable   = (bezel_loaded_ok)   ? 1 : 0;
//   // artcrop depends on bezel being available:
//   g_artcropAvailable = g_bezelAvailable;
//
// These are plain ints (not bools) to stay consistent with the rest of
// the MAME-heritage codebase where int is used for boolean config fields.

extern int g_artworkAvailable;   // 1 = artwork texture loaded ok
extern int g_overlayAvailable;   // 1 = overlay texture loaded ok
extern int g_bezelAvailable;     // 1 = bezel texture loaded ok
extern int g_artcropAvailable;   // 1 = crop-bezel mode is usable (requires bezel)

// ----------------------------------------------------------------------
// Legacy-compatible interface (called from os_basic.cpp / winmain.cpp)
// ----------------------------------------------------------------------

int  get_menu_status();
void set_menu_status(int on);
// 100 while the menu is at tab level; greater than 100 inside a sub-page
// (button lists, DIP switches, player devices...). msg_loop uses "> 100" to
// choose between "back one level" and "close the menu".
int  get_menu_level();
void set_menu_level_top();
// Go back one level: close an open binding choice box, or leave the open
// sub-page for the tab it was opened from.
void menu_navigate_back();
// Step to the previous (dir < 0) or next tab, wrapping. Tab level only.
// Gamepad shoulder buttons; a cabinet reaches the tabs by pushing up past
// the first row.
void menu_change_tab(int dir);
// The dark backdrop and outline all menu-style panels share, in the 1024x768
// overlay (y runs upward). Call between VF.Begin() and VF.End().
void menu_draw_panel(float left, float bottom, float right, float top);
// True while the menu has collapsed to its live tuning strip: one picture
// setting along the bottom edge, the rest of the screen left clear so the
// change can be judged. The renderer skips its full-screen dim then.
bool menu_live_strip_active();
// True while a PRESS KEY/BUTTON capture is waiting. msg_loop must not feed the
// pad's menu shortcuts (back, select, stick) to the menu then, or they would
// abort the capture instead of being bound.
bool menu_is_polling();
// True while a mouse's own page is open: its live MOVEMENT row shows the
// spinner, so the spinner must not also move the menu selection there.
bool menu_mouse_page_open();
void do_the_menu();
// Call every frame, menu open or not: ends a DEVICES "find this pad" rumble when its time is up.
void menu_rumble_tick();
void change_menu_level(int dir);
void change_menu_item(int dir);
void select_menu_item();
void set_points_lines();

// ----------------------------------------------------------------------
// First-run notice
// ----------------------------------------------------------------------
// A one-shot acknowledgement panel drawn over whatever runs first -- the GUI
// frontend, or a game launched straight from the command line. It uses the
// same blue panel as the menu and waits for any key or joystick button, then
// clears aae.ini [main] first_run so it never appears again.
//
// first_run_notice_active() is what input handlers gate on: while it returns
// non-zero they must swallow their input so the dismissing press does not
// also toggle the menu, move the GUI selection, or exit.
int  first_run_notice_active();
void do_the_first_run_notice();

// True (non-zero) while any key or any joystick fire button is physically
// down. The shared "press any button" poll used by the first-run notice and
// the controller guide; only the aggregate JOYn_FIRE codes are checked, so
// analog stick drift can never register as a press.
int  ui_any_input_down();

#endif // MENU_H
