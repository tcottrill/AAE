#pragma once

// ----------------------------------------------------------------------
// Cabinet "Start 1 as shift" state machine.
//
// An arcade control panel has no spare buttons for the menu, pause or
// exit. Following the Ultimarc I-PAC convention, Start 1 doubles as a
// shift key while it is held:
//
//     Start 1 + stick right   open / close the menu
//     Start 1 + stick down    pause
//     Start 1 + Start 2       back, cascading to exit
//
// A Start 1 press that is released without one of those is passed on to
// the game at the moment of release, as a short press.
//
// This file is the logic only: one call per frame, booleans in, booleans
// out, no globals, no other headers. os_input.cpp feeds it and
// inptport.cpp / aae_emulator.cpp act on the result. Unit tested in
// tests/test_cab_shift.cpp.
// ----------------------------------------------------------------------

// How many frames the game sees Start 1 after a plain tap is released.
#define CAB_SHIFT_TAP_FRAMES 3

struct CabShiftIn {
	bool active;    // is the shift layer switched on this frame?
	bool start1;    // physical state of the controls, this frame
	bool start2;
	bool right;
	bool down;
};

struct CabShiftOut {
	bool menu;            // true for one frame: toggle the menu
	bool pause;           // true for one frame: toggle pause
	bool cancel;          // true for one frame: back / exit
	bool start1_to_game;  // what the game should see on Start 1
	bool swallow;         // Start 1 is acting as shift: Start 2 and the
	                      // Player 1 stick must not reach the game
};

struct CabShiftState {
	bool held;
	bool used;
	bool prevStart2;
	bool prevRight;
	bool prevDown;
	int  tap;
};

// Call once per frame. With in.active false the state is reset and
// Start 1 passes straight through.
CabShiftOut cab_shift_step(CabShiftState* s, const CabShiftIn& in);
