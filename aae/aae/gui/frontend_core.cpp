//============================================================================
// frontend_core.cpp - game list, favourites, recently played, play counts.
// See frontend_core.h. No drawing here.
//============================================================================

#include "frontend_core.h"
#include "frontend_history.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <unordered_map>
#include <vector>

#include "aae_mame_driver.h"
#include "driver_registry.h"
#include "inptport.h"
#include "game_list.h"
#include "config.h"
#include "path_helper.h"
#include "mame_layout.h" // Layout_FindArtworkSource
#include "sys_str.h"     // aae_stricmp
#include "sys_log.h"

namespace {

	constexpr int kMaxRecent = 20;

	GameList          s_list;               // every driver, sorted by name
	std::vector<int>  s_order;              // indices into s_list for the current filter
	int               s_guiSorted = -1;     // sorted index of the frontend's own driver
	long              s_cursor = 0;
	float             s_scroll = 0.0f;
	fe::Filter        s_filter = fe::FILTER_ALL;
	bool              s_built = false;

	// Saved state, keyed by driver name so it survives the driver table
	// being reordered or extended.
	std::vector<std::string>             s_favs;
	std::vector<std::string>             s_recent;      // most recent first
	std::unordered_map<std::string, int> s_counts;
	std::string                          s_last;        // last game selected / played

	std::unordered_map<int, fe::GameInfo> s_infoCache;

	const char* driver_name(int gameNum)
	{
		const auto& reg = aae::AllDrivers();
		if (gameNum < 0 || gameNum >= (int)reg.size() || !reg[gameNum] || !reg[gameNum]->name)
			return "";
		return reg[gameNum]->name;
	}

	bool contains(const std::vector<std::string>& v, const char* name)
	{
		for (const std::string& s : v)
			if (s == name) return true;
		return false;
	}

	// Which drivers the frontend lists at all (FRONTEND FILTER and HIDE CLONES
	// in the menu). Two independent choices: the kind of monitor, and whether
	// clone sets are listed beside their parents. Both are worked out from the
	// driver record, so nothing here needs maintaining as the driver table
	// grows. The frontend's own driver is a vector driver with no parent, so
	// it always passes (and is then left out of the list by name).
	//
	// Frontend only: launching by name from the command line and the game
	// list options read the full driver table.
	bool keep_driver(const AAEDriver* d)
	{
		if (!d) return false;
		const int va = d->video_attributes;

		if (config.gui_filter == fe::SET_VECTOR && !(va & VIDEO_TYPE_VECTOR))
			return false;
		if (config.gui_filter == fe::SET_VECTOR_BW &&
			!(va & VIDEO_TYPE_VECTOR) && !(va & VIDEO_TYPE_RASTER_BW))
			return false;

		if (config.gui_hide_clones && driver_parent_archive(d) != nullptr)
			return false;

		return true;
	}

	// The settings the list was last built with; fe::tick rebuilds when the
	// menu changes them.
	int  s_builtSet = -1;
	int  s_builtHideClones = -1;
	bool s_keepSelection = false;   // rebuild after a settings change: stay put

	std::string cfg_path()
	{
		return getpathM(0, "frontend.cfg");
	}

	// frontend.cfg: one record per line, a keyword then its values.
	//   fav <name> | recent <name> | count <name> <n> | last <name> | filter <n>
	void load_state()
	{
		s_favs.clear();
		s_recent.clear();
		s_counts.clear();
		s_last.clear();

		FILE* f = nullptr;
#ifdef _WIN32
		fopen_s(&f, cfg_path().c_str(), "r");
#else
		f = fopen(cfg_path().c_str(), "r");
#endif
		if (!f) return;

		char line[256];
		while (fgets(line, sizeof(line), f))
		{
			char key[32] = "", name[128] = "";
			int n = 0;
#ifdef _WIN32
			const int got = sscanf_s(line, "%31s %127s %d", key, (unsigned)sizeof(key),
				name, (unsigned)sizeof(name), &n);
#else
			const int got = sscanf(line, "%31s %127s %d", key, name, &n);
#endif
			if (got < 2) continue;

			if (!strcmp(key, "fav")) {
				if (!contains(s_favs, name)) s_favs.push_back(name);
			}
			else if (!strcmp(key, "recent")) {
				if (!contains(s_recent, name) && (int)s_recent.size() < kMaxRecent)
					s_recent.push_back(name);
			}
			else if (!strcmp(key, "count")) {
				if (got >= 3 && n > 0) s_counts[name] = n;
			}
			else if (!strcmp(key, "last")) {
				s_last = name;
			}
			else if (!strcmp(key, "filter")) {
				const int v = atoi(name);
				if (v >= 0 && v < fe::FILTER_COUNT) s_filter = (fe::Filter)v;
			}
		}
		fclose(f);
	}

