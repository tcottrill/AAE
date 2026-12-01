// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

// Pure directory-listing logic for the Quick Setup folder picker. No drawing,
// no input, no other AAE headers. Strings are UTF-8 / native narrow strings and
// nothing here throws.
#ifndef FOLDER_LIST_H
#define FOLDER_LIST_H

#include <cstddef>
#include <string>
#include <vector>

namespace flist
{
	struct Listing
	{
		std::string path;                 // normalized absolute path; "" = the root list
		std::vector<std::string> dirs;    // sub-folder names (or full root paths when path == "")
		int  zipCount = 0;                // *.zip files directly in path, capped at 9999
		bool ok = true;                   // false: path could not be read (dirs holds the root list)
	};

	Listing     list(const std::string& path);          // "" lists the roots
	std::string parent(const std::string& path);        // "" when path is a root or ""
	std::vector<std::string> roots();                    // Windows: "C:\\", "D:\\"...; Linux: "/", $HOME, mounts under /run/media/*/ and /media/
	bool        usable(const std::string& path);         // exists, is a directory, round-trips through fs::path(path).string()
	std::string printable(const std::string& name);      // upper case, bytes outside 0x20-0x7E become '?'
	std::string fit_left(const std::string& s, size_t maxChars);   // keeps the tail: "...ION\\MAME\\ROMS"
	std::string fit_right(const std::string& s, size_t maxChars);  // keeps the head: "VERY LONG NA..."
}

#endif
