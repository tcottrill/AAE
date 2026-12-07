//============================================================================
// driver_gui.cpp - AAE Frontend GUI Driver
//============================================================================

// -----------------------------------------------------------------------------
// Game Engine Alpha - Generic Module
// Generic component or utility file for the Game Engine Alpha project. This
// file may contain helpers, shared utilities, or subsystems that integrate
// seamlessly with the engine's rendering, audio, and gameplay frameworks.
//
// Integration:
//   This library is part of the **Game Engine Alpha** project and is tightly
//   integrated with its texture management, logging, and math utility systems.
//
// Usage:
//   Include this module where needed. It is designed to work as a building block
//   for engine subsystems such as rendering, input, audio, or game logic.
//
// License:
//   This program is free software: you can redistribute it and/or modify
//   it under the terms of the GNU General Public License as published by
//   the Free Software Foundation, either version 3 of the License, or
//   (at your option) any later version.
//
//   This program is distributed in the hope that it will be useful,
//   but WITHOUT ANY WARRANTY; without even the implied warranty of
//   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
//   GNU General Public License for more details.
//
//   You should have received a copy of the GNU General Public License
//   along with this program. If not, see <https://www.gnu.org/licenses/>.
//
// -----------------------------------------------------------------------------


#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cmath>

#include "aae_mame_driver.h"
#include "mixer.h"
#include "driver_registry.h"
#include "driver_macros.h"
#include "inptport.h"
#include "aae_emulator.h"
#include "acommon.h"
#include "vector_fonts.h"
#include "driver_gui.h"
#include "menu.h"
#include "controller_help.h"
#include "setup_wizard.h"
#include "game_list.h"
#include "frontend_core.h"    // fe:: the game list shared by every frontend style
#include "frontend_wheel.h"   // the WHEEL style
#include "frontend_deck.h"    // the DECK style
#include "frontend_video.h"   // fevid:: preview clips
#include "frontend_history.h" // fehist::wait at shutdown
#include "config.h"           // config.gui_style
#include "emu_vector_draw.h"
#include "opengl_renderer.h"  // g_proj
#include "MathUtils.h"        // aae::math::value_ptr

// Regression guard: this file must never see OpenGL headers. If this fires,
// a render header re-leaked aae_gl.h — fix the header, not this guard.
#ifdef AAE_GL_H_
#error "OpenGL headers leaked into a non-render translation unit"
#endif

// =============================================================================
// Constants
// =============================================================================

static int input_cooldown = 0;

// Virtual screen dimensions (must match AAE_DRIVER_SCREEN below)
static constexpr int kScreenW = 1024;
static constexpr int kScreenH = 768;
static constexpr int kFBOHeight = 1024;

// Vertical layout positions (Y-up coordinate system). These are the original
// values (700, 375, 35, 30, 7) put through y * 1.0518 + 4.5: video.ini [gui]
// used to stretch the frontend 5% taller, and when that was reset to the full
// screen the CLASSIC and WHEEL layouts were moved to where they had appeared.
// The title and the footer lines were then pulled in from the screen edges
// (741 -> 729, 36 -> 46, 12 -> 22), and the list, bar and ships lowered 6.
static constexpr int kTitleY = 729;
static constexpr int kSelectedY = 393;   // Center of selection highlight
static constexpr int kLineSpacing = 37;    // Pixels between list rows
static constexpr int kVisibleRows = 8;     // Rows above + below selection
static constexpr int kFooterY1 = 46;
static constexpr int kFooterY2 = 22;

// Text scales
static constexpr float kTitleScale = 2.8f;
static constexpr float kSelectedScale = 2.3f;
static constexpr float kFooterScale = 1.3f;

static constexpr float kListScale = 2.0f;

// Selection highlight bar (filled rectangle behind the selected title)
static constexpr float kSelBarWidth = 910.0f;  // Sized to reach near the ship glyph tips

// Marquee fields for long game names: names that fit render centered exactly
// as before; longer ones scroll at constant speed within the field.
static constexpr float kMarqueeFieldSel  = kSelBarWidth - 40.0f; // stay inside the highlight bar
static constexpr float kMarqueeFieldList = 940.0f;               // list rows: near full screen width
static constexpr float kSelBarHeight = 30.0f;   // Vertical padding around the text
static constexpr float kSelBarYOffset = 8.0f;    // Nudge up to center on text (half font height * scale)
// Indigo highlight behind the selected title. Alpha is deliberately high:
// this draws over a black background, so the effective colour is roughly
// RGB * (A/255). The old (18,14,55,130) landed near (9,7,28) once composited,
// which is invisible on any monitor that is not both bright and well
// calibrated. (52,44,125,215) composites to about (44,37,105) - clearly a bar,
// while still dark enough that the RGB_SOFTRED title on top keeps its
// contrast. Raise the RGB triple to lighten, raise alpha to make it flatter.
static constexpr rgb_t kSelBarColor = MAKE_RGBA(52, 44, 125, 215);

// ---- Title "bling" (tuning knobs) ----------------------------------------
// Hue ping-pongs between Min and Max.  Occasionally a bright flash sweeps
// left-to-right across the title text.
static constexpr float kTitleHueSpeed = 0.2f;    // Degrees of hue shift per frame
static constexpr float kTitleHueMin = 160.0f;  // Start of hue range (cyan)
static constexpr float kTitleHueMax = 300.0f;  // End of hue range (magenta)