	void save_state()
	{
		FILE* f = nullptr;
#ifdef _WIN32
		fopen_s(&f, cfg_path().c_str(), "w");
#else
		f = fopen(cfg_path().c_str(), "w");
#endif
		if (!f) {
			LOG_INFO("Frontend: could not write %s", cfg_path().c_str());
			return;
		}
		// A maker tab is not saved: it depends on history.xml being there.
		fprintf(f, "filter %d\n", (s_filter < fe::FILTER_COUNT) ? (int)s_filter : 0);
		if (!s_last.empty()) fprintf(f, "last %s\n", s_last.c_str());
		for (const std::string& s : s_favs)   fprintf(f, "fav %s\n", s.c_str());
		for (const std::string& s : s_recent) fprintf(f, "recent %s\n", s.c_str());
		for (const auto& kv : s_counts)       fprintf(f, "count %s %d\n", kv.first.c_str(), kv.second);
		fclose(f);
	}

	// ---- Makers (the DECK style's maker tabs) ----
	// s_makers: the makers that get a tab, most games first. s_makerOf: for
	// each entry of s_list, its index into s_makers, or -1. Both are rebuilt
	// from history.xml whenever the list is, once that file has been read.
	constexpr int kMaxMakerTabs = 5;
	constexpr int kMinMakerGames = 3;
	std::vector<std::string> s_makers;
	std::vector<int>         s_makerOf;
	bool                     s_makersBuilt = false;
	std::string              s_makerSel;         // maker on show under FILTER_MAKER

	// "Atari, Incorporated" -> "ATARI"; "Sega Enterprises" -> "SEGA". The
	// first word, upper case, is enough to group a maker's games and short
	// enough for a tab.
	std::string maker_key(const std::string& maker)
	{
		std::string k;
		for (char ch : maker)
		{
			const unsigned char c = (unsigned char)ch;
			if (std::isalnum(c)) k += (char)std::toupper(c);
			else if (!k.empty()) break;
		}
		return (k.size() >= 2) ? k : std::string();
	}

	int maker_index(const std::string& key)
	{
		for (int i = 0; i < (int)s_makers.size(); ++i)
			if (s_makers[i] == key) return i;
		return -1;
	}

	void rebuild_makers()
	{
		s_makers.clear();
		s_makerOf.assign(s_list.size(), -1);
		if (!fehist::ready()) return;
		s_makersBuilt = true;

		const auto& reg = aae::AllDrivers();
		std::vector<std::string> keys(s_list.size());
		std::vector<std::pair<std::string, int>> counts;
		for (int i = 0; i < (int)s_list.size(); ++i)
		{
			if (i == s_guiSorted) continue;
			const int g = s_list[i].gameNum;
			const fehist::Entry* e = fehist::find(driver_name(g),
				(g >= 0 && g < (int)reg.size() && reg[g]) ? driver_parent_archive(reg[g]) : nullptr);
			if (!e) continue;
			keys[i] = maker_key(e->maker);
			if (keys[i].empty()) continue;

			bool seen = false;
			for (auto& c : counts)
				if (c.first == keys[i]) { ++c.second; seen = true; break; }
			if (!seen) counts.emplace_back(keys[i], 1);
		}

		std::stable_sort(counts.begin(), counts.end(),
			[](const std::pair<std::string, int>& a, const std::pair<std::string, int>& b)
			{ return a.second > b.second; });
		for (const auto& c : counts)
		{
			if (c.second < kMinMakerGames || (int)s_makers.size() >= kMaxMakerTabs) break;
			s_makers.push_back(c.first);
		}
		for (int i = 0; i < (int)s_list.size(); ++i)
			if (!keys[i].empty()) s_makerOf[i] = maker_index(keys[i]);
	}

