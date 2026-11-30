// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

#ifndef FRONTEND_WHEEL_H
#define FRONTEND_WHEEL_H

// The WHEEL frontend style: game names ride a curved rail on the right, the
// left half shows the selected game's details, and a letter rail runs down
// the left edge. Drawing only -- the list itself is fe:: (frontend_core.h).
//
// Call between VF.Begin() and VF.End(). launchFrame is -1 normally, or the
// frame number (0..kWheelLaunchFrames) of the short launch flourish.
// previewShowing: a preview clip is being drawn in the preview box (by the
// frontend's overlay stage), so the placeholder shape is left out.
constexpr int kWheelLaunchFrames = 26;
void wheel_draw(int launchFrame, bool previewShowing);

// The preview box, in the 1024x768 space: its centre and the largest size a
// clip may take (the clip keeps its own shape inside this).
constexpr float kWheelPreviewCx = 174.0f;
constexpr float kWheelPreviewCy = 348.0f;

// Offset of the shared title in this style from CLASSIC's (0 = same height).
constexpr int kWheelTitleDrop = 0;
constexpr float kWheelPreviewW  = 216.0f;
constexpr float kWheelPreviewH  = 162.0f;

#endif // FRONTEND_WHEEL_H