// Flash sweep
static constexpr float kFlashDuration = 1.0f;    // Seconds for full left-to-right sweep
static constexpr float kFlashWidth = 0.15f;   // Width of bright band (0-1 of text width)
static constexpr int   kFlashCooldownMin = 280;     // Min frames between flashes (~3 s at 60 fps)
static constexpr int   kFlashCooldownMax = 580;     // Max frames between flashes (~8 s)
static constexpr int   kFlashR = 255;     // Flash color R
static constexpr int   kFlashG = 255;     // Flash color G
static constexpr int   kFlashB = 240;     // Flash color B (warm white)

// Ship glyph animation
static constexpr int   kGlyphBaseX = 30;    // Left glyph X when idle
static constexpr int   kGlyphRightX = 992;   // Right glyph X when idle
static constexpr int   kGlyphY = 400;   // kSelectedY + 7: level with the highlight bar
static constexpr float kGlyphScale = 3.0f;
static constexpr int   kRotIdle = 90;    // Idle rotation offset
static constexpr int   kRotMin = 60;
static constexpr int   kRotMax = 120;
static constexpr int   kRotResetTicks = 200;   // Frames before auto-return

// Shot / explosion animation
static constexpr int   kShotStartX = 55;
static constexpr int   kShotTargetX = 512;   // Converge at center
static constexpr int   kShotSpeed = 8;
static constexpr int   kExplosionFrame = 55;    // Frame when explosion begins
static constexpr float kMaxScale = 40.0f; // Scale at which animation ends
static constexpr int   kExplosionGlyph = 129;   // Font slot for explosion graphic
static constexpr int   kExplosionBaseSize = 8;   // Starting size before growth kicks in

// Starfield
static constexpr int   kNumStars = 80;
static constexpr int   kMaxStarSpeed = 3;
static constexpr int   kBlinkChance = 10;   // ~1 in 10 stars will blink
static constexpr int   kBlinkRateMin = 8;    // Fastest blink (frames per half-cycle)
static constexpr int   kBlinkRateMax = 30;   // Slowest blink

// =============================================================================
// Starfield
// =============================================================================
struct Star
{
	int x, y;
	int r, g, b;
	int speed;
	int blink;          // 0 = steady, 1 = blinks
	int blinkRate;      // Frames per half-cycle (on->off or off->on)
	int blinkTimer;     // Counts down each frame; toggles visibility at 0
	int blinkVisible;   // Current phase: 1 = visible, 0 = hidden
};

static Star s_stars[256];

static void fillStars(Star stars[], int count)
{
	for (int i = 0; i < count; ++i)
	{
		stars[i].y = rand() % kFBOHeight;
		stars[i].x = rand() % kScreenW;
		stars[i].speed = (rand() % kMaxStarSpeed) + 2;
		stars[i].r = rand() % 256;
		stars[i].g = rand() % 256;
		stars[i].b = rand() % 256;

		stars[i].blink = ((rand() % kBlinkChance) == 0) ? 1 : 0;
		if (stars[i].blink)
		{
			stars[i].blinkRate = kBlinkRateMin + (rand() % (kBlinkRateMax - kBlinkRateMin + 1));
			stars[i].blinkTimer = rand() % stars[i].blinkRate;  // Stagger start
			stars[i].blinkVisible = 1;
		}
		else
		{
			stars[i].blinkRate = 0;
			stars[i].blinkTimer = 0;
			stars[i].blinkVisible = 1;
		}
	}
}

static void moveStars(Star stars[], int count)
{
	for (int i = 0; i < count; ++i)
	{
		stars[i].y -= stars[i].speed;
		if (stars[i].y < 0)
			stars[i].y = kFBOHeight;

		// Tick blink timer
		if (stars[i].blink)
		{
			stars[i].blinkTimer--;
			if (stars[i].blinkTimer <= 0)
			{
				stars[i].blinkVisible = !stars[i].blinkVisible;
				stars[i].blinkTimer = stars[i].blinkRate;
			}
		}
	}
}

static void drawStars(Star stars[], int count)
{
	static GuiPointVertex buf[256];
	int n = 0;

	for (int i = 0; i < count; ++i)
	{
		if (stars[i].blink && !stars[i].blinkVisible)
			continue;

		buf[n].x = (float)stars[i].x;
		buf[n].y = (float)stars[i].y;
		buf[n].r = stars[i].r / 255.0f;
		buf[n].g = stars[i].g / 255.0f;
		buf[n].b = stars[i].b / 255.0f;
		buf[n].a = 1.0f;
		n++;
	}

	gui_points_draw(buf, n, 3.0f);
}

static void initStarGPU()
{
	gui_points_init(kNumStars);
}

// =============================================================================
// GUI Input Ports
//   IN0: buttons (all IPF_SPULSE - single pulse per press)
//     bit0 = Select/Start (Button1 / Joy Fire1)
//     bit1 = Exit
//     bit2 = Menu (Button2)
//     bit4 = Controller guide (Button4 / Joy Fire4 = Y)
//   IN1: navigation
//     bit0 = Up    (IPF_COUNTER - accelerating repeat for list scrolling)
//     bit1 = Down  (IPF_COUNTER - accelerating repeat for list scrolling)
//     bit2 = Left  (IPF_SPULSE  - single pulse for letter jumping)
//     bit3 = Right (IPF_SPULSE  - single pulse for letter jumping)
// =============================================================================

