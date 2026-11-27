//============================================================================
// frontend_deck.cpp - the DECK frontend style. See frontend_deck.h.
//
// Everything is drawn with the vector font and plain lines in the frontend's
// 1024x768 space (y runs upward). The panel's dark backing is a filled quad;
// quads are drawn before every stroke, so it sits behind all the text and
// lines here and in front of the starfield.
//============================================================================

#include "frontend_deck.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "frontend_core.h"
#include "frontend_history.h"
#include "game_list.h"
#include "vector_fonts.h"
#include "colordefs.h"

namespace {

	// ---- Colours (the same set as the WHEEL style) ----
	constexpr rgb_t COL_FRAME = MAKE_RGBA(95, 208, 255, 255);
	constexpr rgb_t COL_HINT  = MAKE_RGBA(255, 215, 95, 255);
	constexpr rgb_t COL_DIM   = MAKE_RGBA(95, 115, 135, 255);
	constexpr rgb_t COL_PINK  = MAKE_RGBA(255, 111, 176, 255);
	constexpr rgb_t COL_WHITE = MAKE_RGBA(255, 255, 255, 255);
	constexpr rgb_t COL_TEXT  = MAKE_RGBA(190, 215, 240, 255);
	constexpr rgb_t COL_SOFT  = MAKE_RGBA(126, 143, 160, 255);
	constexpr rgb_t COL_GOOD  = MAKE_RGBA(123, 224, 138, 255);
	constexpr rgb_t COL_BAD   = MAKE_RGBA(255, 120, 100, 255);
	constexpr rgb_t COL_BACK  = MAKE_RGBA(3, 6, 12, 228);

	// ---- The panel ----
	constexpr float kL = 20.0f, kR = 1004.0f, kB = 24.0f, kT = 744.0f;
	constexpr float kTabLineY = 684.0f;     // rule under the tabs
	constexpr float kFootLineY = 62.0f;     // rule above the hints
	constexpr float kSplitX = 470.0f;       // list | details

	// ---- Tabs ----
	constexpr int   kTabY = 704;
	constexpr float kTabScale = 1.35f;
	constexpr float kTabGap = 26.0f;

	// ---- List ----
	constexpr int   kRows = 15;
	constexpr int   kRowTopY = 646;         // baseline of the first row
	constexpr int   kRowStep = 38;
	constexpr float kRowScale = 1.6f;
	constexpr float kRowX = 48.0f;
	constexpr float kStarX = 424.0f;
	constexpr float kBarX = 456.0f;         // scrollbar

	// ---- Details ----
	constexpr float kPaneX = 492.0f;
	constexpr float kPaneW = 490.0f;
	// The title's letters stand about 33 units above kTitleY at its scale, and
	// the preview frame's bottom edge is at y = 450 for a full-height picture
	// (frontend_deck.h), so the title starts well clear of it.
	constexpr int   kTitleY = 394;
	constexpr int   kHeadY  = 354;
	constexpr int   kFact1Y = 330;
	constexpr int   kFact2Y = 308;
	constexpr int   kFact3Y = 286;
	constexpr int   kFact4Y = 264;
	constexpr float kBlurbTop = 232.0f;
	constexpr float kBlurbStep = 20.0f;
	constexpr float kBlurbScale = 1.15f;
	constexpr int   kBlurbLines = 8;        // last line at y = 92

	void box(float l, float b, float r, float t, rgb_t c)
	{
		VF.DrawLine(l, b, r, b, c);
		VF.DrawLine(r, b, r, t, c);
		VF.DrawLine(r, t, l, t, c);
		VF.DrawLine(l, t, l, b, c);
	}

	// Cut text to roughly what fits in `width` at `scale`, marking the cut.
	std::string fit(const std::string& s, float width, float scale)
	{
		if (VF.GetStringPitch(s.c_str(), scale, 0) <= width) return s;
		std::string t = s;
		while (t.size() > 3 && VF.GetStringPitch((t + "..").c_str(), scale, 0) > width)
			t.pop_back();
		return t + "..";
	}

	// Greedy word wrap to `width` at `scale`, with the font's real glyph
	// widths. Stops after maxLines, marking the cut with "...".
	std::vector<std::string> wrap(const std::string& text, float width, float scale, int maxLines)
	{
		std::vector<std::string> lines;
		std::string cur;
		size_t i = 0;
		while (i < text.size())
		{
			const size_t sp = text.find(' ', i);
			const std::string word = (sp == std::string::npos) ? text.substr(i) : text.substr(i, sp - i);
			i = (sp == std::string::npos) ? text.size() : sp + 1;
			if (word.empty()) continue;

			const std::string trial = cur.empty() ? word : cur + " " + word;
			if (!cur.empty() && VF.GetStringPitch(trial.c_str(), scale, 0) > width)
			{
				lines.push_back(cur);
				cur = word;
				if ((int)lines.size() == maxLines) break;
			}
			else
			{
				cur = trial;
			}
		}
		if ((int)lines.size() < maxLines)
		{
			if (!cur.empty()) lines.push_back(cur);
		}
		else if (!lines.empty())
		{
			std::string& last = lines.back();
			while (last.size() > 4 && VF.GetStringPitch((last + "...").c_str(), scale, 0) > width)
				last.pop_back();
			if (last.size() < 3 || last.compare(last.size() - 3, 3, "...") != 0)
				last += "...";
		}
		return lines;
	}

