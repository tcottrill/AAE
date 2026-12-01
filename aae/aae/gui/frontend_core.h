// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

#ifndef FRONTEND_CORE_H
#define FRONTEND_CORE_H

// ----------------------------------------------------------------------
// Frontend core: everything about the game list that does not depend on how
// it is drawn. The frontend styles (CLASSIC, WHEEL, ...) are only drawing
// code on top of this, so favourites, recently played, play counts and the
// remembered selection behave the same in every style.
//
// Positions are "unwrapped": the cursor is a plain integer that goes up and
// down without wrapping, and fe::at() maps any position onto the list. That
// lets a style scroll smoothly through the end of the list -- position 22 of
// a 22-game list is simply game 0 again, one row further on.
//
// Saved state lives in frontend.cfg next to aae.ini: favourites, the
// recently-played order, play counts and the last game selected.
// ----------------------------------------------------------------------

#include <string>

struct GameNode;

namespace fe {

	// Frontend styles, the value of config.gui_style (aae.ini [main] gui_style).
	enum Style { STYLE_CLASSIC = 0, STYLE_WHEEL = 1, STYLE_DECK = 2, STYLE_COUNT };
	const char* style_name(int style);          // "CLASSIC", "WHEEL", "DECK"
	int         style_from_string(const char* s);   // unknown text -> CLASSIC
	const char* style_to_string(int style);     // "classic", "wheel", "deck"

	// Which drivers the frontend lists at all, by monitor type: the value of
	// config.gui_filter (aae.ini [main] gui_filter, FRONTEND FILTER in the
	// menu). Clone sets are a separate yes/no, config.gui_hide_clones. Both
	// take effect at once: fe::tick rebuilds the list when either changes.
	enum GameSet { SET_ALL = 0, SET_VECTOR = 1, SET_VECTOR_BW = 2, SET_COUNT };
	const char* set_name(int set);              // "NONE", "VECTOR ONLY", "VECTOR + B/W RASTER"
	int         set_from_string(const char* s); // "none" | "vector" | "vector_bw"; unknown -> none
	const char* set_to_string(int set);

	// Which of the listed games are on show (button 2 steps through these).
	// FILTER_MAKER (one maker's games) is reached only through the tabs below;
	// button 2's cycle and frontend.cfg know the first three.
	enum Filter { FILTER_ALL = 0, FILTER_FAVORITES, FILTER_RECENT, FILTER_COUNT,
	              FILTER_MAKER = FILTER_COUNT };

	// Facts about a game worked out from its driver record (no data file).
	struct GameInfo {
		std::string monitor;    // "COLOR VECTOR", "B/W RASTER (VERTICAL)", ...
		std::string players;    // "1 PLAYER", "1-2 PLAYERS"
		std::string controls;   // "STICK + 2 BUTTONS", "SPINNER + 1 BUTTON", "5 BUTTONS", ...
	};

	// Build the list and load frontend.cfg. Call from the frontend's init.
	// Keeps the current selection when called again (returning from a game).
	void core_init();

	// Once per frame: advances the smoothed scroll position.
	void tick();

	// ---- The list as currently filtered -------------------------------
	int             count();                    // 0 if the filter matches nothing
	const GameNode* at(long pos);               // wraps; nullptr when count() == 0
	const GameNode* selected();                 // at(cursor())
	long            cursor();
	float           scroll();                   // smoothed cursor, for drawing
	void            move(int delta);
	void            jump_letter(int dir);       // to the previous / next first letter
	void            select_game(int gameNum);   // if it is in the current list

	// Letters for a style's alphabet rail.
	char            selected_letter();          // upper case; '#' for a non-letter; 0 if empty
	bool            letter_has_games(char c);   // in the current list

	// ---- Filter ---------------------------------------------------------
	Filter          filter();
	const char*     filter_name();              // "ALL GAMES", "FAVORITES", "RECENTLY PLAYED"
	void            cycle_filter();             // skips filters that would be empty
	void            show_all_games();           // back to ALL GAMES, same game selected (not saved)

	// ---- Tabs (the DECK style) ------------------------------------------
	// The same filters laid out as a row of tabs: ALL GAMES, FAVORITES,
	// RECENT, then one tab per maker that has at least three games listed.
	// Maker names come from history.xml, so the maker tabs appear once that
	// file has been read and are absent without it.
	int             tab_count();
	const char*     tab_name(int tab);
	bool            tab_has_games(int tab);
	int             tab();                      // the tab on show
	void            cycle_tab(int dir);         // -1 / +1, skipping empty tabs
	int             index();                    // the cursor as 0..count()-1

	// ---- Per-game state, saved in frontend.cfg -----------------------
	bool            is_favorite(int gameNum);
	void            toggle_favorite(int gameNum);
	int             play_count(int gameNum);
	void            note_played(int gameNum);   // call when a game is launched

	const GameInfo& info(int gameNum);

	// What a game has on disk. Looked up once per game and kept.
	//   roms     its ROM zip, or its parent set's, is in the ROM folder (the
	//            one set in aae.ini, or the default). Contents are not checked.
	//   artwork  ANY of its artwork is there: a backdrop, an overlay or a
	//            bezel. Found the way the game itself finds it -- the archive
	//            names in the driver's artwork table (which need not be
	//            <name>.zip: starcas uses starcas_aae.zip), or its layout
	//            file. A game with a bezel and overlay but no backdrop
	//            (Star Castle) has artwork.
	struct GameFiles { bool roms = false; bool artwork = false; };
	const GameFiles& files(int gameNum);
	// Forgets every cached GameFiles, so the next files() call looks on disk
	// again. Called when the ROM or artwork folder changes at run time.
	void invalidate_files();

	// The driver's short name ("asteroid"; "" for a bad number) and its
	// parent set's short name (nullptr for a parent or standalone set). Used
	// to look things up by name: preview files, history.xml.
	const char* game_name(int gameNum);
	const char* game_parent(int gameNum);

}  // namespace fe

#endif // FRONTEND_CORE_H