INPUT_PORTS_START(gui)
PORT_START("IN0")
PORT_BIT(0x01, IP_ACTIVE_HIGH, IPT_BUTTON1 | IPF_SPULSE)   // Start Game
PORT_BIT(0x02, IP_ACTIVE_HIGH, IPT_EXIT | IPF_SPULSE)   // Exit
PORT_BIT(0x04, IP_ACTIVE_HIGH, IPT_BUTTON2 | IPF_SPULSE)   // Menu
PORT_BIT(0x08, IP_ACTIVE_HIGH, IPT_BUTTON3 | IPF_SPULSE)
PORT_BIT(0x10, IP_ACTIVE_HIGH, IPT_BUTTON4 | IPF_SPULSE)
PORT_BIT(0x20, IP_ACTIVE_HIGH, IPT_BUTTON5 | IPF_SPULSE)
PORT_BIT(0x40, IP_ACTIVE_HIGH, IPT_BUTTON6 | IPF_SPULSE)
PORT_BIT(0x80, IP_ACTIVE_HIGH, IPT_UNUSED)
PORT_START("IN1")
// Removed IPF_COUNTER and IPF_SPULSE so these return raw continuous inputs
PORT_BITX(0x01, IP_ACTIVE_HIGH, IPT_JOYSTICK_UP | IPF_4WAY, "Up", OSD_KEY_UP, OSD_JOY_UP)
PORT_BITX(0x02, IP_ACTIVE_HIGH, IPT_JOYSTICK_DOWN | IPF_4WAY, "Down", OSD_KEY_DOWN, OSD_JOY_DOWN)
PORT_BITX(0x04, IP_ACTIVE_HIGH, IPT_JOYSTICK_LEFT | IPF_4WAY, "Left", OSD_KEY_LEFT, OSD_JOY_LEFT)
PORT_BITX(0x08, IP_ACTIVE_HIGH, IPT_JOYSTICK_RIGHT | IPF_4WAY, "Right", OSD_KEY_RIGHT, OSD_JOY_RIGHT)
PORT_BIT(0x10, IP_ACTIVE_HIGH, IPT_UNUSED)
PORT_BIT(0x20, IP_ACTIVE_HIGH, IPT_UNUSED)
PORT_BIT(0x40, IP_ACTIVE_HIGH, IPT_UNUSED)
PORT_BIT(0x80, IP_ACTIVE_HIGH, IPT_UNUSED)
INPUT_PORTS_END

// =============================================================================
// Samples
// =============================================================================
static const char* gui_samples[] =
{
	"aae.zip",
	"error.wav",     // 0
	"opening.wav",   // 1
	"key.wav",       // 2
	"idle.wav",      // 3
	"explode1.wav",  // 4
	"fire.wav",      // 5
	0                // TERMINATOR - load_samples_batch walks until nullptr.
	                 // This was missing: the loader read past the array into
	                 // whatever .rdata the linker placed next. It survived on
	                 // Windows only while that memory happened to be benign
	                 // (any code change could reshuffle it - the dual-filter
	                 // glow strings finally did), and it is what crashed the
	                 // GUI on the Pi from day one.
};

// =============================================================================
// GUI State
// =============================================================================

// Ship glyph idle animation
static int   s_rotationCount = 0;
static int   s_rotLeft = kRotIdle;   // Left glyph rotation angle
static int   s_rotRight = -kRotIdle;  // Right glyph rotation angle

// Shot / game-launch animation
struct ShotState
{
	bool  active;
	int   targetGame;
	int   frame;
	int   shotX;
	float textRotation;
	float textScale;
	float explosionScale;
	int   fadeAlpha;
	bool  glyphsConverged;  // True once idle glyphs reach center

	void reset()
	{
		active = false;
		targetGame = 0;
		frame = 0;
		shotX = kShotStartX;
		textRotation = 0.0f;
		textScale = 1.0f;
		explosionScale = 1.0f;
		fadeAlpha = 255;
		glyphsConverged = false;
	}
};

static ShotState s_shot = {};

// Quick launch, used by every style except CLASSIC (which has the shot
// animation above): -1 when idle, otherwise the frame of the flourish.
static int s_quickLaunch = -1;
static int s_quickTarget = 0;

// Start a game: record it as played (play count, recently played, remembered
// selection -- frontend_core) and ask the emulator to switch to it.
static void launchGame(int gameNum)
{
	const auto& reg = aae::AllDrivers();
	const char* nm = (gameNum >= 0 && gameNum < (int)reg.size() &&
		reg[gameNum] && reg[gameNum]->name) ? reg[gameNum]->name : "INVALID";
	LOG_INFO("GUI: request switch -> %d (%s)", gameNum, nm);

	fe::note_played(gameNum);
	emulator_request_switch(gameNum);
}

// ---- Preview clip (WHEEL style) --------------------------------------------
// The selected game's clip starts once the selection has rested on it for
// kPreviewDwellFrames, so scrolling through the list does not open a file
// per row. s_previewShowing is set by the overlay stage when a frame was
// actually drawn, and read by the next frame's wheel_draw.
static constexpr int kPreviewDwellFrames = 30;
static int  s_dwellGame = -1;
static int  s_dwellFrames = 0;
static bool s_previewShowing = false;