	// A slowly tumbling octahedron: shown in the preview box until the
	// game's clip or snapshot is up, and for games that have neither.
	void wire_shape(float cx, float cy, float r, float phase, rgb_t col)
	{
		static const float V[6][3] = { {1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1} };
		static const int E[12][2] = { {0,2},{0,3},{0,4},{0,5},{1,2},{1,3},{1,4},{1,5},{2,4},{2,5},{3,4},{3,5} };
		const float a = phase, b = phase * 0.65f;
		float px[6], py[6];
		for (int i = 0; i < 6; ++i)
		{
			const float x = V[i][0] * std::cos(a) - V[i][2] * std::sin(a);
			float z = V[i][0] * std::sin(a) + V[i][2] * std::cos(a);
			const float y = V[i][1] * std::cos(b) - z * std::sin(b);
			z = V[i][1] * std::sin(b) + z * std::cos(b);
			const float k = 2.6f / (2.6f + z);
			px[i] = cx + x * r * k;
			py[i] = cy + y * r * k;
		}
		for (const auto& e : E)
			VF.DrawLine(px[e[0]], py[e[0]], px[e[1]], py[e[1]], col);
	}

	void draw_frame()
	{
		VF.DrawQuad((kL + kR) * 0.5f, (kB + kT) * 0.5f, kR - kL, kT - kB, COL_BACK);
		box(kL, kB, kR, kT, COL_FRAME);
		VF.DrawLine(kL, kTabLineY, kR, kTabLineY, COL_FRAME);
		VF.DrawLine(kL, kFootLineY, kR, kFootLineY, COL_FRAME);
		VF.DrawLine(kSplitX, kFootLineY, kSplitX, kTabLineY, COL_FRAME);
	}

	void draw_tabs()
	{
		const int n = fe::tab_count();
		const int cur = fe::tab();
		float x = kL + 22.0f;
		for (int i = 0; i < n; ++i)
		{
			const char* name = fe::tab_name(i);
			const float w = VF.GetStringPitch(name, kTabScale, 0);
			if (x + w > kR - 16.0f) break;          // out of room: later tabs are not shown

			const bool on = (i == cur);
			const rgb_t col = on ? COL_HINT : (fe::tab_has_games(i) ? COL_TEXT : COL_DIM);
			VF.Print(x, kTabY, col, kTabScale, "%s", name);
			if (on)
			{
				VF.DrawLine(x - 2.0f, kTabY - 6.0f, x + w + 2.0f, kTabY - 6.0f, COL_HINT);
				VF.DrawLine(x - 2.0f, kTabY - 10.0f, x + w + 2.0f, kTabY - 10.0f, COL_HINT);
			}
			x += w + kTabGap;
		}
	}

	void draw_list()
	{
		const int n = fe::count();
		const int sel = fe::index();

		// The window of rows on show: the selection sits in the middle while
		// there is list on both sides of it.
		int top = sel - kRows / 2;
		if (top > n - kRows) top = n - kRows;
		if (top < 0) top = 0;

		const float field = kStarX - kRowX - 14.0f;
		for (int r = 0; r < kRows && top + r < n; ++r)
		{
			const int i = top + r;
			const GameNode* g = fe::at(fe::cursor() + (i - sel));
			if (!g) continue;
			const int y = kRowTopY - r * kRowStep;

			if (i == sel)
			{
				box(kRowX - 14.0f, (float)y - 9.0f, kStarX + 22.0f, (float)y + 25.0f, COL_FRAME);
				VF.PrintMarquee(kRowX, y, field, COL_WHITE, kRowScale, "%s", g->description.c_str());
			}
			else
			{
				VF.Print(kRowX, y, COL_TEXT, kRowScale, "%s", fit(g->description, field, kRowScale).c_str());
			}
			if (fe::is_favorite(g->gameNum))
				VF.Print(kStarX, y, COL_PINK, kRowScale, "*");
		}

		// Scrollbar, only when the list is longer than the window.
		if (n > kRows)
		{
			const float barTop = (float)kRowTopY + 24.0f;
			const float barBot = (float)(kRowTopY - (kRows - 1) * kRowStep) - 8.0f;
			const float len = barTop - barBot;
			VF.DrawLine(kBarX, barBot, kBarX, barTop, COL_DIM);

			const float h = len * (float)kRows / (float)n;
			const float o = len * (float)top / (float)n;
			for (float dx = -1.5f; dx <= 1.5f; dx += 1.5f)      // a thicker stroke
				VF.DrawLine(kBarX + dx, barTop - o - h, kBarX + dx, barTop - o, COL_FRAME);
		}
	}

