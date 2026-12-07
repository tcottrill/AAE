//==========================================================================
// This file is part of the shared rawinput library.
//
// rawinput is free software: you can redistribute it and/or modify it under
// the terms of the GNU General Public License as published by the Free
// Software Foundation, either version 3 of the License, or (at your option)
// any later version. It is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General
// Public License for more details: <https://www.gnu.org/licenses/>.
//
// Copyright (C) 2025-2026 Tim Cottrill
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Authors:
//   - Jay Tennant (original implementation)
//   - TC (Allegro compatibility, full keyboard support, modernization,
//     GLFW-style callbacks, multi-device support)
//
// The master copy lives in C:\Source2026\shared\rawinput. Programs vendor a
// byte-identical copy and keep it in sync with that master.
//==========================================================================
#pragma once

// sys_input.h is the platform-neutral input contract: key codes, callback
// types and the query functions. It needs no <windows.h> and compiles on
// Linux. A backend implements what is declared here; the Windows Raw Input
// backend is rawinput.cpp, and what a Windows program includes is rawinput.h
// (init, shutdown, window-message plumbing, usage guide).
//
// key[] and mouse_b are declared here but DEFINED by the backend's
// translation unit. A new backend must define them, or linking fails.
//
// Three ways to read input, all fed from the same state:
//   * polling      key[], mouse_b, IsKeyDown(), GetMouseX(), ...
//   * callbacks    SetKeyCallback(), SetMouseButtonCallback(),
//                  SetCursorPositionCallback() (GLFW-style)
//   * per device   RawInput_GetMouseCount(), get_mouse_mickeys_ex(), ...
//
// Callbacks may run on a backend thread, never assume the main thread.
// Key states are plain bytes written by one thread and read by another;
// that is deliberate and safe for single-byte flags on the supported targets.
#include <cstdint>

// ---------------------------------------------------------------------------
// AaeKey - canonical physical key codes.
//
// Values are historical Windows VK codes and MUST NOT change: programs store
// them in their configuration files. This is an UNSCOPED enum on purpose: the
// values convert to int, so key[AAEKEY_A] and IsKeyDown(AAEKEY_ESC) need no
// casts. It is an enum rather than macros because macros leak into every
// downstream header, and <linux/input-event-codes.h> defines KEY_A as 30 -
// the two cannot coexist in one translation unit. (rawinput.h offers the
// classic KEY_* macro names for Windows programs that want them.)
//
// Backends translate their native codes to these (Win32: 1:1 with VK codes).
//
// Nine enumerator pairs share a value. All are inherited from the original
// macro names; do NOT "fix" them, and note that a switch over AaeKey cannot
// use both halves of a pair as case labels:
//
//   AAEKEY_TILDE      / AAEKEY_BACKQUOTE     0xc0
//   AAEKEY_COLON      / AAEKEY_SEMICOLON     0xba
//   AAEKEY_BACKSLASH  / AAEKEY_BACKSLASH2    0xdc
//   AAEKEY_ALT        / AAEKEY_LMENU         0xa4
//   AAEKEY_RMENU      / AAEKEY_ALTGR         0xa5
//   AAEKEY_AT         / AAEKEY_SCRLOCK       0x91
//   AAEKEY_CIRCUMFLEX / AAEKEY_NUMLOCK       0x90
//   AAEKEY_F10        / AAEKEY_CONVERT       0x79
//   AAEKEY_F12        / AAEKEY_NOCONVERT     0x7b
// ---------------------------------------------------------------------------
enum AaeKey {
    AAEKEY_A = 0x41, AAEKEY_B = 0x42, AAEKEY_C = 0x43, AAEKEY_D = 0x44,
    AAEKEY_E = 0x45, AAEKEY_F = 0x46, AAEKEY_G = 0x47, AAEKEY_H = 0x48,
    AAEKEY_I = 0x49, AAEKEY_J = 0x4a, AAEKEY_K = 0x4b, AAEKEY_L = 0x4c,
    AAEKEY_M = 0x4d, AAEKEY_N = 0x4e, AAEKEY_O = 0x4f, AAEKEY_P = 0x50,
    AAEKEY_Q = 0x51, AAEKEY_R = 0x52, AAEKEY_S = 0x53, AAEKEY_T = 0x54,
    AAEKEY_U = 0x55, AAEKEY_V = 0x56, AAEKEY_W = 0x57, AAEKEY_X = 0x58,
    AAEKEY_Y = 0x59, AAEKEY_Z = 0x5a,

    AAEKEY_0 = 0x30, AAEKEY_1 = 0x31, AAEKEY_2 = 0x32, AAEKEY_3 = 0x33,
    AAEKEY_4 = 0x34, AAEKEY_5 = 0x35, AAEKEY_6 = 0x36, AAEKEY_7 = 0x37,
    AAEKEY_8 = 0x38, AAEKEY_9 = 0x39,