static void updatePreviewClip()
{
	const GameNode* sel = fe::selected();
	const int game = sel ? sel->gameNum : -1;

	if (game != s_dwellGame || s_quickLaunch >= 0)
	{
		s_dwellGame = game;
		s_dwellFrames = 0;
		fevid::play("");
		return;
	}
	if (s_dwellFrames > kPreviewDwellFrames) return;
	if (++s_dwellFrames != kPreviewDwellFrames) return;

	// Its own clip, else its own snapshot, else its parent set's clip, else
	// the parent's snapshot (fevid::find_media). A clone names its parent in
	// its driver record.
	const auto& reg = aae::AllDrivers();
	if (game < 0 || game >= (int)reg.size() || !reg[game] || !reg[game]->name) return;
	fevid::show_for(reg[game]->name, driver_parent_archive(reg[game]));
}

void frontend_overlay_draw()
{
	s_previewShowing = false;
	const bool deck = (config.gui_style == fe::STYLE_DECK);
	if ((config.gui_style != fe::STYLE_WHEEL && !deck) || s_quickLaunch >= 0) return;
	if (controller_help_active() || first_run_notice_active() || setup_wizard_active()) return;

	// Each style has its own preview box.
	const float boxCx = deck ? kDeckPreviewCx : kWheelPreviewCx;
	const float boxCy = deck ? kDeckPreviewCy : kWheelPreviewCy;
	const float boxW  = deck ? kDeckPreviewW  : kWheelPreviewW;
	const float boxH  = deck ? kDeckPreviewH  : kWheelPreviewH;

	const uint32_t* px = nullptr;
	int w = 0, h = 0;
	if (!fevid::lock_frame(&px, &w, &h)) return;

	// A panel is up over the frontend (the settings menu, or the exit
	// dialog): draw nothing here. The picture itself would be hidden by the
	// panel's backdrop, but the frame is made of vector strokes, and strokes
	// are drawn after every filled panel, so it showed through on top of the
	// menu. The preview still counts as showing, so the placeholder shape
	// does not pop up behind the panel either.
	if (get_menu_status() || get_exit_confirm_status())
	{
		fevid::unlock_frame();
		s_previewShowing = true;
		return;
	}

	// Fit the clip inside the preview box, keeping its own shape (vertical
	// games come out tall and narrow).
	const float aspect = (float)w / (float)h;
	float dw = boxW, dh = boxW / aspect;
	if (dh > boxH) { dh = boxH; dw = boxH * aspect; }

	gui_image_draw(boxCx, boxCy, dw, dh, px, w, h);
	fevid::unlock_frame();

	// A vector frame around it, a little outside the picture.
	const float l = boxCx - dw * 0.5f - 5.0f, r = boxCx + dw * 0.5f + 5.0f;
	const float b = boxCy - dh * 0.5f - 5.0f, t = boxCy + dh * 0.5f + 5.0f;
	const rgb_t frame = MAKE_RGBA(95, 208, 255, 255);
	VF.DrawLine(l, b, r, b, frame);
	VF.DrawLine(r, b, r, t, frame);
	VF.DrawLine(r, t, l, t, frame);
	VF.DrawLine(l, t, l, b, frame);

	s_previewShowing = true;
}

struct GuiInputState {
	bool start;
	bool help;
	bool prevItem;
	bool nextItem;
	bool prevLetter;
	bool nextLetter;
	bool filter;      // Button 2: next list (WHEEL) / next tab (DECK); unused in CLASSIC
	bool favorite;    // Button 3: mark or unmark the selected game
	int  dialExtra;   // spinner: rows past the first this frame (+ = down)
};

static GuiInputState s_in = {};

// =============================================================================
// Helpers
// =============================================================================

// Convert a hue (0-360) to an RGBA color at full saturation and value.
static rgb_t hueToRGBA(float hue, int alpha)
{
	// HSV->RGB with S=1, V=1
	float h = hue;
	while (h >= 360.0f) h -= 360.0f;
	while (h < 0.0f)    h += 360.0f;

	float c = 1.0f;
	float x = 1.0f - std::fabs(std::fmod(h / 60.0f, 2.0f) - 1.0f);
	float r1 = 0, g1 = 0, b1 = 0;

	if (h < 60) { r1 = c; g1 = x; }
	else if (h < 120) { r1 = x; g1 = c; }
	else if (h < 180) { g1 = c; b1 = x; }
	else if (h < 240) { g1 = x; b1 = c; }
	else if (h < 300) { r1 = x; b1 = c; }
	else { r1 = c; b1 = x; }

	return MAKE_RGBA((int)(r1 * 255), (int)(g1 * 255), (int)(b1 * 255), alpha);
}

// Title animation state (persists across frames).
static float s_titleHue = kTitleHueMin;
static float s_flashPos = -1.0f;  // < 0 = inactive; 0..1 = sweep position
static float s_flashSpeed = 0.0f;   // Normalized units per frame
static int   s_flashCooldown = 120;    // Frames until next flash is eligible

// Compute the base cycling hue color for this frame.
static rgb_t titleBaseColor()
{
	// Ping-pong hue between kTitleHueMin and kTitleHueMax
	s_titleHue += kTitleHueSpeed;
	float range = kTitleHueMax - kTitleHueMin;
	float pos = std::fmod(s_titleHue - kTitleHueMin, range * 2.0f);
	if (pos < 0.0f) pos += range * 2.0f;
	float hue = (pos <= range) ? (kTitleHueMin + pos)
		: (kTitleHueMax - (pos - range));
	return hueToRGBA(hue, 255);
}

