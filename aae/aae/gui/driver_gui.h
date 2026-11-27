// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

#ifndef DRIVER_GUI_H
#define DRIVER_GUI_H

int init_gui();
void run_gui();
void end_gui();

// The frontend's part of the overlay stage, called from video_loop() while
// the frontend is the running driver, between VF.Begin() and VF.End(). It
// draws the selected game's preview clip and its frame. Drawing here, over
// the finished frame, keeps the clip out of the vector glow and persistence
// that everything drawn in run_gui() goes through.
void frontend_overlay_draw();

#endif
