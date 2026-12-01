// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

// Quick Setup walkthrough overlay: the first-start questions (run quick setup,
// MAME ROM folder, MAME artwork folder) and the summary. The step logic is in
// setup_flow.h; the folder browser is folder_picker.h. This file draws the
// question panels, reads their input and wires the two together.
//
// setup_wizard_active() is the input gate, same contract as
// first_run_notice_active() and controller_help_active(): while non-zero, input
// handlers swallow their input so the press that answers a question does not
// also fire whatever it is bound to.
#ifndef SETUP_WIZARD_H
#define SETUP_WIZARD_H

int  setup_wizard_active();
void setup_wizard_open(bool fromMenu);   // fromMenu: start at the ROM folder question; restarts a running flow
void do_the_setup_wizard();              // once per frame from video_loop(): auto-open test, input, draw

#endif
