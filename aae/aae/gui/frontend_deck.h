// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

#ifndef FRONTEND_DECK_H
#define FRONTEND_DECK_H

// The DECK frontend style: one framed panel, like the settings menu. A row of
// tabs across the top picks the list (all games, favourites, recent, then a
// tab per maker), the left side is the list with a scrollbar, the right side
// is the selected game's preview, facts, ROM and artwork status and
// description. Drawing only -- the list itself is fe:: (frontend_core.h).
//
// Call between VF.Begin() and VF.End(). previewShowing: a preview clip or
// snapshot is being drawn in the preview box (by the frontend's overlay
// stage), so the placeholder shape is left out.
void deck_draw(bool previewShowing);

// The preview box, in the 1024x768 space: its centre and the largest size a
// picture may take (the picture keeps its own shape inside this).
constexpr float kDeckPreviewCx = 737.0f;
// With its frame (5 outside the picture) a full-height picture spans y = 450
// to 676: just under the rule below the tabs (684) and clear of the title.
constexpr float kDeckPreviewCy = 563.0f;
constexpr float kDeckPreviewW  = 288.0f;
constexpr float kDeckPreviewH  = 216.0f;

#endif // FRONTEND_DECK_H
