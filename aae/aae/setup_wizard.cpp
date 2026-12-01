// -----------------------------------------------------------------------------
// This file is part of the AAE (Another Arcade Emulator) project.
//
// Copyright (C) 2025-2026 Tim Cottrill
//
// This code is released under the GNU General Public License v3.0
// or (at your option) any later version. See the accompanying
// source files and license text for full details.
// -----------------------------------------------------------------------------

// Quick Setup walkthrough overlay. See setup_wizard.h. Layout is in VF space
// (1024x768, y up). Every input source is edge-detected on its own raw level
// and armed only after it has been seen released since the step appeared (and
// re-armed on every step change, including the return from the folder picker),
// so one press never answers two screens. Global key state is only read, never
// cleared.
#include "setup_wizard.h"

#include <cstdlib>
#include <string>
#include <vector>

#include "setup_flow.h"
#include "folder_picker.h"
#include "folder_list.h"
#include "aae_mame_driver.h"   // first of the engine headers (pulls in the CPU headers)
#include "colordefs.h"
#include "osdepend.h"
#include "sys_input.h"    // key[], mouse_b, AAEKEY_*
#include "joystick.h"     // joy[], MAX_JOYSTICKS
#include "inptport.h"     // input_ui_dial_steps
#include "path_helper.h"  // getpathM
#include "config.h"
#include "menu.h"         // menu_draw_panel, ui_any_input_down, first_run_notice_active, get_menu_status
#include "aae_emulator.h" // emulator_is_gui_active, get_exit_confirm_status
#include "controller_help.h"
#include "sys_log.h"
#include "vector_fonts.h" // last: it defines the VF macro, which cpu_i8085.h also uses as a name