// Draw the title with per-character color: base hue cycle + occasional flash sweep.
// yOffset moves the whole title: the WHEEL style sits a little lower than CLASSIC.
static void drawTitle(int yOffset = 0)
{
	static const char* kTitleText = "ANOTHER ARCADE EMULATOR (AAE)";
	rgb_t baseColor = titleBaseColor();

	// --- Flash state machine -------------------------------------------------
	if (s_flashPos > -1.0f)
	{
		// Active flash: advance sweep position
		s_flashPos += s_flashSpeed;
		if (s_flashPos > 1.0f + kFlashWidth)
			s_flashPos = -1.0f;  // sweep complete
	}
	else
	{
		// Idle: count down, then random trigger
		s_flashCooldown--;
		if (s_flashCooldown <= 0)
		{
			s_flashPos = -kFlashWidth;   // start just off the left edge
			s_flashSpeed = 1.0f / (kFlashDuration * 60.0f);  // 60 fps
			s_flashCooldown = kFlashCooldownMin
				+ (rand() % (kFlashCooldownMax - kFlashCooldownMin + 1));
		}
	}

	// --- Center the title ----------------------------------------------------
	float totalWidth = VF.GetStringPitch(kTitleText, kTitleScale, 0);
	float startX = (kScreenW * 0.5f) - (totalWidth * 0.5f);

	// --- Render each character with individual color -------------------------
	float x = startX;
	int   len = (int)std::strlen(kTitleText);

	for (int i = 0; i < len; ++i)
	{
		char charStr[2] = { kTitleText[i], '\0' };
		float charWidth = VF.GetStringPitch(charStr, kTitleScale, 0);

		rgb_t color = baseColor;

		// If flash is active, blend toward flash color near the sweep position
		if (s_flashPos >= -kFlashWidth)
		{
			float charCenter = (totalWidth > 0.0f)
				? (x - startX + charWidth * 0.5f) / totalWidth
				: 0.0f;
			float dist = std::fabs(charCenter - s_flashPos);
			float intensity = 1.0f - (dist / kFlashWidth);
			if (intensity > 0.0f)
			{
				if (intensity > 1.0f) intensity = 1.0f;
				int br = RGB_RED(baseColor), fr = kFlashR;
				int bg = RGB_GREEN(baseColor), fg = kFlashG;
				int bb = RGB_BLUE(baseColor), fb = kFlashB;
				int r = br + (int)((float)(fr - br) * intensity);
				int g = bg + (int)((float)(fg - bg) * intensity);
				int b = bb + (int)((float)(fb - bb) * intensity);
				color = MAKE_RGBA(r, g, b, 255);
			}
		}

		VF.Print(x, kTitleY + yOffset, color, kTitleScale, "%c", kTitleText[i]);
		x += charWidth;
	}
}

// Clamp an int to [lo, hi].
static int clampInt(int val, int lo, int hi)
{
	if (val < lo) return lo;
	if (val > hi) return hi;
	return val;
}

// =============================================================================
// Ship Glyph Idle Animation
//
// The two ship glyphs on either side of the selection list rock back and
// forth slowly.  Pressing Up/Down tilts them in the corresponding direction.
// =============================================================================
static void updateGlyphAnimation()
{
	s_rotationCount++;
	if (s_rotationCount == kRotResetTicks)
	{
		s_rotLeft = kRotIdle;
		s_rotRight = -kRotIdle;
		s_rotationCount = 0;
	}

	// Drift back toward idle after the first 120 frames of a reset cycle
	if (s_rotationCount > 120)
	{
		if (s_rotLeft > kRotIdle)
		{
			s_rotLeft -= 2;  s_rotLeft = clampInt(s_rotLeft, kRotMin, kRotMax);
			s_rotRight += 2;  s_rotRight = clampInt(s_rotRight, -kRotMax, -kRotMin);
		}
		if (s_rotLeft < kRotIdle)
		{
			s_rotLeft += 2;  s_rotLeft = clampInt(s_rotLeft, kRotMin, kRotMax);
			s_rotRight -= 2;  s_rotRight = clampInt(s_rotRight, -kRotMax, -kRotMin);
		}
	}

	// Input tilts the glyphs
	if (s_in.nextItem)  // Was: if (readinputportbytag("IN1") & 0x02)
	{
		sample_start(2, 2, 0);
		s_rotLeft -= 2;  s_rotLeft = clampInt(s_rotLeft, kRotMin, kRotMax);
		s_rotRight += 2;  s_rotRight = clampInt(s_rotRight, -kRotMax, -kRotMin);
		s_rotationCount = 0;
	}

	if (s_in.prevItem)  // Was: if (readinputportbytag("IN1") & 0x01)
	{
		sample_start(2, 2, 0);
		s_rotLeft += 2;  s_rotLeft = clampInt(s_rotLeft, kRotMin, kRotMax);
		s_rotRight -= 2;  s_rotRight = clampInt(s_rotRight, -kRotMax, -kRotMin);
		s_rotationCount = 0;
	}

	// Select the "thrusting" ship glyph when tilted
	int texOffset = (s_rotLeft != kRotIdle) ? 1 : 0;
	int glyphId = 127 + texOffset;

	// VectorFont rotation convention: subtract 90 so 0 faces right
	VF.DrawGlyph((float)(kGlyphBaseX - texOffset * 4), (float)kGlyphY,
		glyphId, RGB_WHITE, kGlyphScale, (float)s_rotLeft - 90.0f);
	VF.DrawGlyph((float)(kGlyphRightX + texOffset * 4), (float)kGlyphY,
		glyphId, RGB_WHITE, kGlyphScale, (float)s_rotRight - 90.0f);
}

