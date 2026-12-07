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
// byte-identical copy of rawinput.h, rawinput.cpp, sys_input.h,
// device_names.h and device_names.cpp, and keep them in sync with it.
//==========================================================================
#pragma once

// =============================================================================
// rawinput - Windows Raw Input for keyboards and mice
//
// FEATURES
//   * Keyboard and mouse input from the Windows Raw Input API, also while the
//     window is not focused.
//   * Three ways to read it: polling (key[], mouse_b, IsKeyDown(), ...),
//     GLFW-style callbacks, and per-device queries.
//   * Several mice and keyboards at once, each with a name and a stable path
//     that can be saved in a settings file.
//   * Allegro-style key[] / mouse_b arrays and the classic KEY_* names.
//   * Left/right Shift, Ctrl and Alt, and numpad keys, resolved correctly.
//   * Input is handled on a worker thread by default, or inline if you prefer.
//   * Pause and resume, so nothing stays "stuck" when the window loses focus.
//
// QUICK START
//   #include "rawinput.h"
//
//   // After the window exists:
//   if (FAILED(RawInput_Initialize(hwnd)))
//       return false;
//
//   LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
//   {
//       switch (msg) {
//       case WM_INPUT:
//           return RawInput_ProcessInput(hWnd, wParam, lParam);
//       case WM_ACTIVATEAPP:
//           RawInput_SetPaused(wParam == FALSE);   // release keys on focus loss
//           break;
//       }
//       return DefWindowProc(hWnd, msg, wParam, lParam);
//   }
//
//   // Every frame:
//   if (key[KEY_ESC]) quit();
//
//   // On exit (optional - it also runs by itself when the program exits):
//   RawInput_Shutdown();
//
// READING INPUT
//   Polling:
//       if (IsKeyDown(KEY_SPACE)) jump();          // or key[KEY_SPACE]
//       if (isKeyHeld(KEY_ENTER) == 1) select();   // 1 on the first press,
//                                                  // counts up while held
//       if (mouse_b & 0x01) fire();                // 1 left, 2 right, 4 middle
//       int mx, my;
//       get_mouse_mickeys(&mx, &my);               // motion since last call
//
//   Callbacks (the same functions work with a lambda that captures nothing):
//       SetKeyCallback([](int vk, int scancode, int action, int mods) {
//           if (action == 1 && vk == KEY_F1) showHelp();   // 1 down, 0 up
//       });
//       SetMouseButtonCallback([](int button, int action, int mods) {});
//       SetCursorPositionCallback([](double x, double y) {});
//
//   Per device (index -1 means all devices together):
//       for (int i = 0; i < RawInput_GetMouseCount(); ++i)
//           printf("%s\n", RawInput_GetMouseName(i));
//       int dx, dy;
//       get_mouse_mickeys_ex(1, &dx, &dy);
//       bool a = RawInput_IsKeyDownEx(0, KEY_A);   // on keyboard 0 only
//       // Save RawInput_GetMousePath(i) in your settings; after a restart
//       // RawInput_FindMouseByPath(saved) gives the current index (or -1).
//
// OPTIONS
//   Before RawInput_Initialize:
//       RawInput_SetSynchronous(true);   // no worker thread, see below
//       RawInput_SetUsbIdsPath(path);    // UTF-8 path of a usb.ids file; used
//                                        // to name devices, loaded on demand
//   At any time:
//       RawInput_SetLogCallback(fn);     // receives status lines; default
//                                        // is silent
//       set_mouse_mickey_scale(2.0f);    // multiplier applied when reading
//       RawInput_SetPaused(bool);        // see QUICK START
//   For tests and automation:
//       RawInput_Inject(record);         // acts as if received via WM_INPUT
//       RawInput_Drain();                // returns when queued input is done
//   Define RAWINPUT_NO_LEGACY_KEY_NAMES before including this file to get
//   only the AAEKEY_* names (needed if another header defines KEY_*).
//
// THREADING AND LIFETIME
//   * Default: RawInput_ProcessInput copies the record to a queue and returns;
//     a worker thread updates the state and calls the callbacks. Callbacks
//     therefore run on that thread, with no library lock held, so they may
//     call any function here except Initialize and Shutdown.
//   * Synchronous mode: the state is updated, and the callbacks run, on the
//     thread that called RawInput_ProcessInput or RawInput_Inject. It has the
//     lowest latency and no thread.
//   * key[], mouse_b and the motion values are read without a lock. Reads
//     never block and motion is never lost, but a read can see a key a moment
//     before or after a callback for it.
//   * Name and path pointers stay valid until Shutdown or the next Initialize.
//   * RawInput_Initialize may be called again; it shuts the old session down
//     first. RawInput_Shutdown does nothing if there is no session, stops the
//     worker thread, and unregisters the devices. It is also run at program
//     exit, but a program that loads this library inside a DLL should call it
//     itself before the DLL unloads.
//   * Do not call Initialize or Shutdown while another thread is feeding input,
//     or from inside a callback.
// =============================================================================

