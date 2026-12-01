// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

// Full-screen folder browser drawn with AAE's own vector font. Usable from the
// keyboard, a joystick or Xbox pad, and the mouse (spinner motion + buttons).
// Directory logic lives in folder_list.h; this file only draws and reads input.
//
// folder_picker_update() is called once per frame by the owner while active.
// It reads input, draws, and reports the outcome. The owner is responsible for
// gating other input handlers while folder_picker_active() is non-zero.
#ifndef FOLDER_PICKER_H
#define FOLDER_PICKER_H

#include <string>

enum class PickResult { Running, Chosen, Cancelled };

// Opens the picker. startDir is used when it is a usable folder, otherwise the
// AAE folder. Nothing is armed until every input has been seen released.
void       folder_picker_open(const char* title, const std::string& startDir);
int        folder_picker_active();
PickResult folder_picker_update(std::string& chosen);   // once per frame while active: reads input, draws

#endif