static void updateShotAnimation()
{
	const GameNode* sel = fe::selected();
	if (!s_shot.active || !sel) return;

	// Draw the spinning selected title (in the current batch)
	VF.PrintCentered((int)(kSelectedY - (s_shot.textRotation * 8.0f)),
		RGB_YELLOW, s_shot.textScale * kSelectedScale,
		s_shot.textRotation, sel->description.c_str());

	// Force the idle glyphs into their converge animation
	s_rotationCount = kRotResetTicks;

	// Wait for glyphs to finish tilting before firing shots
	if (s_rotLeft != kRotIdle && !s_shot.glyphsConverged)
		return;
	s_shot.glyphsConverged = true;

	// Flush text batch, start a new one for the projectiles/explosions
	VF.End();
	VF.Begin();

	// Advance projectiles toward center
	if (s_shot.shotX < kShotTargetX)
	{
		VF.DrawGlyph((float)s_shot.shotX, (float)kGlyphY, '*', RGB_WHITE, 2.0f, s_shot.textRotation);
		VF.DrawGlyph((float)(kScreenW - s_shot.shotX), (float)kGlyphY, '*', RGB_WHITE, 2.0f, s_shot.textRotation);
		s_shot.shotX += kShotSpeed;
	}

	// Explosion phase
	if (s_shot.frame > kExplosionFrame)
	{
		s_shot.explosionScale += 0.5f;
		int blastSize = kExplosionBaseSize + (int)(s_shot.explosionScale * 1.0f);

		float explosionSpin = s_shot.explosionScale * 3.0f;

		if (s_shot.frame == kExplosionFrame + 1)
			sample_start(3, 4, 0);
		if (s_shot.frame == kExplosionFrame + 5)
			sample_start(4, 4, 0);

		// Two overlapping explosions with different color tints, rotating opposite
		int w = s_shot.fadeAlpha;
		rgb_t redTint = MAKE_RGBA(w, 0, 0, w);
		rgb_t cyanTint = MAKE_RGBA(0, w, w, w);
		VF.DrawGlyph(470, 378, kExplosionGlyph, redTint, (float)blastSize, explosionSpin);
		VF.DrawGlyph(520, 418, kExplosionGlyph, cyanTint, (float)blastSize, -explosionSpin);

		if (s_shot.frame > kExplosionFrame + 6)
		{
			s_shot.textRotation += 0.4f;
			s_shot.textScale += 0.5f;
			s_shot.fadeAlpha -= 4;
			if (s_shot.fadeAlpha < 0) s_shot.fadeAlpha = 0;
		}
	}

	// Animation complete - request game switch
	if (s_shot.textScale > kMaxScale)
	{
		launchGame(s_shot.targetGame);
		s_shot.reset();
		return;
	}

	s_shot.frame++;

	// Sound effects at specific frames
	if (s_shot.frame == 2) sample_start(5, 5, 0);
	if (s_shot.frame == 4) sample_start(6, 5, 0);
}

// =============================================================================
// Game List Display (CLASSIC style)
// =============================================================================
static void drawGameList()
{
	VF.Begin();

	// Animated title with color cycling and flash sweep
	drawTitle();

	const GameNode* sel = fe::selected();
	if (!sel) { VF.End(); return; }

	// Draw filled highlight bar behind the selected title
	VF.DrawQuad((float)(kScreenW / 2), (float)kSelectedY + kSelBarYOffset,
		kSelBarWidth, kSelBarHeight, kSelBarColor);

	// Draw the selected title (only when not in shot animation - shot draws its own).
	// Long game names marquee-scroll inside the highlight bar instead of
	// overflowing it (kMarqueeFieldSel keeps the text within the bar edges).
	if (!s_shot.active)
		VF.PrintMarqueeCentered(kSelectedY, kMarqueeFieldSel, RGB_SOFTRED, kSelectedScale, 0.0f, sel->description.c_str());

	// Draw surrounding entries above and below. With a list shorter than the
	// screen, stop before a game would appear twice.
	const long cur = fe::cursor();
	const int  n = fe::count();
	int offset = kLineSpacing;

	for (int row = 1; row < kVisibleRows + 1; ++row)
	{
		if (2 * row - 1 < n)
		{
			if (const GameNode* fwd = fe::at(cur + row))
				VF.PrintClippedCentered(kSelectedY - offset, kMarqueeFieldList, RGB_WHITE, kListScale, fwd->description.c_str());
		}
		if (2 * row < n)
		{
			if (const GameNode* bwd = fe::at(cur - row))
				VF.PrintClippedCentered(kSelectedY + offset, kMarqueeFieldList, RGB_WHITE, kListScale, bwd->description.c_str());
		}
		offset += kLineSpacing;
	}

	VF.PrintCentered(kFooterY1, RGB_CYAN, kFooterScale, "Press A to Select Game - Y=HELP");
	VF.PrintCentered(kFooterY2, RGB_CYAN, kFooterScale, "2026 TEST GUI BUILD - Press <TAB> for Menu");

	updateShotAnimation();
	VF.End();
}

// =============================================================================
// Input Handling & Logic
// =============================================================================