#include <windows.h>
#include "sys_input.h"

// Registers the keyboard and mouse for Raw Input (with RIDEV_INPUTSINK) for
// hWnd, clears all state, enumerates the present devices and, unless
// RawInput_SetSynchronous(true) was called, starts the worker thread.
// Returns S_OK, or E_FAIL if registration fails.
HRESULT RawInput_Initialize(HWND hWnd);

// Call from the window procedure on WM_INPUT. Always returns DefWindowProc's
// result, as Raw Input requires.
LRESULT RawInput_ProcessInput(HWND hWnd, WPARAM wParam, LPARAM lParam);

// Stops the worker thread, unregisters the Raw Input devices. Safe to call any
// number of times, with or without a session.
void RawInput_Shutdown();

// true: process input inline on the calling thread, no worker thread.
// false (default): use the worker thread. Takes effect at the next Initialize.
void RawInput_SetSynchronous(bool enabled);

// Receives one-line status messages (device registration, usb.ids). May be
// called from any thread. nullptr (the default) is silent.
void RawInput_SetLogCallback(void (*fn)(const char* message));

// Path (UTF-8) of a usb.ids file used to name devices that Windows does not.
// Read on first use, up to 4 MB. nullptr or "" (the default) disables it.
void RawInput_SetUsbIdsPath(const char* utf8Path);

// Processes a record exactly as if it had arrived through WM_INPUT. A record
// with a null hDevice only updates the merged state.
void RawInput_Inject(const RAWINPUT& input);

// Waits until every queued record has been processed. Returns at once in
// synchronous mode, with no session, and when called from a callback.
void RawInput_Drain();