	bool in_maker(int listIndex, int maker)
	{
		return maker >= 0 && listIndex < (int)s_makerOf.size() && s_makerOf[listIndex] == maker;
	}

	// Would this filter show anything? (FILTER_MAKER: the maker in s_makerSel.)
	int filter_size(fe::Filter fl)
	{
		const int maker = (fl == fe::FILTER_MAKER) ? maker_index(s_makerSel) : -1;
		int n = 0;
		for (int i = 0; i < (int)s_list.size(); ++i)
		{
			if (i == s_guiSorted) continue;
			const char* name = driver_name(s_list[i].gameNum);
			if (fl == fe::FILTER_FAVORITES && !contains(s_favs, name)) continue;
			if (fl == fe::FILTER_RECENT && !contains(s_recent, name)) continue;
			if (fl == fe::FILTER_MAKER && !in_maker(i, maker)) continue;
			++n;
		}
		return n;
	}

	void rebuild_order()
	{
		s_order.clear();

		if (s_filter == fe::FILTER_RECENT)
		{
			// Most recently played first, not alphabetical.
			for (const std::string& r : s_recent)
				for (int i = 0; i < (int)s_list.size(); ++i)
					if (i != s_guiSorted && r == driver_name(s_list[i].gameNum)) {
						s_order.push_back(i);
						break;
					}
			return;
		}

		const int maker = (s_filter == fe::FILTER_MAKER) ? maker_index(s_makerSel) : -1;
		for (int i = 0; i < (int)s_list.size(); ++i)
		{
			if (i == s_guiSorted) continue;
			if (s_filter == fe::FILTER_FAVORITES &&
				!contains(s_favs, driver_name(s_list[i].gameNum)))
				continue;
			if (s_filter == fe::FILTER_MAKER && !in_maker(i, maker))
				continue;
			s_order.push_back(i);
		}
	}

	long wrap_pos(long pos)
	{
		const long n = (long)s_order.size();
		if (n <= 0) return 0;
		return ((pos % n) + n) % n;
	}

	char first_letter(const GameNode* n)
	{
		if (!n || n->displayName.empty()) return 0;
		const unsigned char c = (unsigned char)n->displayName[0];
		return std::isalpha(c) ? (char)std::toupper(c) : '#';
	}

	// Put the cursor on the game named `name`, if the current list has it.
	bool select_name(const std::string& name)
	{
		if (name.empty()) return false;
		for (int i = 0; i < (int)s_order.size(); ++i)
		{
			if (name == driver_name(s_list[s_order[i]].gameNum))
			{
				s_cursor = i;
				s_scroll = (float)i;
				return true;
			}
		}
		return false;
	}

