// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

#ifndef FRONTEND_VIDEO_H
#define FRONTEND_VIDEO_H

// ----------------------------------------------------------------------
// Frontend previews: the picture shown for the selected game. Either a small
// video clip, playing in a loop with no sound, or a still snapshot. Whichever
// it is, the caller gets the current picture as plain RGBA; how that reaches
// the screen is the renderer's business (gui_image_draw in
// opengl_renderer.h), so this file knows nothing about OpenGL or Vulkan.
//
// What is shown for a game, first match wins:
//     1. its own video clip
//     2. its own snapshot
//     3. its parent set's video clip      (a clone borrows its parent's)
//     4. its parent set's snapshot
// so a game's own picture always wins, a clone with nothing of its own
// borrows its parent's, and nothing is shown only when neither has one.
//
// Where they are looked for, by driver name:
//     videos     config.video_path  (aae.ini [main] video_path)   <name>.mp4
//     snapshots  config.snap_path   (aae.ini [main] snap_path)    <name>.png
// An empty setting means a folder beside the executable: frontend/videos
// and frontend/snaps.
// each tried as  <path>/<name>.ext,  <path>/<L>/<name>.ext  and
// <path>/<L>/<L>/<name>.ext, where L is the name's first letter in upper case
// ('#' if it does not start with a letter).
//
// Videos are decoded on their own thread with FFmpeg, which is OPTIONAL: its
// DLLs are loaded on first use, and without them only snapshots are shown.
// Snapshots need nothing extra. Videos are Windows-only for now.
// ----------------------------------------------------------------------

#include <cstdint>
#include <string>

namespace fevid {

	// True when FFmpeg could be loaded (videos can play). Cheap after the
	// first call.
	bool available();

	// The file that would be shown for a driver, by the order above, or "" if
	// there is nothing. parentName may be nullptr. *isVideo says which kind.
	// Results are remembered, so this is cheap to call every frame.
	std::string find_media(const char* driverName, const char* parentName, bool* isVideo);

	// Show the preview for this driver: start its clip, or load its snapshot.
	// Asking again for what is already showing does nothing.
	void show_for(const char* driverName, const char* parentName);

	// Play this video file, looping, or show this image file. "" (or nullptr)
	// clears the preview. Asking for the file already showing does nothing.
	void play(const char* path);
	void show_image(const char* path);

	// The current picture: width * height RGBA texels, top row first. Returns
	// false when there is nothing to show (yet). The pointer stays valid until
	// unlock_frame(); always pair the two, and be quick.
	bool lock_frame(const uint32_t** pixels, int* width, int* height);
	void unlock_frame();

	// Stop and free everything. Safe to call when nothing is showing.
	void shutdown();

}  // namespace fevid

#endif // FRONTEND_VIDEO_H