#ifndef RAWINPUT_NO_LEGACY_KEY_NAMES
// Classic Allegro-style names for the AAEKEY_* codes. The values are those of
// the classic header; see README.md.
#define KEY_A                 AAEKEY_A
#define KEY_B                 AAEKEY_B
#define KEY_C                 AAEKEY_C
#define KEY_D                 AAEKEY_D
#define KEY_E                 AAEKEY_E
#define KEY_F                 AAEKEY_F
#define KEY_G                 AAEKEY_G
#define KEY_H                 AAEKEY_H
#define KEY_I                 AAEKEY_I
#define KEY_J                 AAEKEY_J
#define KEY_K                 AAEKEY_K
#define KEY_L                 AAEKEY_L
#define KEY_M                 AAEKEY_M
#define KEY_N                 AAEKEY_N
#define KEY_O                 AAEKEY_O
#define KEY_P                 AAEKEY_P
#define KEY_Q                 AAEKEY_Q
#define KEY_R                 AAEKEY_R
#define KEY_S                 AAEKEY_S
#define KEY_T                 AAEKEY_T
#define KEY_U                 AAEKEY_U
#define KEY_V                 AAEKEY_V
#define KEY_W                 AAEKEY_W
#define KEY_X                 AAEKEY_X
#define KEY_Y                 AAEKEY_Y
#define KEY_Z                 AAEKEY_Z
#define KEY_0                 AAEKEY_0
#define KEY_1                 AAEKEY_1
#define KEY_2                 AAEKEY_2
#define KEY_3                 AAEKEY_3
#define KEY_4                 AAEKEY_4
#define KEY_5                 AAEKEY_5
#define KEY_6                 AAEKEY_6
#define KEY_7                 AAEKEY_7
#define KEY_8                 AAEKEY_8
#define KEY_9                 AAEKEY_9
#define KEY_0_PAD             AAEKEY_0_PAD
#define KEY_1_PAD             AAEKEY_1_PAD
#define KEY_2_PAD             AAEKEY_2_PAD
#define KEY_3_PAD             AAEKEY_3_PAD
#define KEY_4_PAD             AAEKEY_4_PAD
#define KEY_5_PAD             AAEKEY_5_PAD
#define KEY_6_PAD             AAEKEY_6_PAD
#define KEY_7_PAD             AAEKEY_7_PAD
#define KEY_8_PAD             AAEKEY_8_PAD
#define KEY_9_PAD             AAEKEY_9_PAD
#define KEY_F1                AAEKEY_F1
#define KEY_F2                AAEKEY_F2
#define KEY_F3                AAEKEY_F3
#define KEY_F4                AAEKEY_F4
#define KEY_F5                AAEKEY_F5
#define KEY_F6                AAEKEY_F6
#define KEY_F7                AAEKEY_F7
#define KEY_F8                AAEKEY_F8
#define KEY_F9                AAEKEY_F9
#define KEY_F10               AAEKEY_F10
#define KEY_F11               AAEKEY_F11
#define KEY_F12               AAEKEY_F12
#define KEY_ESC               AAEKEY_ESC
#define KEY_TILDE             AAEKEY_TILDE
#define KEY_MINUS             AAEKEY_MINUS
#define KEY_EQUALS            AAEKEY_EQUALS
#define KEY_BACKSPACE         AAEKEY_BACKSPACE
#define KEY_TAB               AAEKEY_TAB
#define KEY_OPENBRACE         AAEKEY_OPENBRACE
#define KEY_CLOSEBRACE        AAEKEY_CLOSEBRACE
#define KEY_ENTER             AAEKEY_ENTER
#define KEY_COLON             AAEKEY_COLON
#define KEY_QUOTE             AAEKEY_QUOTE
#define KEY_BACKSLASH         AAEKEY_BACKSLASH
#define KEY_BACKSLASH2        AAEKEY_BACKSLASH2
#define KEY_COMMA             AAEKEY_COMMA
#define KEY_STOP              AAEKEY_STOP
#define KEY_SLASH             AAEKEY_SLASH
#define KEY_SPACE             AAEKEY_SPACE
#define KEY_INSERT            AAEKEY_INSERT
#define KEY_DEL               AAEKEY_DEL
#define KEY_HOME              AAEKEY_HOME
#define KEY_END               AAEKEY_END
#define KEY_PGUP              AAEKEY_PGUP
#define KEY_PGDN              AAEKEY_PGDN
#define KEY_LEFT              AAEKEY_LEFT
#define KEY_RIGHT             AAEKEY_RIGHT
#define KEY_UP                AAEKEY_UP
#define KEY_DOWN              AAEKEY_DOWN
#define KEY_SLASH_PAD         AAEKEY_SLASH_PAD
#define KEY_ASTERISK          AAEKEY_ASTERISK
#define KEY_MINUS_PAD         AAEKEY_MINUS_PAD
#define KEY_PLUS_PAD          AAEKEY_PLUS_PAD
#define KEY_DEL_PAD           AAEKEY_DEL_PAD
#define KEY_ENTER_PAD         AAEKEY_ENTER_PAD
#define KEY_PRTSCR            AAEKEY_PRTSCR
#define KEY_PAUSE             AAEKEY_PAUSE
#define KEY_ABNT_C1           AAEKEY_ABNT_C1
#define KEY_YEN               AAEKEY_YEN
#define KEY_KANA              AAEKEY_KANA
#define KEY_CONVERT           AAEKEY_CONVERT
#define KEY_NOCONVERT         AAEKEY_NOCONVERT
#define KEY_AT                AAEKEY_AT
#define KEY_CIRCUMFLEX        AAEKEY_CIRCUMFLEX
#define KEY_COLON2            AAEKEY_COLON2
#define KEY_KANJI             AAEKEY_KANJI
#define KEY_EQUALS_PAD        AAEKEY_EQUALS_PAD
#define KEY_BACKQUOTE         AAEKEY_BACKQUOTE
#define KEY_SEMICOLON         AAEKEY_SEMICOLON
#define KEY_LSHIFT            AAEKEY_LSHIFT
#define KEY_RSHIFT            AAEKEY_RSHIFT
#define KEY_LCONTROL          AAEKEY_LCONTROL
#define KEY_RCONTROL          AAEKEY_RCONTROL
#define KEY_ALT               AAEKEY_ALT
#define KEY_LMENU             AAEKEY_LMENU
#define KEY_RMENU             AAEKEY_RMENU
#define KEY_ALTGR             AAEKEY_ALTGR
#define KEY_LWIN              AAEKEY_LWIN
#define KEY_RWIN              AAEKEY_RWIN
#define KEY_MENU              AAEKEY_MENU
#define KEY_SCRLOCK           AAEKEY_SCRLOCK
#define KEY_NUMLOCK           AAEKEY_NUMLOCK
#define KEY_CAPSLOCK          AAEKEY_CAPSLOCK
#define KEY_MAX               AAEKEY_MAX
#endif // RAWINPUT_NO_LEGACY_KEY_NAMES