namespace {

// ---- Layout (same look as the first-run notice) -----------------------------
constexpr float SCALE      = 2.0f;
constexpr float LINE_H     = 30.0f;
constexpr float TEXT_W     = 720.0f;   // wrap width in VF units
constexpr float PAD_X      = 40.0f;
constexpr float PAD_TOP    = 34.0f;
constexpr float PAD_BOTTOM = 22.0f;
constexpr float CENTER_X   = 512.0f;
constexpr float CENTER_Y   = 384.0f;
constexpr float CHOICE_DX  = 150.0f;   // YES / SKIP centers sit this far left / right of center

// ---- State ------------------------------------------------------------------
sflow::Flow  s_flow;
sflow::Step  s_lastStep = sflow::Step::Closed;
int          s_choice   = 0;      // 0 = YES, 1 = SKIP
int          s_dialAccum = 0;

// A level-triggered source turned into a one-shot press, armed once released.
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

Edge s_eLeft, s_eRight, s_eUp, s_eDown, s_eOk, s_eBack, s_eMouseL, s_eMouseR;
bool s_anyArmed = false;   // "PRESS ANY BUTTON" screens: set once nothing is held

enum class LineKind { Center, Left, Blank, Choices };
struct Line
{
	std::string text;
	int col;
	LineKind kind;
};
std::vector<Line> s_lines;   // built once per step (summary and note screens)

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

// MSVC deprecates getenv in favour of _dupenv_s and this project builds with
// C4996 as an error. Same pragma idiom as path_helper.cpp.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
std::string EnvValue(const char* name)
{
	const char* v = std::getenv(name);
	return (v && v[0]) ? std::string(v) : std::string();
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

bool RunningInFlatpak() { return !EnvValue("FLATPAK_ID").empty(); }

// Shortens s with the folder_list helpers until it fits maxW at this scale.
std::string Fit(const std::string& s, float scale, float maxW)
{
	if (VF.GetStringPitch(s.c_str(), scale, 0) <= maxW) return s;
	size_t n = s.size() < 100 ? s.size() : 100;
	std::string out = s;
	while (n > 4)
	{
		--n;
		out = flist::fit_left(s, n);
		if (VF.GetStringPitch(out.c_str(), scale, 0) <= maxW) break;
	}
	return out;
}

// "LABEL: path", the path shortened from the left so the tail stays visible.
std::string LabelledPath(const char* label, const std::string& path)
{
	const std::string prefix = std::string(label) + ": ";
	const float prefixW = VF.GetStringPitch(prefix.c_str(), SCALE, 0);
	return prefix + Fit(flist::printable(path), SCALE, TEXT_W - prefixW);
}

// Greedy word wrap measured with the real proportional glyph widths.
void WrapInto(const std::string& src, std::vector<Line>& out, int col)
{
	std::string cur;
	size_t i = 0;
	while (i < src.size())
	{
		const size_t sp = src.find(' ', i);
		const std::string word = (sp == std::string::npos) ? src.substr(i) : src.substr(i, sp - i);
		i = (sp == std::string::npos) ? src.size() : sp + 1;
		if (word.empty()) continue;

		const std::string trial = cur.empty() ? word : cur + " " + word;
		if (!cur.empty() && VF.GetStringPitch(trial.c_str(), SCALE, 0) > TEXT_W)
		{
			out.push_back({ cur, col, LineKind::Left });
			cur = word;
		}
		else
		{
			cur = trial;
		}
	}
	if (!cur.empty()) out.push_back({ cur, col, LineKind::Left });
}

std::string RomsFolderShown()
{
	if (RunningInFlatpak())
	{
		const std::string home = EnvValue("HOME");
		return (home.empty() ? std::string("~") : home) + "/AAE/roms";
	}
	return getpathM("roms", 0);
}

std::string ArtFolderShown()
{
	if (RunningInFlatpak())
	{
		const std::string home = EnvValue("HOME");
		return (home.empty() ? std::string("~") : home) + "/AAE/artwork";
	}
	return getpathM("artwork", 0);
}

void BuildLines()
{
	using sflow::Step;
	s_lines.clear();
	const int prompt = RGB_YELLOW;

	switch (s_flow.step)
	{
	case Step::SkipNote:
		WrapInto("YOU CAN RUN QUICK SETUP ANY TIME FROM THE QUICK MENU", s_lines, RGB_WHITE);
		s_lines.push_back({ "", RGB_WHITE, LineKind::Blank });
		s_lines.push_back({ "PRESS ANY BUTTON", prompt, LineKind::Center });
		break;

	case Step::Summary:
		if (sflow::both_skipped(s_flow) || s_flow.flatpak)
		{
			WrapInto("PLEASE COPY ANY ARTWORK YOU WANT TO USE TO THE ARTWORK FOLDER AND ALL ROMS TO THE ROMS FOLDER",
				s_lines, RGB_WHITE);
			s_lines.push_back({ "", RGB_WHITE, LineKind::Blank });
			s_lines.push_back({ LabelledPath("ROMS", RomsFolderShown()), RGB_WHITE, LineKind::Left });
			s_lines.push_back({ LabelledPath("ARTWORK", ArtFolderShown()), RGB_WHITE, LineKind::Left });
		}
		else
		{
			if (!s_flow.romDir.empty())
				s_lines.push_back({ LabelledPath("ROM FOLDER", s_flow.romDir), RGB_WHITE, LineKind::Left });
			if (!s_flow.artDir.empty())
				s_lines.push_back({ LabelledPath("ARTWORK FOLDER", s_flow.artDir), RGB_WHITE, LineKind::Left });
		}
		s_lines.push_back({ "", RGB_WHITE, LineKind::Blank });
		s_lines.push_back({ "PRESS ANY BUTTON", prompt, LineKind::Center });
		break;

	case Step::AskRun:
		s_lines.push_back({ "RUN QUICK SETUP?", RGB_WHITE, LineKind::Center });
		s_lines.push_back({ "", RGB_WHITE, LineKind::Blank });
		s_lines.push_back({ "", prompt, LineKind::Choices });
		break;
	case Step::AskRoms:
		s_lines.push_back({ "ADD YOUR MAME ROM FOLDER?", RGB_WHITE, LineKind::Center });
		s_lines.push_back({ "", RGB_WHITE, LineKind::Blank });
		s_lines.push_back({ "", prompt, LineKind::Choices });
		break;
	case Step::AskArt:
		s_lines.push_back({ "ADD YOUR MAME ARTWORK FOLDER?", RGB_WHITE, LineKind::Center });
		s_lines.push_back({ "", RGB_WHITE, LineKind::Blank });
		s_lines.push_back({ "", prompt, LineKind::Choices });
		break;
	default:
		break;
	}
}

void ResetInput()
{
	s_eLeft.reset(); s_eRight.reset(); s_eUp.reset(); s_eDown.reset();
	s_eOk.reset(); s_eBack.reset(); s_eMouseL.reset(); s_eMouseR.reset();
	s_anyArmed = false;
	s_choice = 0;
	s_dialAccum = 0;
}

// Runs whenever the step may have changed: re-arms input, starts the picker,
// builds the screen text.
void SyncStep()
{
	if (s_flow.step == s_lastStep) return;
	s_lastStep = s_flow.step;
	ResetInput();

	switch (s_flow.step)
	{
	case sflow::Step::PickRoms:
		folder_picker_open("SELECT YOUR MAME ROM FOLDER", config.exrompath ? config.exrompath : "");
		break;
	case sflow::Step::PickArt:
		folder_picker_open("SELECT YOUR MAME ARTWORK FOLDER", config.exartpath ? config.exartpath : "");
		break;
	default:
		BuildLines();
		break;
	}
}

// The first question answered either way: remember it, so a crash or a kill
// mid-walkthrough does not bring it back on every start.
void NoteAnswered()
{
	if (!s_flow.answered || config.quick_setup_shown) return;
	config.quick_setup_shown = 1;
	my_set_config_int("main", "quick_setup_shown", 1, 0);   // path 0 = aae.ini
}

void Feed(sflow::Event e, const std::string& picked = std::string())
{
	sflow::feed(s_flow, e, picked);
	NoteAnswered();
	SyncStep();
}

void Draw()
{
	// Opaque backdrop first (an immediate draw), then the panel and its text.
	VF.DrawQuad(512.0f, 384.0f, 1024.0f, 768.0f, MAKE_RGBA(0, 0, 0, 255));

	const int n = (int)s_lines.size();
	if (n == 0) return;

	const float blockH = (n - 1) * LINE_H;
	const float firstY = CENTER_Y + ((blockH + PAD_BOTTOM - PAD_TOP) * 0.5f);
	const float panelTop = firstY + PAD_TOP;
	const float panelBottom = firstY - blockH - PAD_BOTTOM;
	const float panelW = TEXT_W + (PAD_X * 2.0f);
	const float textLeftX = CENTER_X - (TEXT_W * 0.5f);

	menu_draw_panel(CENTER_X - panelW * 0.5f, panelBottom, CENTER_X + panelW * 0.5f, panelTop);

	float y = firstY;
	for (const Line& l : s_lines)
	{
		switch (l.kind)
		{
		case LineKind::Left:
			VF.Print(textLeftX, (int)y, l.col, SCALE, "%s", l.text.c_str());
			break;
		case LineKind::Center:
			VF.PrintCentered((int)y, l.col, SCALE, l.text.c_str());
			break;
		case LineKind::Choices:
		{
			const char* names[2] = { "YES", "SKIP" };
			for (int i = 0; i < 2; ++i)
			{
				const float cx = CENTER_X + (i == 0 ? -CHOICE_DX : CHOICE_DX);
				const float w = VF.GetStringPitch(names[i], SCALE, 0);
				const bool sel = (i == s_choice);
				const rgb_t col = sel ? RGB_YELLOW : RGB_GREY;
				VF.Print(cx - w * 0.5f, (int)y, col, SCALE, "%s", names[i]);
				if (sel)
				{
					const float bw = VF.GetStringPitch("[", SCALE, 0);
					VF.Print(cx - w * 0.5f - bw - 12.0f, (int)y, col, SCALE, "%s", "[");
					VF.Print(cx + w * 0.5f + 12.0f, (int)y, col, SCALE, "%s", "]");
				}
			}
			break;
		}
		case LineKind::Blank:
		default:
			break;
		}
		y -= LINE_H;
	}
}

// Question panel input. Returns after at most one answer.
void UpdateQuestion()
{
	const JOYSTICK_INFO* pad = MenuPad();

	const bool padUp    = osd_menu_dir_pressed(OSD_JOY_UP) != 0;
	const bool padDown  = osd_menu_dir_pressed(OSD_JOY_DOWN) != 0;
	const bool padLeft  = osd_menu_dir_pressed(OSD_JOY_LEFT) != 0;
	const bool padRight = osd_menu_dir_pressed(OSD_JOY_RIGHT) != 0;

	const bool leftLevel  = KeyDown(AAEKEY_LEFT)  || osd_key_pressed(OSD_KEY_UI_LEFT) != 0  || padLeft;
	const bool rightLevel = KeyDown(AAEKEY_RIGHT) || osd_key_pressed(OSD_KEY_UI_RIGHT) != 0 || padRight;
	const bool upLevel    = KeyDown(AAEKEY_UP)    || osd_key_pressed(OSD_KEY_UI_UP) != 0    || padUp;
	const bool downLevel  = KeyDown(AAEKEY_DOWN)  || osd_key_pressed(OSD_KEY_UI_DOWN) != 0  || padDown;

	const bool okLevel = PadButton(pad, 0) || osd_key_pressed(OSD_KEY_UI_SELECT) != 0 || KeyDown(AAEKEY_ENTER);
	const bool backLevel = PadButton(pad, 1) || osd_key_pressed(OSD_KEY_CANCEL) != 0 || KeyDown(AAEKEY_ESC);

	// Every edge is fed every frame so each tracks its own raw level.
	const bool prevEdge = s_eLeft.feed(leftLevel) | s_eUp.feed(upLevel);
	const bool nextEdge = s_eRight.feed(rightLevel) | s_eDown.feed(downLevel);
	const bool okEdge   = s_eOk.feed(okLevel) | s_eMouseL.feed((mouse_b & 1) != 0);
	const bool backEdge = s_eBack.feed(backLevel) | s_eMouseR.feed((mouse_b & 2) != 0);

	// The spinner (Player 1 mouse X) toggles between the two choices.
	if (input_ui_dial_steps(&s_dialAccum) != 0) s_choice = 1 - s_choice;

	if (prevEdge) s_choice = 0;
	if (nextEdge) s_choice = 1;

	if (backEdge)
		Feed(sflow::Event::Back);
	else if (okEdge)
		Feed(s_choice == 0 ? sflow::Event::Yes : sflow::Event::Skip);
}

// "PRESS ANY BUTTON" screens: any key, pad button or mouse button, once nothing
// has been held since the screen appeared.
void UpdateAnyButton()
{
	const bool anyDown = ui_any_input_down() != 0 || (mouse_b & 3) != 0;
	if (!s_anyArmed)
	{
		if (!anyDown) s_anyArmed = true;
		return;
	}
	if (!anyDown) return;

	if (s_flow.step == sflow::Step::Summary)
	{
		const std::string& rom = s_flow.romDir;
		const std::string& art = s_flow.artDir;
		if (!rom.empty() || !art.empty())
			config_set_ext_paths(rom.empty() ? nullptr : rom.c_str(), art.empty() ? nullptr : art.c_str());
		LOG_INFO("Quick setup finished: roms=%s artwork=%s",
			rom.empty() ? "(unchanged)" : rom.c_str(), art.empty() ? "(unchanged)" : art.c_str());
	}
	Feed(sflow::Event::AnyButton);
}

}  // namespace

// ---------------------------------------------------------------------------

int setup_wizard_active() { return s_flow.step != sflow::Step::Closed ? 1 : 0; }

void setup_wizard_open(bool fromMenu)
{
	sflow::open(s_flow, fromMenu, RunningInFlatpak());
	s_lastStep = sflow::Step::Closed;   // force SyncStep to see the new step
	NoteAnswered();
	SyncStep();
}

void do_the_setup_wizard()
{
	using sflow::Step;

	if (s_flow.step == Step::Closed)
	{
		// While closed this is the whole per-frame cost: the shown flag first.
		if (config.quick_setup_shown || first_run_notice_active() || controller_help_active() ||
			!emulator_is_gui_active() || get_menu_status() || get_exit_confirm_status())
			return;
		setup_wizard_open(false);
	}

	// The game list went away (a game started): drop the walkthrough, apply nothing.
	if (!emulator_is_gui_active())
	{
		s_flow.step = Step::Closed;
		s_lastStep = Step::Closed;
		return;
	}

	switch (s_flow.step)
	{
	case Step::AskRun:
	case Step::AskRoms:
	case Step::AskArt:
		UpdateQuestion();
		break;
	case Step::SkipNote:
	case Step::Summary:
		UpdateAnyButton();
		break;
	default:
		break;
	}

	// Checked after the input above so a question answered YES shows the picker
	// on the same frame (no frame of the game list in between).
	if (s_flow.step == Step::PickRoms || s_flow.step == Step::PickArt)
	{
		// The picker reads its own input and draws itself (full-screen backdrop).
		std::string chosen;
		const PickResult r = folder_picker_update(chosen);
		if (r == PickResult::Chosen)         Feed(sflow::Event::Picked, chosen);
		else if (r == PickResult::Cancelled) Feed(sflow::Event::PickCancelled);
		// Back on a question screen after a pick: it is drawn next frame.
		if (s_flow.step == Step::PickRoms || s_flow.step == Step::PickArt) return;
	}

	if (s_flow.step != Step::Closed)
		Draw();
}
