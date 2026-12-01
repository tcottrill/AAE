// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

// Folder picker overlay. See folder_picker.h. Layout is in VF space
// (1024x768, y up). Every input source is edge-detected on its own raw level
// and armed only after it has been seen released since folder_picker_open(),
// so the press that opened the picker never acts inside it. Global key state
// is only read, never cleared.
#include "folder_picker.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "folder_list.h"
#include "aae_mame_driver.h"   // first of the engine headers (pulls in the CPU headers)
#include "colordefs.h"
#include "osdepend.h"
#include "sys_input.h"   // key[], mouse_b, AAEKEY_*
#include "joystick.h"    // joy[], MAX_JOYSTICKS
#include "joy_codes.h"   // joy_info_dir_pressed
#include "inptport.h"    // input_ui_dial_steps
#include "path_helper.h" // getpathM
#include "vector_fonts.h" // last: it defines the VF macro, which cpu_i8085.h also uses as a name

namespace {

// ---- Layout (VF units) ------------------------------------------------------
constexpr float VF_W = 1024.0f;
constexpr float VF_H = 768.0f;
constexpr float MARGIN = 40.0f;
constexpr float TITLE_Y = 716.0f, TITLE_SCALE = 2.2f;
constexpr float PATH_Y = 676.0f,  PATH_SCALE = 1.7f;
constexpr float ZIP_Y = 646.0f,   ZIP_SCALE = 1.5f;
constexpr float RULE_TOP_Y = 624.0f;
constexpr float ROW0_Y = 590.0f, ROW_H = 32.0f, ROW_SCALE = 1.8f;
constexpr int   VISIBLE_ROWS = 14;
constexpr float RULE_BOTTOM_Y = 150.0f;
constexpr float MSG_Y = 124.0f,  MSG_SCALE = 1.8f;
constexpr float HELP_Y = 84.0f,  HELP_SCALE = 1.5f;
constexpr float MARKER_X = 60.0f, TEXT_X = 96.0f;
constexpr float TEXT_MAX_W = VF_W - MARGIN - 20.0f - TEXT_X;   // right edge of the text column

constexpr rgb_t COL_TITLE  = MAKE_RGBA( 80, 255, 255, 255);
constexpr rgb_t COL_HELP   = MAKE_RGBA(150, 150, 150, 255);
constexpr rgb_t COL_ERROR  = MAKE_RGBA(255,  80,  80, 255);

// ---- Timing and input constants ---------------------------------------------
constexpr double REPEAT_DELAY_MS = 400.0;
constexpr double REPEAT_STEP_MS  = 1000.0 / 12.0;   // 12 rows per second
constexpr double MESSAGE_MS      = 2000.0;
constexpr int    PAGE_ROWS       = 13;

#ifdef _WIN32
const char* const ROOTS_ROW_TEXT = "[ CHANGE DRIVE ]";
const char* const HELP_TEXT = "A/ENTER OPEN   B/ESC BACK   X/TAB USE THIS FOLDER   Y/HOME DRIVES";
#else
const char* const ROOTS_ROW_TEXT = "[ OTHER LOCATIONS ]";
const char* const HELP_TEXT = "A/ENTER OPEN   B/ESC BACK   X/TAB USE THIS FOLDER   Y/HOME LOCATIONS";
#endif

double NowMs()
{
	using namespace std::chrono;
	return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

#ifdef _WIN32
constexpr char PATH_SEP = '\\';
#else
constexpr char PATH_SEP = '/';
#endif

// ---- State ------------------------------------------------------------------
enum RowKind { ROW_USE, ROW_ROOTS, ROW_UP, ROW_DIR };
struct RowRec { RowKind kind; int dir; };   // dir: index into s_list.dirs for ROW_DIR

bool s_active = false;
std::string s_title;
std::string s_path;           // "" = the root list
flist::Listing s_list;
std::vector<RowRec> s_rows;
int  s_cursor = 0;
int  s_top = 0;
std::string s_message;
double s_messageUntil = 0.0;
int  s_dialAccum = 0;

// A level-triggered source turned into a one-shot press.
struct Edge
{
	bool prev = false, armed = false;
	void reset() { prev = false; armed = false; }
	bool feed(bool level)
	{
		if (!level) armed = true;
		const bool e = level && !prev && armed;
		prev = level;
		return e;
	}
};

// A held direction: one step on the press, then repeat after a delay.
struct Repeater
{
	bool armed = false, held = false;
	double next = 0.0;
	void reset() { armed = false; held = false; next = 0.0; }
	bool feed(bool level, double now)
	{
		if (!level) { armed = true; held = false; return false; }
		if (!armed) return false;
		if (!held) { held = true; next = now + REPEAT_DELAY_MS; return true; }
		if (now >= next) { next += REPEAT_STEP_MS; if (next < now) next = now + REPEAT_STEP_MS; return true; }
		return false;
	}
};

Repeater s_rUp, s_rDown, s_rPgUp, s_rPgDown;
Edge s_eOpen, s_eBack, s_eUse, s_eRoots, s_eMouseL, s_eMouseR;
Edge s_eLetter[26];

// ---- Helpers ----------------------------------------------------------------
bool KeyDown(int k) { return key[k] != 0; }

JOYSTICK_INFO* MenuPad()
{
	const int mi = osd_menu_joy_index();
	if (mi < 0 || mi >= MAX_JOYSTICKS) return nullptr;
	return &joy[mi];
}

bool PadButton(const JOYSTICK_INFO* p, int b)
{
	return p && p->num_buttons > b && p->button[b].b != 0;
}

char Lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

std::string StripTrailingSep(std::string s)
{
	while (s.size() > 1 && (s.back() == '\\' || s.back() == '/')) s.pop_back();
	return s;
}

bool SameText(const std::string& a, const std::string& b)
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
		if (Lower(a[i]) != Lower(b[i])) return false;
	return true;
}

std::string LeafName(const std::string& path)
{
	const std::string s = StripTrailingSep(path);
	const size_t p = s.find_last_of("\\/");
	return (p == std::string::npos) ? s : s.substr(p + 1);
}

std::string JoinPath(const std::string& dir, const std::string& name)
{
	if (dir.empty()) return name;   // root list: the entry already is a full path
	std::string r = dir;
	if (r.back() != '\\' && r.back() != '/') r += PATH_SEP;
	return r + name;
}

// Shortens s with the folder_list helpers until it fits maxW at this scale.
std::string Fit(const std::string& s, float scale, float maxW, bool keepTail)
{
	if (VF.GetStringPitch(s.c_str(), scale, 0) <= maxW) return s;
	size_t n = s.size() < 100 ? s.size() : 100;
	std::string out = s;
	while (n > 4)
	{
		--n;
		out = keepTail ? flist::fit_left(s, n) : flist::fit_right(s, n);
		if (VF.GetStringPitch(out.c_str(), scale, 0) <= maxW) break;
	}
	return out;
}

void RebuildRows(const std::string& selectName)
{
	s_rows.clear();
	if (!s_path.empty())
	{
		s_rows.push_back({ ROW_USE, 0 });
		s_rows.push_back({ ROW_ROOTS, 0 });   // one press to the drive list from any depth
		s_rows.push_back({ ROW_UP, 0 });
	}
	for (int i = 0; i < (int)s_list.dirs.size(); ++i)
		s_rows.push_back({ ROW_DIR, i });

	s_cursor = 0;
	if (!selectName.empty())
	{
		const std::string want = StripTrailingSep(selectName);
		for (int i = 0; i < (int)s_rows.size(); ++i)
		{
			if (s_rows[i].kind != ROW_DIR) continue;
			if (SameText(StripTrailingSep(s_list.dirs[s_rows[i].dir]), want)) { s_cursor = i; break; }
		}
	}
	s_top = s_cursor - VISIBLE_ROWS / 2;
	if (s_top < 0) s_top = 0;
}

void SetMessage(const char* text)
{
	s_message = text;
	s_messageUntil = NowMs() + MESSAGE_MS;
}

// Lists path once and stores the result. A path that cannot be read shows the root list.
void Enter(const std::string& path, const std::string& selectName)
{
	flist::Listing l = flist::list(path);
	if (!l.ok)
	{
		l.path.clear();
		SetMessage("THAT FOLDER CANNOT BE READ");
	}
	s_list = l;
	s_path = l.path;
	RebuildRows(selectName);
}

void GoUp()
{
	const std::string par = flist::parent(s_path);
	// From a drive root the parent is "" (the root list); land on that drive.
	const std::string sel = par.empty() ? s_path : LeafName(s_path);
	Enter(par, sel);
}

// Straight to the root list (drives on Windows), landing on the drive just left.
void GoToRoots()
{
	if (s_path.empty()) return;
	std::string sel = s_path;
#ifdef _WIN32
	if (sel.size() >= 2 && sel[1] == ':') sel = sel.substr(0, 2) + "\\";
#endif
	Enter(std::string(), sel);
}

// A start folder only counts when it is a full path: the default "roms" /
// "artwork" (relative, inside the AAE folder) is never what the user is after.
bool IsFullPath(const std::string& p)
{
#ifdef _WIN32
	return (p.size() >= 3 && p[1] == ':') || (p.size() >= 2 && p[0] == '\\' && p[1] == '\\');
#else
	return !p.empty() && p[0] == '/';
#endif
}

void MoveCursor(int delta)
{
	const int n = (int)s_rows.size();
	if (n == 0) return;
	s_cursor += delta;
	if (s_cursor < 0) s_cursor = 0;
	if (s_cursor > n - 1) s_cursor = n - 1;
}

void KeepInView()
{
	const int n = (int)s_rows.size();
	if (s_cursor < s_top) s_top = s_cursor;
	if (s_cursor > s_top + VISIBLE_ROWS - 1) s_top = s_cursor - (VISIBLE_ROWS - 1);
	int maxTop = n - VISIBLE_ROWS;
	if (maxTop < 0) maxTop = 0;
	if (s_top > maxTop) s_top = maxTop;
	if (s_top < 0) s_top = 0;
}

// Name used for the letter jump and the display of a row.
std::string RowName(const RowRec& r)
{
	return flist::printable(s_list.dirs[r.dir]);
}

void JumpToLetter(char letter)
{
	const int n = (int)s_rows.size();
	for (int step = 1; step <= n; ++step)
	{
		const int i = (s_cursor + step) % n;
		if (s_rows[i].kind != ROW_DIR) continue;
		const std::string nm = RowName(s_rows[i]);
		if (!nm.empty() && nm[0] == letter) { s_cursor = i; return; }
	}
}

// Returns true when the current folder was accepted.
bool TryChoose(std::string& chosen)
{
	if (!s_path.empty() && flist::usable(s_path))
	{
		chosen = s_path;
		return true;
	}
	SetMessage("THIS FOLDER NAME CANNOT BE USED");
	return false;
}

void Draw(double now)
{
	// Opaque backdrop first (an immediate draw), then deferred vector strokes.
	VF.DrawQuad(VF_W * 0.5f, VF_H * 0.5f, VF_W, VF_H, MAKE_RGBA(0, 0, 0, 255));

	const float L = MARGIN, R = VF_W - MARGIN;
	VF.DrawLine(L, 20.0f, R, 20.0f, RGB_GREY);
	VF.DrawLine(L, VF_H - 20.0f, R, VF_H - 20.0f, RGB_GREY);
	VF.DrawLine(L, 20.0f, L, VF_H - 20.0f, RGB_GREY);
	VF.DrawLine(R, 20.0f, R, VF_H - 20.0f, RGB_GREY);

	const float textLeft = L + 20.0f;
	const float textW = (R - 20.0f) - textLeft;

	VF.Print(textLeft, (int)TITLE_Y, COL_TITLE, TITLE_SCALE, "%s", Fit(s_title, TITLE_SCALE, textW, false).c_str());

	if (s_path.empty())
	{
		VF.Print(textLeft, (int)PATH_Y, RGB_WHITE, PATH_SCALE, "%s", "SELECT A DRIVE OR LOCATION");
	}
	else
	{
		const std::string p = Fit(flist::printable(s_path), PATH_SCALE, textW, true);
		VF.Print(textLeft, (int)PATH_Y, RGB_WHITE, PATH_SCALE, "%s", p.c_str());
		VF.Print(textLeft, (int)ZIP_Y, RGB_SOFTGREEN, ZIP_SCALE, "%d ZIP FILES HERE", s_list.zipCount);
	}

	// Position counter on the right of the zip line.
	if (!s_rows.empty())
	{
		char buf[32];
		snprintf(buf, sizeof(buf), "%d/%d", s_cursor + 1, (int)s_rows.size());
		const float w = VF.GetStringPitch(buf, ZIP_SCALE, 0);
		VF.Print(R - 20.0f - w, (int)ZIP_Y, COL_HELP, ZIP_SCALE, "%s", buf);
	}

	VF.DrawLine(L + 10.0f, RULE_TOP_Y, R - 10.0f, RULE_TOP_Y, RGB_GREY);

	for (int r = 0; r < VISIBLE_ROWS; ++r)
	{
		const int idx = s_top + r;
		if (idx >= (int)s_rows.size()) break;
		const RowRec& rec = s_rows[idx];
		const bool sel = (idx == s_cursor);
		const rgb_t col = sel ? RGB_YELLOW : RGB_WHITE;
		const int y = (int)(ROW0_Y - r * ROW_H);

		std::string text;
		switch (rec.kind)
		{
		case ROW_USE: text = "[ USE THIS FOLDER ]"; break;
		case ROW_ROOTS: text = ROOTS_ROW_TEXT; break;
		case ROW_UP:  text = ".. (UP ONE LEVEL)"; break;
		default:      text = Fit(RowName(rec), ROW_SCALE, TEXT_MAX_W, false); break;
		}
		if (sel) VF.Print(MARKER_X, y, col, ROW_SCALE, "%s", ">");
		VF.Print(TEXT_X, y, col, ROW_SCALE, "%s", text.c_str());
	}

	if (s_rows.empty())
		VF.Print(TEXT_X, (int)ROW0_Y, COL_HELP, ROW_SCALE, "%s", "NO FOLDERS HERE");

	VF.DrawLine(L + 10.0f, RULE_BOTTOM_Y, R - 10.0f, RULE_BOTTOM_Y, RGB_GREY);

	if (!s_message.empty() && now < s_messageUntil)
		VF.PrintCentered((int)MSG_Y, COL_ERROR, MSG_SCALE, s_message.c_str());

	// Shrink the help line if it would not fit (it is fixed text, so this is only a safety net).
	float helpScale = HELP_SCALE;
	while (helpScale > 0.8f && VF.GetStringPitch(HELP_TEXT, helpScale, 0) > (R - L - 20.0f))
		helpScale -= 0.1f;
	VF.PrintCentered((int)HELP_Y, COL_HELP, helpScale, HELP_TEXT);
}

}  // namespace