static void pollInput()
{
	s_in = {}; // Reset every frame

	if (get_menu_status() != 0 || get_exit_confirm_status() != 0 ||
		first_run_notice_active() != 0 || controller_help_active() != 0 ||
		setup_wizard_active() != 0)
	{
		input_cooldown = 10;
		return;
	}

	if (input_cooldown > 0) return;

	uint8_t in0 = readinputportbytag("IN0");
	uint8_t in1 = readinputportbytag("IN1");

	// 1. Get RAW hardware states (held = true)
	bool rawUp = (in1 & 0x01) != 0;
	bool rawDown = (in1 & 0x02) != 0;
	bool rawLeft = (in1 & 0x04) != 0;
	bool rawRight = (in1 & 0x08) != 0;

	// 2. Map the physical hardware to logical GUI actions
	bool logicPrevItem = config.flip_gui_controls ? rawLeft : rawUp;
	bool logicNextItem = config.flip_gui_controls ? rawRight : rawDown;
	bool logicPrevLetter = config.flip_gui_controls ? rawUp : rawLeft;
	bool logicNextLetter = config.flip_gui_controls ? rawDown : rawRight;

	// While the list is being scrolled, sideways does nothing: an analogue
	// stick held up or down drifts left and right, and a letter jump in the
	// middle of scrolling throws the list somewhere else.
	if (logicPrevItem || logicNextItem)
		logicPrevLetter = logicNextLetter = false;

	// 3. Apply the timing effects (Repeat vs Single Pulse) using the API from inptport.h
	s_in.prevItem = Check_Input(JOY_INPUT_UP, logicPrevItem);
	s_in.nextItem = Check_Input(JOY_INPUT_DOWN, logicNextItem);
	s_in.prevLetter = KeyFlip(JOY_INPUT_LEFT, logicPrevLetter);
	s_in.nextLetter = KeyFlip(JOY_INPUT_RIGHT, logicNextLetter);

	// The spinner (P1 mouse X) scrolls the list too, right = down. Buttons
	// stay as they are here: Button 1 starts the game.
	// The first row of a turn goes through prevItem / nextItem so it gets the
	// same click and ship tilt as the stick; a fast turn's other rows are
	// dialExtra.
	static int s_listDial = 0;
	const int steps = input_ui_dial_steps(&s_listDial);
	if (steps > 0 && !s_in.nextItem) { s_in.nextItem = true; s_in.dialExtra = steps - 1; }
	if (steps < 0 && !s_in.prevItem) { s_in.prevItem = true; s_in.dialExtra = steps + 1; }

	// Start Game
	s_in.start = ((in0 & 0x01) != 0) || mouseb[1];

	// Controller guide (Button4 = Joy Fire4 = Y)
	s_in.help = (in0 & 0x10) != 0;

	// Button 2 = next list, Button 3 = favourite (single pulse per press)
	s_in.filter   = (in0 & 0x04) != 0;
	s_in.favorite = (in0 & 0x08) != 0;
}

static void processLogic()
{
	if (s_in.help)
		controller_help_open();

	const GameNode* sel = fe::selected();
	const bool launching = s_shot.active || s_quickLaunch >= 0;

	if (s_in.start && sel && !launching)
	{
		if (config.gui_style == fe::STYLE_CLASSIC)
		{
			// CLASSIC: the ships fire on the title and it explodes.
			s_shot.reset();
			s_shot.active = true;
			s_shot.targetGame = sel->gameNum;
		}
		else
		{
			// Other styles: a short flourish, then straight in.
			s_quickLaunch = 0;
			s_quickTarget = sel->gameNum;
			sample_start(5, 5, 0);
		}
	}

	// The quick launch has committed to a game; the list holds still.
	if (s_quickLaunch >= 0) return;

	if (s_in.prevItem)   fe::move(-1);
	if (s_in.nextItem)   fe::move(1);
	if (s_in.dialExtra)  fe::move(s_in.dialExtra);

	// DECK: the same controls as the other styles. Button 2 steps to the next
	// tab (it is "next list" everywhere else too), left and right jump by
	// letter. Tabs were on left/right at first: an analogue stick pushed up or
	// down leans sideways easily, and that kept changing tab by accident.
	// Button 3 is the favourite toggle in every style.
	if (config.gui_style == fe::STYLE_DECK)
	{
		if (s_in.prevLetter) fe::jump_letter(-1);
		if (s_in.nextLetter) fe::jump_letter(1);
		if (s_in.filter)
		{
			fe::cycle_tab(1);
			sample_start(2, 2, 0);
		}
		if (s_in.favorite)
		{
			if (const GameNode* g = fe::selected())
			{
				fe::toggle_favorite(g->gameNum);
				sample_start(2, 2, 0);
			}
		}
		return;
	}

	if (s_in.prevLetter) fe::jump_letter(-1);
	if (s_in.nextLetter) fe::jump_letter(1);

	// WHEEL: button 2 steps through ALL GAMES / FAVORITES / RECENTLY PLAYED.
	// CLASSIC has no list switching and always shows every game.
	if (config.gui_style == fe::STYLE_WHEEL)
	{
		if (s_in.filter && !s_shot.active)
		{
			fe::cycle_filter();
			sample_start(2, 2, 0);
		}
	}
	else
		fe::show_all_games();

	// Button 3 marks or unmarks the selected game as a favorite.
	if (s_in.favorite && !s_shot.active)
	{
		if (const GameNode* g = fe::selected())
		{
			fe::toggle_favorite(g->gameNum);
			sample_start(2, 2, 0);
		}
	}
}