    AAEKEY_0_PAD = 0x60, AAEKEY_1_PAD = 0x61, AAEKEY_2_PAD = 0x62,
    AAEKEY_3_PAD = 0x63, AAEKEY_4_PAD = 0x64, AAEKEY_5_PAD = 0x65,
    AAEKEY_6_PAD = 0x66, AAEKEY_7_PAD = 0x67, AAEKEY_8_PAD = 0x68,
    AAEKEY_9_PAD = 0x69,

    AAEKEY_F1 = 0x70, AAEKEY_F2 = 0x71, AAEKEY_F3  = 0x72, AAEKEY_F4  = 0x73,
    AAEKEY_F5 = 0x74, AAEKEY_F6 = 0x75, AAEKEY_F7  = 0x76, AAEKEY_F8  = 0x77,
    AAEKEY_F9 = 0x78, AAEKEY_F10 = 0x79, AAEKEY_F11 = 0x7a, AAEKEY_F12 = 0x7b,

    AAEKEY_ESC        = 0x1b,
    AAEKEY_TILDE      = 0xc0,
    AAEKEY_MINUS      = 0xbd,
    AAEKEY_EQUALS     = 0xbb,
    AAEKEY_BACKSPACE  = 0x08,
    AAEKEY_TAB        = 0x09,
    AAEKEY_OPENBRACE  = 0xdb,
    AAEKEY_CLOSEBRACE = 0xdd,
    AAEKEY_ENTER      = 0x0d,
    AAEKEY_COLON      = 0xba,
    AAEKEY_QUOTE      = 0xde,
    AAEKEY_BACKSLASH  = 0xdc,
    AAEKEY_BACKSLASH2 = 0xdc,
    AAEKEY_COMMA      = 0xbc,
    AAEKEY_STOP       = 0xbe,
    AAEKEY_SLASH      = 0xbf,
    AAEKEY_SPACE      = 0x20,

    AAEKEY_INSERT = 0x2d, AAEKEY_DEL  = 0x2e, AAEKEY_HOME = 0x24,
    AAEKEY_END    = 0x23, AAEKEY_PGUP = 0x21, AAEKEY_PGDN = 0x22,
    AAEKEY_LEFT   = 0x25, AAEKEY_RIGHT = 0x27,
    AAEKEY_UP     = 0x26, AAEKEY_DOWN  = 0x28,

    AAEKEY_SLASH_PAD  = 0x6f,
    AAEKEY_ASTERISK   = 0x6a,
    AAEKEY_MINUS_PAD  = 0x6d,
    AAEKEY_PLUS_PAD   = 0x6b,
    AAEKEY_DEL_PAD    = 0x6e,
    AAEKEY_ENTER_PAD  = 0x6c,
    AAEKEY_PRTSCR     = 0x2c,
    AAEKEY_PAUSE      = 0x13,

    AAEKEY_ABNT_C1    = 0xc1,
    AAEKEY_YEN        = 0x7d,
    AAEKEY_KANA       = 0x15,
    AAEKEY_CONVERT    = 0x79,
    AAEKEY_NOCONVERT  = 0x7b,
    AAEKEY_AT         = 0x91,
    AAEKEY_CIRCUMFLEX = 0x90,
    AAEKEY_COLON2     = 0x92,
    AAEKEY_KANJI      = 0x94,
    AAEKEY_EQUALS_PAD = 0x00,
    AAEKEY_BACKQUOTE  = 0xc0,
    AAEKEY_SEMICOLON  = 0xba,

    AAEKEY_LSHIFT   = 0xa0, AAEKEY_RSHIFT   = 0xa1,
    AAEKEY_LCONTROL = 0xa2, AAEKEY_RCONTROL = 0xa3,
    AAEKEY_ALT      = 0xa4, AAEKEY_LMENU    = 0xa4,
    AAEKEY_RMENU    = 0xa5, AAEKEY_ALTGR    = 0xa5,
    AAEKEY_LWIN     = 0x5b, AAEKEY_RWIN     = 0x5c,
    AAEKEY_MENU     = 0x12,
    AAEKEY_SCRLOCK  = 0x91,
    AAEKEY_NUMLOCK  = 0x90,
    AAEKEY_CAPSLOCK = 0x14,

    AAEKEY_MAX = 0xef
};

// Modifier masks passed to the key and mouse button callbacks.
enum RI_Modifiers {
    RI_MOD_SHIFT   = 0x01,
    RI_MOD_CONTROL = 0x02,
    RI_MOD_ALT     = 0x04,
    RI_MOD_SUPER   = 0x08
};

// Current system-wide modifier state as a mask of RI_MOD_* values.
int GetModifierFlags();