// ---------------------------------------------------------------------------

void folder_picker_open(const char* title, const std::string& startDir)
{
	s_active = true;
	s_title = flist::printable(title ? title : "");
	s_message.clear();
	s_messageUntil = 0.0;
	s_dialAccum = 0;

	s_rUp.reset(); s_rDown.reset(); s_rPgUp.reset(); s_rPgDown.reset();
	s_eOpen.reset(); s_eBack.reset(); s_eUse.reset(); s_eRoots.reset(); s_eMouseL.reset(); s_eMouseR.reset();
	for (Edge& e : s_eLetter) e.reset();

	// A folder chosen earlier is reopened; otherwise the picker starts in the
	// AAE folder. The drive list is one press away from there (GoToRoots).
	std::string start = startDir;
	if (!IsFullPath(start) || !flist::usable(start))
	{
		start = getpathM(nullptr, nullptr);
		if (!flist::usable(start)) start.clear();
	}
	Enter(start, std::string());
	s_message.clear();   // a bad start folder is not worth a warning
	s_messageUntil = 0.0;
	KeepInView();
}

int folder_picker_active() { return s_active ? 1 : 0; }

PickResult folder_picker_update(std::string& chosen)
{
	if (!s_active) return PickResult::Cancelled;

	const double now = NowMs();
	const JOYSTICK_INFO* pad = MenuPad();

	// ---- Directions -----------------------------------------------------
	// The same sources the menu follows: osd_menu_dir_pressed reads Player 1's
	// left stick, D-pad and hat, and the OSD_KEY_UI_* keys are the ones the
	// user bound for menu navigation (a keyboard-encoder cabinet stick).
	bool padUp    = osd_menu_dir_pressed(OSD_JOY_UP) != 0;
	bool padDown  = osd_menu_dir_pressed(OSD_JOY_DOWN) != 0;
	bool padLeft  = osd_menu_dir_pressed(OSD_JOY_LEFT) != 0;
	bool padRight = osd_menu_dir_pressed(OSD_JOY_RIGHT) != 0;
	// Sideways is ignored while up/down is held: a stick drifts off-axis.
	if (padUp || padDown) padLeft = padRight = false;

	const bool upLevel   = KeyDown(AAEKEY_UP)   || osd_key_pressed(OSD_KEY_UI_UP) != 0   || padUp;
	const bool downLevel = KeyDown(AAEKEY_DOWN) || osd_key_pressed(OSD_KEY_UI_DOWN) != 0 || padDown;
	const bool pgUpLevel   = KeyDown(AAEKEY_PGUP) || KeyDown(AAEKEY_LEFT)  ||
		osd_key_pressed(OSD_KEY_UI_LEFT) != 0  || padLeft;
	const bool pgDownLevel = KeyDown(AAEKEY_PGDN) || KeyDown(AAEKEY_RIGHT) ||
		osd_key_pressed(OSD_KEY_UI_RIGHT) != 0 || padRight;

	int move = 0;
	if (s_rUp.feed(upLevel, now))         move -= 1;
	if (s_rDown.feed(downLevel, now))     move += 1;
	if (s_rPgUp.feed(pgUpLevel, now))     move -= PAGE_ROWS;
	if (s_rPgDown.feed(pgDownLevel, now)) move += PAGE_ROWS;

	// Mouse: relative motion on the same axis the game list uses (the spinner, P1 mouse X,
	// right = down, 24 counts per row), read through the same function.
	move += input_ui_dial_steps(&s_dialAccum);

	if (move != 0) MoveCursor(move);

	// ---- Letters --------------------------------------------------------
	for (int i = 0; i < 26; ++i)
		if (s_eLetter[i].feed(KeyDown(AAEKEY_A + i))) JumpToLetter((char)('A' + i));

	// ---- Buttons --------------------------------------------------------
	const bool openLevel = PadButton(pad, 0) || osd_key_pressed(OSD_KEY_UI_SELECT) != 0 ||
		KeyDown(AAEKEY_ENTER);
	const bool backLevel = PadButton(pad, 1) || osd_key_pressed(OSD_KEY_CANCEL) != 0 ||
		KeyDown(AAEKEY_ESC);
	const bool useLevel  = PadButton(pad, 2) || KeyDown(AAEKEY_TAB);

	const bool openEdge  = s_eOpen.feed(openLevel)  | s_eMouseL.feed((mouse_b & 1) != 0);
	const bool backEdge  = s_eBack.feed(backLevel)  | s_eMouseR.feed((mouse_b & 2) != 0);
	const bool useEdge   = s_eUse.feed(useLevel);
	const bool rootsEdge = s_eRoots.feed(PadButton(pad, 3) || KeyDown(AAEKEY_HOME));

	// ---- Actions (one per frame; back wins, then use, then open) --------
	if (backEdge)
	{
		if (s_path.empty())
		{
			s_active = false;
			return PickResult::Cancelled;
		}
		GoUp();
	}
	else if (rootsEdge)
	{
		GoToRoots();
	}
	else if (useEdge)
	{
		if (TryChoose(chosen))
		{
			s_active = false;
			return PickResult::Chosen;
		}
	}
	else if (openEdge && !s_rows.empty())
	{
		const RowRec rec = s_rows[s_cursor];
		if (rec.kind == ROW_USE)
		{
			if (TryChoose(chosen))
			{
				s_active = false;
				return PickResult::Chosen;
			}
		}
		else if (rec.kind == ROW_ROOTS)
		{
			GoToRoots();
		}
		else if (rec.kind == ROW_UP)
		{
			GoUp();
		}
		else
		{
			Enter(JoinPath(s_path, s_list.dirs[rec.dir]), std::string());
		}
	}

	KeepInView();
	Draw(now);
	return PickResult::Running;
}