	fe::GameInfo derive_info(int gameNum)
	{
		fe::GameInfo out;
		const auto& reg = aae::AllDrivers();
		if (gameNum < 0 || gameNum >= (int)reg.size() || !reg[gameNum])
			return out;
		const AAEDriver* d = reg[gameNum];

		// ---- Monitor ----
		const int va = d->video_attributes;
		if (va & VIDEO_TYPE_VECTOR)
			out.monitor = (va & VECTOR_USES_COLOR) ? "COLOR VECTOR" : "B/W VECTOR";
		else
			out.monitor = (va & VIDEO_TYPE_RASTER_BW) ? "B/W RASTER" : "COLOR RASTER";
		if (d->rotation & ORIENTATION_SWAP_XY)
			out.monitor += " (VERTICAL)";

		// ---- Controls and players, from the input ports ----
		bool stick = false, twin = false, dial = false, paddle = false;
		bool track = false, adstick = false, p2 = false;
		unsigned buttonMask = 0;

		for (const InputPort* in = d->input_ports; in && in->type != IPT_END; ++in)
		{
			const int base = (int)(in->type & ~IPF_MASK);
			const bool isControl =
				(base >= IPT_JOYSTICK_UP && base <= IPT_JOYSTICKLEFT_RIGHT) ||
				(base >= IPT_BUTTON1 && base <= IPT_BUTTON10) ||
				base == IPT_DIAL || base == IPT_PADDLE ||
				base == IPT_TRACKBALL_X || base == IPT_TRACKBALL_Y ||
				base == IPT_AD_STICK_X || base == IPT_AD_STICK_Y;

			if (base == IPT_START2) p2 = true;
			if (!isControl) continue;

			if ((in->type & IPF_PLAYERMASK) != IPF_PLAYER1) {
				p2 = true;
				continue;
			}

			if (base >= IPT_JOYSTICK_UP && base <= IPT_JOYSTICK_RIGHT)            stick = true;
			else if (base >= IPT_JOYSTICKRIGHT_UP && base <= IPT_JOYSTICKLEFT_RIGHT) twin = true;
			else if (base >= IPT_BUTTON1 && base <= IPT_BUTTON10)                 buttonMask |= 1u << (base - IPT_BUTTON1);
			else if (base == IPT_DIAL)                                            dial = true;
			else if (base == IPT_PADDLE)                                          paddle = true;
			else if (base == IPT_TRACKBALL_X || base == IPT_TRACKBALL_Y)          track = true;
			else                                                                  adstick = true;
		}

		int buttons = 0;
		for (unsigned m = buttonMask; m; m >>= 1) buttons += (int)(m & 1u);

		const char* primary =
			twin ? "TWIN STICKS" : stick ? "STICK" : dial ? "SPINNER" :
			paddle ? "PADDLE" : track ? "TRACKBALL" : adstick ? "ANALOG STICK" : "";

		char buf[64];
		if (primary[0] && buttons > 0)
			snprintf(buf, sizeof(buf), "%s + %d BUTTON%s", primary, buttons, buttons == 1 ? "" : "S");
		else if (primary[0])
			snprintf(buf, sizeof(buf), "%s", primary);
		else if (buttons > 0)
			snprintf(buf, sizeof(buf), "%d BUTTON%s", buttons, buttons == 1 ? "" : "S");
		else
			buf[0] = 0;
		out.controls = buf;
		out.players = p2 ? "1-2 PLAYERS" : "1 PLAYER";
		return out;
	}

}  // namespace

namespace fe {

	const char* style_name(int style)
	{
		return (style == STYLE_WHEEL) ? "WHEEL" : (style == STYLE_DECK) ? "DECK" : "CLASSIC";
	}

	int style_from_string(const char* s)
	{
		if (s && aae_stricmp(s, "wheel") == 0) return STYLE_WHEEL;
		if (s && aae_stricmp(s, "deck") == 0)  return STYLE_DECK;
		return STYLE_CLASSIC;
	}

	const char* style_to_string(int style)
	{
		return (style == STYLE_WHEEL) ? "wheel" : (style == STYLE_DECK) ? "deck" : "classic";
	}

	const char* set_name(int set)
	{
		switch (set) {
		case SET_VECTOR:    return "VECTOR ONLY";
		case SET_VECTOR_BW: return "VECTOR + B/W RASTER";
		default:            return "NONE";
		}
	}

	int set_from_string(const char* s)
	{
		if (s && aae_stricmp(s, "vector") == 0)    return SET_VECTOR;
		if (s && aae_stricmp(s, "vector_bw") == 0) return SET_VECTOR_BW;
		return SET_ALL;
	}

	const char* set_to_string(int set)
	{
		switch (set) {
		case SET_VECTOR:    return "vector";
		case SET_VECTOR_BW: return "vector_bw";
		default:            return "none";
		}
	}

