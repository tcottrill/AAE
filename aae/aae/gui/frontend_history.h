// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

#ifndef FRONTEND_HISTORY_H
#define FRONTEND_HISTORY_H

// ----------------------------------------------------------------------
// Game facts for the frontend from a MAME history.xml (arcade-history.com):
// the year, the maker, and the opening paragraph of the description.
//
// The file is large (tens of megabytes, mostly home-computer software), so
// it is read once on a background thread and only the entries for the games
// the emulator actually has are kept. Until that finishes, and for any game
// the file does not cover, find() returns nullptr and the frontend simply
// shows less. The file is optional and is never modified.
//
// Where: aae.ini [main] history_path (config.history_path).
// ----------------------------------------------------------------------

#include <string>
#include <vector>

namespace fehist {

	struct Entry {
		std::string year;     // "1979"; may be "19??" style or empty
		std::string maker;    // "Atari, Incorporated"
		std::string blurb;    // first paragraph of the description, plain ASCII
	};

	// Turn the body of one <text> element into an Entry. Pure text work, no
	// files: decodes the XML entities, finds the "Title (c) YEAR Maker." line
	// and takes the paragraph after it. Characters the vector font cannot
	// draw (anything outside plain ASCII) are dropped. maxBlurb caps the
	// blurb's length; it is cut at a word and marked with "...".
	Entry parse_text(const std::string& xmlText, size_t maxBlurb = 520);

	// Scan `xml` (the whole file's contents) and return the entries for the
	// arcade systems whose names are in `wanted`, as (name, entry) pairs.
	// Software-list entries are skipped. Exposed for the unit test; the
	// frontend uses load_async.
	std::vector<std::pair<std::string, Entry>>
		scan(const std::string& xml, const std::vector<std::string>& wanted);

	// Start reading `path` in the background, keeping the entries for
	// `wanted`. Does nothing if a load for that path has already been started
	// or the path is empty.
	void load_async(const char* path, const std::vector<std::string>& wanted);

	// The entry for a driver (parentName may be nullptr). Lookup order: the
	// driver's own history.xml entry, then a built-in entry for the driver
	// (homebrew games history.xml does not know, e.g. galkon, atvector), then
	// the parent set's history.xml entry. nullptr if there is none, or the
	// file is still being read. The pointer stays valid for the life of the
	// program.
	const Entry* find(const char* driverName, const char* parentName);

	// True once a load has finished (whether or not the file was found).
	bool ready();

	// Wait for a load in progress and release the thread. For shutdown and
	// for tests.
	void wait();

}  // namespace fehist

#endif // FRONTEND_HISTORY_H