// =============================================================================
// Public Interface (declared in driver_gui.h)
// =============================================================================

int init_gui()
{
	static int firstTime = 1;

	s_rotationCount = 0;

	LOG_INFO("STARTING GUI");
	glcode_vector_hard_clear_fbo1();

	if (firstTime)
	{
		sample_start(1, 1, 0);
		firstTime = 0;
	}

	fillStars(s_stars, kNumStars);
	initStarGPU();

	// Build the game list (shared by every frontend style) and put the
	// selection back on the last game played or selected -- remembered across
	// runs in frontend.cfg.
	fe::core_init();

	s_shot.reset();
	s_quickLaunch = -1;
	s_titleHue = kTitleHueMin;
	s_flashPos = -1.0f;
	s_flashCooldown = 120;

	sample_start(0, 3, 1);

	return 0;
}

void run_gui()
{
	cache_clear();
	vector_clear_list();

	moveStars(s_stars, kNumStars);

	// While the controller guide owns the screen, emit no GUI visuals at
	// all -- the guide draws a full black backdrop and nothing may end up
	// batched on top of it. Logic and input keep running unpaused (the
	// pollInput gate arms the dismiss cooldown every frame).
	// The Quick Setup walkthrough draws an opaque backdrop the same way.
	const bool guideUp = controller_help_active() != 0 || setup_wizard_active() != 0;
	if (!guideUp)
		drawStars(s_stars, kNumStars);

	if (input_cooldown) { input_cooldown--; }

	// 1. Poll the inputs and resolve flip settings
	pollInput();

	// 2. Apply logical actions to the shared game list
	processLogic();
	fe::tick();

	// 3. Draw in the selected style (aae.ini [main] gui_style, FRONTEND STYLE
	//    in the menu). The list, favourites and launch are the same for all.
	if (config.gui_style == fe::STYLE_WHEEL)
	{
		if (s_in.prevItem || s_in.nextItem || s_in.prevLetter || s_in.nextLetter)
			sample_start(2, 2, 0);

		updatePreviewClip();

		if (!guideUp)
		{
			VF.Begin();
			drawTitle(kWheelTitleDrop);
			wheel_draw(s_quickLaunch, s_previewShowing);
			VF.End();
		}
	}
	else if (config.gui_style == fe::STYLE_DECK)
	{
		if (s_in.prevItem || s_in.nextItem || s_in.prevLetter || s_in.nextLetter)
			sample_start(2, 2, 0);

		updatePreviewClip();

		if (!guideUp)
		{
			VF.Begin();
			// The launch flourish is the same one the WHEEL uses.
			if (s_quickLaunch >= 0) wheel_draw(s_quickLaunch, false);
			else                    deck_draw(s_previewShowing);
			VF.End();
		}
	}
	else
	{
		// CLASSIC: the original centred list with the two ships.
		fevid::play("");    // no preview box in this style
		updateGlyphAnimation();
		if (!guideUp)
			drawGameList();
	}

	// Quick launch (every style but CLASSIC, which has its own animation).
	if (s_quickLaunch >= 0 && ++s_quickLaunch > kWheelLaunchFrames)
	{
		s_quickLaunch = -1;
		launchGame(s_quickTarget);
	}
}

void end_gui()
{
	LOG_INFO("EXITING GUI");
	fevid::shutdown();      // stop the preview clip's decoder thread
	// Join the history.xml reader. Its std::thread is a static object: left
	// joinable, its destructor calls std::terminate when the program exits,
	// which on Linux aborts after "Shutdown: complete". The entries it read
	// stay loaded, and the file is not read again.
	fehist::wait();
	s_dwellGame = -1;
	sample_stop(1);
	gui_points_shutdown();
}

// =============================================================================
// Driver Registration
// =============================================================================
AAE_DRIVER_BEGIN(gui, "gui", "AAE Frontend GUI")
AAE_DRIVER_ROM(0)
AAE_DRIVER_FUNCS(&init_gui, &run_gui, &end_gui)
AAE_DRIVER_INPUT(input_ports_gui)
AAE_DRIVER_SAMPLES(gui_samples, 255)
AAE_DRIVER_ART_NONE()

AAE_DRIVER_CPUS(
	AAE_CPU_ENTRY(
		/*type*/     CPU_NONE,
		/*freq*/     1,
		/*div*/      1,
		/*ipf*/      1,
		/*int type*/ INT_TYPE_NONE,
		/*int cb*/   0,
		/*r8*/       0,
		/*w8*/       0,
		/*pr*/       nullptr,
		/*pw*/       nullptr,
		/*r16*/      nullptr,
		/*w16*/      nullptr
	),
	AAE_CPU_NONE_ENTRY(),
	AAE_CPU_NONE_ENTRY(),
	AAE_CPU_NONE_ENTRY()
)

AAE_DRIVER_VIDEO_CORE(60,DEFAULT_60HZ_VBLANK_DURATION, VIDEO_TYPE_VECTOR | VECTOR_USES_COLOR, ORIENTATION_DEFAULT)
AAE_DRIVER_SCREEN(1024, 768, 0, 1024, 0, 768)
AAE_DRIVER_RASTER_NONE()
AAE_DRIVER_HISCORE_NONE()
AAE_DRIVER_VECTORRAM(0, 0)
AAE_DRIVER_NVRAM_NONE()
AAE_DRIVER_LAYOUT_NONE()
AAE_DRIVER_END()

AAE_REGISTER_DRIVER(gui)