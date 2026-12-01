// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

#include "setup_flow.h"

namespace sflow
{
	void open(Flow& f, bool fromMenu, bool flatpak)
	{
		f.romDir.clear();
		f.artDir.clear();
		f.answered = false;
		f.fromMenu = fromMenu;
		f.flatpak = flatpak;
		if (fromMenu) {
			f.answered = true;
			f.step = flatpak ? Step::Summary : Step::AskRoms;
		}
		else {
			f.step = Step::AskRun;
		}
	}

	void feed(Flow& f, Event e, const std::string& pickedPath)
	{
		switch (f.step) {
		case Step::AskRun:
			if (e == Event::Yes) {
				f.answered = true;
				f.step = f.flatpak ? Step::Summary : Step::AskRoms;
			}
			else if (e == Event::Skip || e == Event::Back) {
				f.answered = true;
				f.step = Step::SkipNote;
			}
			break;
		case Step::SkipNote:
			if (e == Event::AnyButton) f.step = Step::Closed;
			break;
		case Step::AskRoms:
			if (e == Event::Yes) f.step = Step::PickRoms;
			else if (e == Event::Skip) f.step = Step::AskArt;
			else if (e == Event::Back) f.step = f.fromMenu ? Step::Closed : Step::AskRun;
			break;
		case Step::PickRoms:
			if (e == Event::Picked) { f.romDir = pickedPath; f.step = Step::AskArt; }
			else if (e == Event::PickCancelled) f.step = Step::AskArt;
			break;
		case Step::AskArt:
			if (e == Event::Yes) f.step = Step::PickArt;
			else if (e == Event::Skip) f.step = Step::Summary;
			else if (e == Event::Back) f.step = Step::AskRoms;
			break;
		case Step::PickArt:
			if (e == Event::Picked) { f.artDir = pickedPath; f.step = Step::Summary; }
			else if (e == Event::PickCancelled) f.step = Step::Summary;
			break;
		case Step::Summary:
			if (e == Event::AnyButton) f.step = Step::Closed;
			break;
		case Step::Closed:
		default:
			break;
		}
	}

	bool both_skipped(const Flow& f)
	{
		return f.romDir.empty() && f.artDir.empty();
	}
}
