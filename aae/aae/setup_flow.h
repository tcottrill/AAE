// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

// Pure step machine for the Quick Setup walkthrough. No drawing, no input, no
// other AAE headers.
#ifndef SETUP_FLOW_H
#define SETUP_FLOW_H

#include <string>

namespace sflow
{
	enum class Step { Closed, AskRun, SkipNote, AskRoms, PickRoms, AskArt, PickArt, Summary };
	enum class Event { Yes, Skip, Back, Picked, PickCancelled, AnyButton };

	struct Flow
	{
		Step step = Step::Closed;
		bool fromMenu = false;   // opened from the QUICK tab: starts at AskRoms
		bool flatpak  = false;   // no picker: AskRun/Yes or a menu open goes straight to Summary
		std::string romDir, artDir;   // set by the Picked event's argument
		bool answered = false;   // true once the first question got Yes or Skip (caller writes quick_setup_shown)
	};

	void open(Flow& f, bool fromMenu, bool flatpak);
	void feed(Flow& f, Event e, const std::string& pickedPath = std::string());
	bool both_skipped(const Flow& f);   // romDir and artDir both empty
}

#endif