	void core_init()
	{
		// Remember where we were, by name, across the rebuild.
		std::string keep;
		if (s_built) {
			if (const GameNode* n = selected()) keep = driver_name(n->gameNum);
		}
		else {
			load_state();
			keep = s_last;
		}

		const auto& reg = aae::AllDrivers();
		s_list.build(reg, keep_driver);
		s_builtSet = config.gui_filter;
		s_builtHideClones = config.gui_hide_clones;
		if (config.gui_filter != SET_ALL || config.gui_hide_clones)
			LOG_INFO("Frontend list: filter %s, clones %s - listing %d of %d drivers",
				set_to_string(config.gui_filter), config.gui_hide_clones ? "hidden" : "shown",
				(int)s_list.size(), (int)reg.size());

		// The frontend is itself a driver; find it so it is never listed.
		s_guiSorted = -1;
		for (int i = 0; i < (int)s_list.size(); ++i)
			if (!strcmp(driver_name(s_list[i].gameNum), "gui")) { s_guiSorted = i; break; }

		// Year, maker and description come from MAME's history.xml when one
		// is configured. It is read in the background, once, for EVERY driver
		// and its parent set -- not just the ones the filter lists now, since
		// the filter can be widened later and the file is not read again.
		{
			std::vector<std::string> names;
			for (int g = 0; g < (int)reg.size(); ++g)
			{
				if (!reg[g]) continue;
				const char* n = driver_name(g);
				if (n[0]) names.push_back(n);
				if (const char* p = driver_parent_archive(reg[g]))
					if (p[0]) names.push_back(p);
			}
			// With no history_path set, look in the "history" folder beside
			// the executable, where the file is expected to be shipped.
			const std::string histPath =
				(config.history_path && config.history_path[0])
					? std::string(config.history_path)
					: getpathM("history", "history.xml");
			fehist::load_async(histPath.c_str(), names);
		}

		s_infoCache.clear();
		// Maker tabs for the new list. Right away when history.xml has been
		// read (returning from a game); otherwise fe::tick does it when the
		// reader finishes.
		s_makersBuilt = false;
		rebuild_makers();
		if (filter_size(s_filter) == 0) s_filter = FILTER_ALL;
		rebuild_order();
		LOG_INFO("Frontend list: %s, %d games shown (%d drivers listed, %d favorites, %d recent)",
			filter_name(), (int)s_order.size(), (int)s_list.size(),
			(int)s_favs.size(), (int)s_recent.size());

		s_cursor = 0;
		s_scroll = 0.0f;
		if (s_keepSelection)
		{
			// Rebuilt because the filter changed: stay on the selected game if
			// it is still listed, else fall back to the last one played.
			if (!select_name(keep)) select_name(s_last);
		}
		else
		{
			// The game just played is the natural place to land; otherwise
			// the last selection.
			if (!select_name(s_last)) select_name(keep);
		}
		s_built = true;
	}

	void tick()
	{
		// FRONTEND FILTER or HIDE CLONES was changed in the menu: rebuild the
		// list behind it, keeping the selection where possible.
		if (s_built && (config.gui_filter != s_builtSet ||
		                config.gui_hide_clones != s_builtHideClones))
		{
			s_keepSelection = true;
			core_init();
			s_keepSelection = false;
		}

		// history.xml has just finished loading: the maker tabs can be made.
		// The list on show does not change (no maker tab could be selected
		// before there were any).
		if (s_built && !s_makersBuilt && fehist::ready())
			rebuild_makers();

		const float target = (float)s_cursor;
		float diff = target - s_scroll;
		// A long jump (letter jump across the list) should not take seconds:
		// start it from a few rows away.
		if (diff > 6.0f)  { s_scroll = target - 6.0f; diff = 6.0f; }
		if (diff < -6.0f) { s_scroll = target + 6.0f; diff = -6.0f; }
		if (std::fabs(diff) < 0.002f) s_scroll = target;
		else                          s_scroll += diff * 0.25f;
	}

	int count() { return (int)s_order.size(); }

	const GameNode* at(long pos)
	{
		if (s_order.empty()) return nullptr;
		return &s_list[(std::size_t)s_order[(std::size_t)wrap_pos(pos)]];
	}

	const GameNode* selected() { return at(s_cursor); }
	long  cursor() { return s_cursor; }
	float scroll() { return s_scroll; }

	void move(int delta)
	{
		if (s_order.empty()) return;
		s_cursor += delta;
		if (const GameNode* n = selected()) s_last = driver_name(n->gameNum);
	}

	void jump_letter(int dir)
	{
		const int n = (int)s_order.size();
		if (n < 2) return;
		const char cur = first_letter(selected());

		long p = s_cursor;
		if (dir > 0)
		{
			for (int i = 0; i < n && first_letter(at(p)) == cur; ++i) ++p;
		}
		else
		{
			// Back out of this letter group, then to the start of the one before.
			for (int i = 0; i < n && first_letter(at(p)) == cur; ++i) --p;
			const char target = first_letter(at(p));
			for (int i = 0; i < n && first_letter(at(p - 1)) == target; ++i) --p;
		}
		s_cursor = p;
		if (const GameNode* g = selected()) s_last = driver_name(g->gameNum);
	}