	void draw_details(const GameNode* g, bool previewShowing)
	{
		static float phase = 0.0f;
		phase += 0.018f;

		// Preview box: the clip or snapshot is drawn here by the overlay
		// stage; until then, and for a game with neither, the stand-in.
		if (!previewShowing)
		{
			box(kDeckPreviewCx - kDeckPreviewW * 0.5f, kDeckPreviewCy - kDeckPreviewH * 0.5f,
				kDeckPreviewCx + kDeckPreviewW * 0.5f, kDeckPreviewCy + kDeckPreviewH * 0.5f, COL_DIM);
			wire_shape(kDeckPreviewCx, kDeckPreviewCy, 84.0f, phase, COL_FRAME);
			wire_shape(kDeckPreviewCx, kDeckPreviewCy, 36.0f, -phase * 1.6f, COL_PINK);
		}

		VF.PrintMarquee(kPaneX, kTitleY, kPaneW, COL_WHITE, 2.3f, "%s", g->description.c_str());
		VF.DrawLine(kPaneX, (float)kTitleY - 12.0f, kPaneX + kPaneW, (float)kTitleY - 12.0f, COL_HINT);

		const fe::GameInfo& info = fe::info(g->gameNum);
		const fehist::Entry* hist = fehist::find(fe::game_name(g->gameNum), fe::game_parent(g->gameNum));

		// Year and maker from history.xml when it has the game; otherwise the
		// monitor type takes the headline.
		if (hist && (!hist->year.empty() || !hist->maker.empty()))
		{
			const std::string head = hist->year.empty() ? hist->maker
				: (hist->maker.empty() ? hist->year : hist->year + "  " + hist->maker);
			VF.Print(kPaneX, kHeadY, COL_HINT, 1.5f, "%s", fit(head, kPaneW, 1.5f).c_str());
			VF.Print(kPaneX, kFact1Y, COL_TEXT, 1.3f, "%s",
				fit(info.monitor + "   " + info.players, kPaneW, 1.3f).c_str());
		}
		else
		{
			VF.Print(kPaneX, kHeadY, COL_HINT, 1.5f, "%s", info.monitor.c_str());
			VF.Print(kPaneX, kFact1Y, COL_TEXT, 1.3f, "%s", info.players.c_str());
		}
		if (!info.controls.empty())
			VF.Print(kPaneX, kFact2Y, COL_TEXT, 1.3f, "%s", fit(info.controls, kPaneW, 1.3f).c_str());

		const int plays = fe::play_count(g->gameNum);
		if (plays > 0)
			VF.Print(kPaneX, kFact3Y, COL_SOFT, 1.3f, "PLAYED %d TIME%s", plays, plays == 1 ? "" : "S");
		else
			VF.Print(kPaneX, kFact3Y, COL_SOFT, 1.3f, "NOT PLAYED YET");
		if (fe::is_favorite(g->gameNum))
			VF.Print(kPaneX + 250.0f, kFact3Y, COL_PINK, 1.3f, "* FAVOURITE");

		const fe::GameFiles& f = fe::files(g->gameNum);
		VF.Print(kPaneX, kFact4Y, f.roms ? COL_GOOD : COL_BAD, 1.3f, f.roms ? "ROMS OK" : "ROMS MISSING");
		VF.Print(kPaneX + 250.0f, kFact4Y, f.artwork ? COL_GOOD : COL_SOFT, 1.3f,
			f.artwork ? "ARTWORK OK" : "NO ARTWORK");

		// The opening of the game's description, re-wrapped only when the
		// game (or its entry) changes.
		static int s_wrapGame = -2;
		static const fehist::Entry* s_wrapEntry = nullptr;
		static std::vector<std::string> s_lines;
		if (g->gameNum != s_wrapGame || hist != s_wrapEntry)
		{
			s_wrapGame = g->gameNum;
			s_wrapEntry = hist;
			s_lines = hist ? wrap(hist->blurb, kPaneW, kBlurbScale, kBlurbLines)
			               : std::vector<std::string>();
		}
		float by = kBlurbTop;
		for (const std::string& ln : s_lines)
		{
			VF.Print(kPaneX, (int)by, COL_SOFT, kBlurbScale, "%s", ln.c_str());
			by -= kBlurbStep;
		}
	}

	void draw_footer()
	{
		VF.Print(kL + 22.0f, 36, COL_HINT, 1.25f,
			"BTN1 PLAY   BTN2 NEXT TAB   BTN3 FAVOURITE   </> LETTER");

		char pos[32];
		snprintf(pos, sizeof(pos), "%d/%d", fe::count() ? fe::index() + 1 : 0, fe::count());
		VF.Print(kR - 22.0f - VF.GetStringPitch(pos, 1.25f, 0), 36, COL_HINT, 1.25f, "%s", pos);
	}

}  // namespace

void deck_draw(bool previewShowing)
{
	draw_frame();
	draw_tabs();
	draw_footer();

	const GameNode* g = fe::selected();
	if (!g)
	{
		VF.Print(kRowX, kRowTopY, COL_DIM, kRowScale, "NO GAMES IN THIS LIST");
		return;
	}

	draw_list();
	draw_details(g, previewShowing);
}
