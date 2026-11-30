//============================================================================
// frontend_wheel.cpp - the WHEEL frontend style. See frontend_wheel.h.
//
// Everything is drawn with the vector font and plain lines in the frontend's
// 1024x768 space (y runs upward), so it gets the same glow and persistence
// as a vector game.
//============================================================================

#include "frontend_wheel.h"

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

	// ---- Colours ----
	constexpr rgb_t COL_FRAME = MAKE_RGBA(95, 208, 255, 255);
	constexpr rgb_t COL_HINT  = MAKE_RGBA(255, 215, 95, 255);
	constexpr rgb_t COL_DIM   = MAKE_RGBA(95, 115, 135, 255);
	constexpr rgb_t COL_PINK  = MAKE_RGBA(255, 111, 176, 255);
	constexpr rgb_t COL_WHITE = MAKE_RGBA(255, 255, 255, 255);

	// ---- The rail: names sit on a circle whose centre is off to the right ----
	constexpr float kCx = 1060.0f;
	constexpr float kCy = 396.0f;
	// The rail is 5% taller than it is wide, as it always appeared: video.ini
	// [gui] used to stretch the frontend by that much (see driver_gui.cpp).
	constexpr float kRy = 1.0518f;
	constexpr float kR = 520.0f;
	constexpr float kStep = 0.073f;      // radians between neighbouring names (~38 units)
	constexpr int   kRowsEachSide = 8;
	constexpr float kRightEdge = 1004.0f;
	constexpr float kSelScale = 2.2f;
	constexpr float kRowScale = 1.7f;

	// ---- Detail pane on the left ----
	constexpr float kPaneX = 64.0f;
	constexpr float kPaneW = 430.0f;
	// Rows under the title, top to bottom: headline (year and maker, or the
	// monitor type), two fact lines, the play count. Kept close together so
	// the preview box and the description below it sit as high as they can.
	constexpr int kHeadY  = 533;
	constexpr int kFact1Y = 507;
	constexpr int kFact2Y = 483;
	constexpr int kFact3Y = 458;

	// ---- Letter rail down the left edge ----
	constexpr float kRailX = 18.0f;
	constexpr float kRailTop = 676.0f;
	constexpr float kRailStep = 24.2f;

	rgb_t dim(int level)   // level 0..255, a blue-white that fades with distance
	{
		if (level < 0) level = 0;
		if (level > 255) level = 255;
		return MAKE_RGBA((190 * level) / 255, (215 * level) / 255, (240 * level) / 255, 255);
	}

	// Cut a name to roughly what fits in `width` at `scale`, marking the cut.
	std::string fit(const std::string& s, float width, float scale)
	{
		if (VF.GetStringPitch(s.c_str(), scale, 0) <= width) return s;
		std::string t = s;
		while (t.size() > 3 && VF.GetStringPitch((t + "..").c_str(), scale, 0) > width)
			t.pop_back();
		return t + "..";
	}

	// ---- Description under the preview box ----
	// Starts a clear gap below the preview box's frame (whose bottom edge is
	// at y = 262 for a full-height picture) and runs to just above the bottom
	// of the screen.
	constexpr float kBlurbTop = 215.0f;
	constexpr float kBlurbStep = 21.0f;
	constexpr float kBlurbScale = 1.15f;
	constexpr int   kBlurbLines = 9;      // last line at y = 47

	// Greedy word wrap to `width` at `scale`, measured with the font's real
	// glyph widths. Stops after maxLines, marking the cut with "...".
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
			// Ran out of room with text left over: end the last line with "...".
			std::string& last = lines.back();
			while (last.size() > 4 && VF.GetStringPitch((last + "...").c_str(), scale, 0) > width)
				last.pop_back();
			if (last.size() < 3 || last.compare(last.size() - 3, 3, "...") != 0)
				last += "...";
		}
		return lines;
	}

	void box(float l, float b, float r, float t, rgb_t c)
	{
		VF.DrawLine(l, b, r, b, c);
		VF.DrawLine(r, b, r, t, c);
		VF.DrawLine(r, t, l, t, c);
		VF.DrawLine(l, t, l, b, c);
	}

	// A slowly tumbling octahedron: the stand-in for a per-game preview.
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
			const float k = 2.6f / (2.6f + z);      // mild perspective
			px[i] = cx + x * r * k;
			py[i] = cy + y * r * k;
		}
		for (const auto& e : E)
			VF.DrawLine(px[e[0]], py[e[0]], px[e[1]], py[e[1]], col);
	}

	void draw_rail()
	{
		const long  cur = fe::cursor();
		const float scroll = fe::scroll();
		const long  centre = (long)std::lround(scroll);
		const int   n = fe::count();

		// The rail itself: a faint arc just inside the names.
		{
			// Ends just past the first and last names; 0.6 of a row further and
			// the top end touched the title.
			const float span = kStep * (kRowsEachSide + 0.1f);
			const int segs = 28;
			float lx = 0, ly = 0;
			for (int i = 0; i <= segs; ++i)
			{
				const float a = -span + (2.0f * span * i) / segs;
				const float x = kCx - (kR + 16.0f) * std::cos(a);
				const float y = kCy + (kR + 16.0f) * kRy * std::sin(a);
				if (i > 0) VF.DrawLine(lx, ly, x, y, COL_DIM);
				lx = x; ly = y;
			}
		}

		for (int k = -kRowsEachSide - 1; k <= kRowsEachSide + 1; ++k)
		{
			// A short list must not show the same game twice.
			if (n <= 2 * kRowsEachSide && (k < -(n - 1) / 2 || k > n / 2)) continue;

			const long pos = centre + k;
			const GameNode* g = fe::at(pos);
			if (!g) continue;

			const float d = (float)pos - scroll;            // rows from the centre
			if (std::fabs(d) > kRowsEachSide + 0.5f) continue;

			const float a = d * kStep;
			const float x = kCx - kR * std::cos(a);
			const float y = kCy - kR * kRy * std::sin(a) - 9.0f;  // later names go downward
			const bool  isSel = (pos == cur);
			const int   level = 255 - (int)(std::fabs(d) * 24.0f);

			VF.DrawLine(x - 2.0f, y + 9.0f, x + 14.0f, y + 9.0f, isSel ? COL_HINT : dim(level));

			const float textX = x + 24.0f;
			const float field = kRightEdge - textX;
			if (isSel)
			{
				VF.PrintMarquee(textX, (int)y, field, COL_WHITE, kSelScale, "%s", g->description.c_str());
			}
			else
			{
				VF.Print(textX, (int)y, dim(level), kRowScale, "%s",
					fit(g->description, field, kRowScale).c_str());
			}

			if (fe::is_favorite(g->gameNum))
				VF.Print(x - 26.0f, (int)y, COL_PINK, kRowScale, "*");
		}

		// Bracket marking the selection slot (fixed; the names slide through it).
		{
			const float x = kCx - kR - 12.0f;
			VF.DrawLine(x, kCy - 20.0f, x, kCy + 22.0f, COL_HINT);
			VF.DrawLine(x, kCy - 20.0f, x + 12.0f, kCy - 20.0f, COL_HINT);
			VF.DrawLine(x, kCy + 22.0f, x + 12.0f, kCy + 22.0f, COL_HINT);
		}
	}

	void draw_letter_rail()
	{
		static const char kLetters[] = "#ABCDEFGHIJKLMNOPQRSTUVWXYZ";
		const char cur = fe::selected_letter();
		float y = kRailTop;
		for (int i = 0; kLetters[i]; ++i, y -= kRailStep)
		{
			const char c = kLetters[i];
			const bool here = (c == cur);
			const rgb_t col = here ? COL_HINT : (fe::letter_has_games(c) ? dim(210) : dim(70));
			VF.Print(kRailX, (int)y, col, 1.2f, "%c", c);
			if (here) box(kRailX - 6.0f, y - 5.0f, kRailX + 18.0f, y + 15.0f, COL_HINT);
		}
	}

	void draw_details(const GameNode* g, bool previewShowing)
	{
		static float phase = 0.0f;
		phase += 0.018f;

		// Which list this is, and how big.
		VF.Print(kPaneX, 661, COL_FRAME, 1.4f, "%s   %d", fe::filter_name(), fe::count());

		// Title: full size if it fits, scrolling inside the pane if not.
		VF.PrintMarquee(kPaneX, 582, kPaneW, COL_WHITE, 2.8f, "%s", g->description.c_str());
		VF.DrawLine(kPaneX, 567.0f, kPaneX + kPaneW, 567.0f, COL_HINT);

		const fe::GameInfo& info = fe::info(g->gameNum);

		// Year and maker from history.xml when there is an entry for this
		// game (or its parent set). Without one the monitor type takes the
		// headline, as before.
		const fehist::Entry* hist = fehist::find(fe::game_name(g->gameNum), fe::game_parent(g->gameNum));
		if (hist && (!hist->year.empty() || !hist->maker.empty()))
		{
			const std::string head = hist->year.empty() ? hist->maker
				: (hist->maker.empty() ? hist->year : hist->year + "  " + hist->maker);
			VF.Print(kPaneX, kHeadY, COL_HINT, 1.6f, "%s", fit(head, kPaneW, 1.6f).c_str());
			VF.Print(kPaneX, kFact1Y, dim(230), 1.4f, "%s",
				fit(info.monitor + "   " + info.players, kPaneW, 1.4f).c_str());
		}
		else
		{
			VF.Print(kPaneX, kHeadY, COL_HINT, 1.6f, "%s", info.monitor.c_str());
			VF.Print(kPaneX, kFact1Y, dim(230), 1.4f, "%s", info.players.c_str());
		}
		if (!info.controls.empty())
			VF.Print(kPaneX, kFact2Y, dim(230), 1.4f, "%s", fit(info.controls, kPaneW, 1.4f).c_str());

		// The opening of the game's description, wrapped under the preview.
		// Re-wrapped only when the game (or its entry) changes.
		{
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
				VF.Print(kPaneX, (int)by, dim(170), kBlurbScale, "%s", ln.c_str());
				by -= kBlurbStep;
			}
		}

		const int plays = fe::play_count(g->gameNum);
		if (plays > 0)
			VF.Print(kPaneX, kFact3Y, COL_DIM, 1.3f, "PLAYED %d TIME%s", plays, plays == 1 ? "" : "S");
		else
			VF.Print(kPaneX, kFact3Y, COL_DIM, 1.3f, "NOT PLAYED YET");
		if (fe::is_favorite(g->gameNum))
			VF.Print(kPaneX + 250.0f, kFact3Y, COL_PINK, 1.3f, "* FAVORITE");

		// Preview box: the game's clip is drawn here by the overlay stage
		// when there is one; until then, a tumbling stand-in.
		if (!previewShowing)
		{
			wire_shape(kWheelPreviewCx, kWheelPreviewCy, 78.0f, phase, COL_FRAME);
			wire_shape(kWheelPreviewCx, kWheelPreviewCy, 34.0f, -phase * 1.6f, COL_PINK);
		}

		// Controls, worded for a control panel.
		// Beside the preview box, spread over its height.
		const float hx = kPaneX + 240.0f;
		const float hy = kWheelPreviewCy + 50.0f;
		VF.Print(hx, (int)(hy),          COL_HINT, 1.3f, "BTN1  PLAY");
		VF.Print(hx, (int)(hy - 26.0f),  COL_HINT, 1.3f, "BTN2  NEXT LIST");
		VF.Print(hx, (int)(hy - 52.0f),  COL_HINT, 1.3f, "BTN3  FAVORITE");
		VF.Print(hx, (int)(hy - 78.0f),  COL_HINT, 1.3f, "</>   LETTER");
		VF.Print(hx, (int)(hy - 104.0f), COL_DIM,  1.3f, "HOLD UP/DOWN TO SPIN");
	}

	// Launch flourish: the title swells out of the selection slot inside a
	// widening frame, then the game starts.
	void draw_launch(const GameNode* g, int frame)
	{
		const float t = (float)frame / (float)kWheelLaunchFrames;   // 0..1
		const float scale = 2.2f + t * 2.6f;
		VF.PrintCentered(384, COL_HINT, scale, g->description.c_str());

		const float w = 180.0f + t * 330.0f;
		const float h = 30.0f + t * 110.0f;
		box(512.0f - w, 396.0f - h, 512.0f + w, 396.0f + h, COL_FRAME);
		box(512.0f - w * 0.82f, 396.0f - h * 0.82f, 512.0f + w * 0.82f, 396.0f + h * 0.82f, COL_PINK);
	}

}  // namespace

void wheel_draw(int launchFrame, bool previewShowing)
{
	const GameNode* g = fe::selected();
	if (!g)
	{
		VF.PrintCentered(384, COL_HINT, 2.2f, "NO GAMES IN THIS LIST");
		VF.PrintCentered(340, COL_DIM, 1.4f, "BTN2  NEXT LIST");
		return;
	}

	if (launchFrame >= 0)
	{
		draw_launch(g, launchFrame);
		return;
	}

	draw_letter_rail();
	draw_details(g, previewShowing);
	draw_rail();
}