	void select_game(int gameNum)
	{
		// Keep the unwrapped cursor continuous: move by the shortest way round.
		const int n = (int)s_order.size();
		for (int i = 0; i < n; ++i)
		{
			if (s_list[(std::size_t)s_order[i]].gameNum != gameNum) continue;
			long delta = (long)i - wrap_pos(s_cursor);
			if (delta > n / 2)  delta -= n;
			if (delta < -n / 2) delta += n;
			s_cursor += delta;
			s_scroll = (float)s_cursor;
			s_last = driver_name(gameNum);
			return;
		}
	}

	char selected_letter() { return first_letter(selected()); }

	bool letter_has_games(char c)
	{
		for (int i : s_order)
			if (first_letter(&s_list[(std::size_t)i]) == c) return true;
		return false;
	}

	Filter filter() { return s_filter; }

	const char* filter_name()
	{
		switch (s_filter) {
		case FILTER_FAVORITES: return "FAVORITES";
		case FILTER_RECENT:    return "RECENTLY PLAYED";
		case FILTER_MAKER:     return s_makerSel.c_str();
		default:               return "ALL GAMES";
		}
	}

	int tab_count() { return FILTER_COUNT + (int)s_makers.size(); }

	const char* tab_name(int t)
	{
		switch (t) {
		case FILTER_ALL:       return "ALL GAMES";
		case FILTER_FAVORITES: return "FAVORITES";
		case FILTER_RECENT:    return "RECENT";
		default: break;
		}
		const int m = t - FILTER_COUNT;
		return (m >= 0 && m < (int)s_makers.size()) ? s_makers[m].c_str() : "";
	}

	int tab()
	{
		if (s_filter != FILTER_MAKER) return (int)s_filter;
		const int m = maker_index(s_makerSel);
		return (m < 0) ? 0 : FILTER_COUNT + m;
	}

	bool tab_has_games(int t)
	{
		if (t < 0 || t >= tab_count()) return false;
		if (t < FILTER_COUNT) return filter_size((Filter)t) > 0;
		const int m = t - FILTER_COUNT;
		for (int i = 0; i < (int)s_list.size(); ++i)
			if (i != s_guiSorted && in_maker(i, m)) return true;
		return false;
	}

	void cycle_tab(int dir)
	{
		const int n = tab_count();
		const int cur = tab();
		int t = cur;
		for (int i = 0; i < n; ++i)
		{
			t = (t + (dir > 0 ? 1 : n - 1)) % n;
			if (tab_has_games(t)) break;
		}
		if (t == cur) return;

		const std::string keep = selected() ? driver_name(selected()->gameNum) : "";
		if (t < FILTER_COUNT) {
			s_filter = (Filter)t;
		}
		else {
			s_filter = FILTER_MAKER;
			s_makerSel = s_makers[(std::size_t)(t - FILTER_COUNT)];
		}
		rebuild_order();
		s_cursor = 0;
		s_scroll = 0.0f;
		select_name(keep);      // stay on the same game if the new tab has it
		save_state();
	}

	int index() { return (int)wrap_pos(s_cursor); }

	void cycle_filter()
	{
		const std::string keep = selected() ? driver_name(selected()->gameNum) : "";

		// Next filter that has something in it; ALL always does. From a maker
		// tab (chosen in the DECK style) the cycle starts over at ALL.
		Filter f = (s_filter < FILTER_COUNT) ? s_filter : FILTER_RECENT;
		for (int i = 0; i < FILTER_COUNT; ++i) {
			f = (Filter)((f + 1) % FILTER_COUNT);
			if (f == FILTER_ALL || filter_size(f) > 0) break;
		}
		if (f == s_filter) return;

		s_filter = f;
		rebuild_order();
		s_cursor = 0;
		s_scroll = 0.0f;
		select_name(keep);      // stay on the same game if the new list has it
		save_state();
	}

	void show_all_games()
	{
		if (s_filter == FILTER_ALL) return;

		const std::string keep = selected() ? driver_name(selected()->gameNum) : "";
		s_filter = FILTER_ALL;
		rebuild_order();
		s_cursor = 0;
		s_scroll = 0.0f;
		select_name(keep);      // stay on the same game
		// Not saved: the list another style was showing comes back when the
		// owner switches to it again.
	}

	bool is_favorite(int gameNum) { return contains(s_favs, driver_name(gameNum)); }