// ---------------------------------------------------------------------------
// Callbacks (GLFW-style). Pass nullptr to remove one.
//   key:    key = VK code (left/right resolved), action 1 = pressed, 0 = released
//   button: button 0 = left, 1 = right, 2 = middle; action as above
//   cursor: the accumulated raw position, not window coordinates
// Both mods arguments are an RI_MOD_* mask.
// ---------------------------------------------------------------------------
typedef void (*KeyCallback)(int key, int scancode, int action, int mods);
typedef void (*MouseButtonCallback)(int button, int action, int mods);
typedef void (*CursorPositionCallback)(double xpos, double ypos);

void SetKeyCallback(KeyCallback callback);
void SetMouseButtonCallback(MouseButtonCallback callback);
void SetCursorPositionCallback(CursorPositionCallback callback);

// Multiplier applied to relative motion when it is read (default 1.0).
void set_mouse_mickey_scale(float scale);

// ---------------------------------------------------------------------------
// Multiple mice. Every mouse event carries its source device; state is kept
// per device as well as in the merged stream that the single-mouse functions
// below read. Devices are enumerated at initialization and registered when
// they first send input. Remote-desktop virtual devices are ignored.
//
//   RawInput_GetMouseCount()     number of mice registered
//   RawInput_GetMouseName(i)     display name; "NONE" for a bad index
//   RawInput_GetMousePath(i)     stable device identity (see below); "" if none
//   RawInput_FindMouseByPath(p)  path -> current index, -1 if not attached
//   RawInput_MouseSeenInput(i)   1 once the device has sent input (tells real
//                                mice from phantom collections of keyboards)
//   RawInput_GetMouseButtons(i)  bit0 left, bit1 right, bit2 middle
//   get_mouse_mickeys_ex(i,...)  per-device relative motion, read and reset,
//                                scaled; i = -1 reads the merged stream
//
// A path is the operating system's device path with every character that is
// not a letter or digit replaced by '_', so it survives an ini file and is
// unique per physical port. Save it, not the index: indices can change.
// Name and path pointers stay valid until the library is shut down or
// initialized again.
// ---------------------------------------------------------------------------
#define RI_MAX_MICE 8

int  RawInput_GetMouseCount();
const char* RawInput_GetMouseName(int index);
void get_mouse_mickeys_ex(int index, int* mickeyx, int* mickeyy);
int  RawInput_GetMouseButtons(int index);
int  RawInput_MouseSeenInput(int index);
const char* RawInput_GetMousePath(int index);
int  RawInput_FindMouseByPath(const char* path);

// ---------------------------------------------------------------------------
// Multiple keyboards. Same model as the mice.
//   RawInput_IsKeyDownEx(i, vk)  key state on keyboard i, VK-indexed with the
//                                same translation as key[]; i = -1 is merged
// ---------------------------------------------------------------------------
#define RI_MAX_KBDS 8

int  RawInput_GetKeyboardCount();
const char* RawInput_GetKeyboardName(int index);
const char* RawInput_GetKeyboardPath(int index);
int  RawInput_FindKeyboardByPath(const char* path);
int  RawInput_KeyboardSeenInput(int index);
int  RawInput_IsKeyDownEx(int index, int vk);

// ---------------------------------------------------------------------------
// Allegro-compatible state buffers, merged over all devices.
//   key[vk]   1 while the key is down. Index with a VK code or AAEKEY_*.
//   mouse_b   bit0 left, bit1 right, bit2 middle.
// ---------------------------------------------------------------------------
extern int mouse_b;
extern unsigned char key[256];

// Pause while the window is not active: clears every key, button and pending
// motion, and ignores input until resumed, so nothing sticks down. Calling it
// with the current state is a no-op.
void RawInput_SetPaused(bool paused);

// Keyboard queries. The code is masked to 0..255.
//   isKeyHeld  0 when released, otherwise the number of press messages so far
//              (it grows with auto-repeat).
int isKeyHeld(int vkCode);
bool IsKeyDown(int vkCode);
bool IsKeyUp(int vkCode);

// Window-relative cursor position (the real cursor, not accumulated motion).
void get_mouse_win(int *mickeyx, int *mickeyy);

// Relative motion since the last call, scaled by set_mouse_mickey_scale().
// Resets the stored motion.
void get_mouse_mickeys(int *mickeyx, int *mickeyy);

// Accumulated raw position and wheel. This is the running sum of all raw
// deltas, not the cursor position; the setters move its origin.
int32_t GetMouseX();
int32_t GetMouseY();
int32_t GetMouseWheel();
void SetMouseX(int32_t x);
void SetMouseY(int32_t y);
void SetMouseWheel(int32_t wheel);

// Motion since the last get_mouse_mickeys(); neither resets nor scales.
int32_t GetMouseXChange();
int32_t GetMouseYChange();
int32_t GetMouseWheelChange();

// Merged mouse button state.
bool IsMouseLButtonDown();
bool IsMouseLButtonUp();
bool IsMouseRButtonDown();
bool IsMouseRButtonUp();
bool IsMouseMButtonDown();
bool IsMouseMButtonUp();

// Clears key[] and the hold counters without pausing. Mouse state is kept.
void test_clr();