	void toggle_favorite(int gameNum)
	{
		const std::string name = driver_name(gameNum);
		if (name.empty()) return;

		auto it = std::find(s_favs.begin(), s_favs.end(), name);
		if (it != s_favs.end()) s_favs.erase(it);
		else                    s_favs.push_back(name);

		// Removing the last favourite while looking at favourites would
		// leave an empty list: fall back to everything.
		if (s_filter == FILTER_FAVORITES)
		{
			const long pos = wrap_pos(s_cursor);
			if (s_favs.empty()) s_filter = FILTER_ALL;
			rebuild_order();
			s_cursor = s_order.empty() ? 0 : (std::min)(pos, (long)s_order.size() - 1);
			s_scroll = (float)s_cursor;
			if (s_filter == FILTER_ALL) select_name(name);
		}
		save_state();
	}

	int play_count(int gameNum)
	{
		auto it = s_counts.find(driver_name(gameNum));
		return (it == s_counts.end()) ? 0 : it->second;
	}

	void note_played(int gameNum)
	{
		const std::string name = driver_name(gameNum);
		if (name.empty()) return;

		s_counts[name] += 1;
		s_last = name;

		auto it = std::find(s_recent.begin(), s_recent.end(), name);
		if (it != s_recent.end()) s_recent.erase(it);
		s_recent.insert(s_recent.begin(), name);
		if ((int)s_recent.size() > kMaxRecent) s_recent.resize(kMaxRecent);

		save_state();
	}

	const char* game_name(int gameNum) { return driver_name(gameNum); }

	const char* game_parent(int gameNum)
	{
		const auto& reg = aae::AllDrivers();
		if (gameNum < 0 || gameNum >= (int)reg.size() || !reg[gameNum]) return nullptr;
		return driver_parent_archive(reg[gameNum]);
	}

	static std::unordered_map<int, GameFiles> s_cache;

	void invalidate_files()
	{
		s_cache.clear();
	}

	const GameFiles& files(int gameNum)
	{
		auto it = s_cache.find(gameNum);
		if (it != s_cache.end()) return it->second;

		namespace fs = std::filesystem;
		GameFiles f;
		const auto& reg = aae::AllDrivers();
		if (gameNum < 0 || gameNum >= (int)reg.size() || !reg[gameNum])
			return s_cache.emplace(gameNum, f).first->second;
		const AAEDriver* d = reg[gameNum];

		// The folder set in aae.ini first, then the default one, as the
		// loaders do.
		static const std::string s_romDir = getpathM("roms", 0);
		static const std::string s_artDir = getpathM("artwork", 0);
		auto in_folders = [](const char* configured, const std::string& fallback, const std::string& rel)
		{
			std::error_code ec;
			if (configured && configured[0] && fs::exists(fs::path(configured) / rel, ec)) return true;
			return fs::exists(fs::path(fallback) / rel, ec);
		};

		const char* name = driver_name(gameNum);
		const char* parent = driver_parent_archive(d);
		f.roms = (name[0] && in_folders(config.exrompath, s_romDir, std::string(name) + ".zip")) ||
		         (parent && parent[0] && in_folders(config.exrompath, s_romDir, std::string(parent) + ".zip"));

		// Layout artwork (a .lay file in <name>.zip or a <name> folder).
		std::string zip, dir;
		if (Layout_FindArtworkSource(d, zip, dir))
			f.artwork = true;

		// Artwork table: any backdrop / overlay / bezel entry whose archive,
		// or loose file under <name>/, is there.
		for (const artworks* a = d->artwork; !f.artwork && a && a->filename; ++a)
		{
			if (a->type != ART_TEX) continue;
			if (a->zipfile && a->zipfile[0] && in_folders(config.exartpath, s_artDir, a->zipfile))
				f.artwork = true;
			else if (name[0] && in_folders(config.exartpath, s_artDir, std::string(name) + "/" + a->filename))
				f.artwork = true;
		}
		return s_cache.emplace(gameNum, f).first->second;
	}

	const GameInfo& info(int gameNum)
	{
		auto it = s_infoCache.find(gameNum);
		if (it == s_infoCache.end())
			it = s_infoCache.emplace(gameNum, derive_info(gameNum)).first;
		return it->second;
	}

}  // namespace fe
