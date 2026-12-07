//==========================================================================
// AAE is a poorly written M.A.M.E (TM) derivative based on early MAME
// code, 0.29 through .90 mixed with code of my own. This emulator was
// created solely for my amusement and learning and is provided only
// as an archival experience.
//
// All MAME code used and abused in this emulator remains the copyright
// of the dedicated people who spend countless hours creating it. All
// MAME code should be annotated as belonging to the MAME TEAM.
//
// SOME CODE BELOW IS FROM MAME and COPYRIGHT the MAME TEAM.
//==========================================================================

// ---------------------------------------------------------------------------
// Standard C++ headers
// ---------------------------------------------------------------------------
#include <cstdlib>      // malloc, free, srand, exit
#include <cstring>      // strcmp, strlen, memcpy, memset
#include <string>
#include <vector>
#include <sstream>      // ostringstream (list_all_roms)
#include <iomanip>      // hex, setw, setfill (list_all_roms)
#include <algorithm>    // transform (to_lowercase)
#include <cctype>       // tolower (list_all_games sort)
#include <chrono>       // steady_clock (profiling)

// ---------------------------------------------------------------------------
// Windows / platform headers
// ---------------------------------------------------------------------------
#include "sys_window.h"  // WindowSetup / GetWindowSetup
#include "sys_dialog.h"  // allegro_message

#ifndef WIN7BUILD
#ifdef _WIN32
#include "win10_win11_required_code.h"   // Win10/11 version gate and DPI setup
#endif
#endif

// ---------------------------------------------------------------------------
// AAE headers
// ---------------------------------------------------------------------------
#include "aae_emulator.h"
#include "cab_shift.h"   // CabShiftOut: cabinet Start 1 shift layer (msg_loop)
#include "aae_mame_driver.h"
#include "process_result.h"   // exit codes + stderr diagnostics for a launching frontend
#include "sys_timer.h"
#include "acommon.h"
#include "fileio/texture_handler.h"
#include "config.h"
#include "opengl_renderer.h"
#include "aae_video_vk/vulkan_renderer.h"   // vkchain_load_artwork (Plan 8)
#include "vector_draw.h"
#include "emu_vector_draw.h"   // cache_clear - retained beam/texlist drop on game switch
#include "fuzz_state.h"        // Fuzz_Set - clear the defocus level on game switch
#include "sound_latch.h"       // soundlatch_reset_all - clear command latches on game switch
#include "gl_fbo.h"
#include "menu.h"
#include "controller_help.h"
#include "setup_wizard.h"
#include "mame_late_avgdvg.h"
#include "os_input.h"
#include "os_basic.h"
#include "timer.h"
#include "vector_fonts.h"
#include "gl_texturing.h"
#include "mixer.h"
#include "mixer_groups.h"   // MIXER_GROUP_SAMPLE / MIXER_GROUP_CHIP
#ifdef _WIN32
#include "utf8conv.h"   // Win32 UTF-8/UTF-16 conversion
#endif
#include "old_mame_raster.h"
#include "osd_video.h"
#include "FrameLimiter.h"
#include "driver_registry.h"   // AllDrivers(), FindDriverByName(), AAE_REGISTER_DRIVER
#include "joystick.h"
#include "mame_layout.h"
#include "machine_clock.h"  // DISPLAY SYNC: mclock::begin_game / after_init
#ifdef _WIN32
#include "windows_util.h"   // Win32 dialog/monitor helpers
#else
// The Linux halves of the windows_util.h surface that portable code uses.
// Defined in system/window/linux/linux_main.cpp.
void WindowUtil_UpdateAspect(float gameAspect);
void allegro_message(const char* title, const char* message);
#endif
#include <filesystem>
#include <path_helper.h>

// Regression guard: this file must never see OpenGL headers. If this fires,
// a render header re-leaked aae_gl.h — fix the header, not this guard.
#ifdef AAE_GL_H_
#error "OpenGL headers leaked into a non-render translation unit"
#endif

#ifdef _MSC_VER
#pragma warning(disable : 4996 4244)
#endif

using namespace std;
using namespace chrono;

// ---------------------------------------------------------------------------
// Module globals
// ---------------------------------------------------------------------------

static double g_lastFrameTimestampMs = 0.0;

// Command-line resolution override requested by -WxH flag
static int x_override = 0;
static int y_override = 0;
// -window / -nowindow override (3=window, 2=nowindow, 0=no override)

// 1 when the user launched with a game name argument (e.g. "aae asteroid")
// Used to skip the GUI and exit directly on ESC instead of returning to GUI.
static int started_from_command_line = 0;

int  hiscoreloaded = 0;
int  show_fps = 0;

// Per-game frame throttle flag. 1=throttle to game FPS, 0=run uncapped.
static int throttle = 1;

// Applies config.forcesync to the live renderer. Unthrottled always runs with
// vsync off; throttled honors the setting (Vulkan rebuilds its swapchain, GL
// sets the swap interval). Used by the throttle hotkey and the VSYNC menu item.
void emulator_apply_vsync_setting()
{
	SetvSync(throttle && config.forcesync);
}

// True only after run_game() has fully initialized a game.
// Used as the authoritative "is a game actually running?" flag.
static bool game_loaded_sentinel = false;

// Artwork layer loaded flags (indexed 0..5, matching art_tex[] slots).
int art_loaded[6] = {};

// leds_status is defined in acommon.cpp and written by game drivers (e.g. llander).
// ResetPerGameRuntimeState() resets it to 0 between games.
extern int leds_status;

// Runtime GUI driver index (resolved from the registry at startup, not hardcoded).
static int g_guiGameIndex = -1;
// Index of the game to switch to at the next safe frame boundary (-1 = none).
static int g_pendingSwitchGameNum = -1;
// Command-line debug override (-1 = no override)
static int debug_override = -1;
static int rotation_override = -1;  // -ror/-rol command-line override
static int artwork_override = -1;   // -noartwork command-line override
static int bezel_override = -1;     // -nobezel command-line override
static int overlay_override = -1;   // -nooverlay command-line override
static int prescale_override = -1;  // -prescale X command-line override
static int renderer_override = -1;  // -renderer opengl|vulkan command-line override

// ---------------------------------------------------------------------------
// MAME compatibility: RunningMachine and driver pointers.
// Machine is the globally visible pointer to the current running game state;
// its storage now lives in machine_state.cpp (an aae_core translation unit)
// so a core-only link (headless/Teensy) resolves it without pulling in this
// executable-side file. This file keeps using Machine via the existing
// `extern` declaration in aae_mame_driver.h.
// gamedrv is the module-level alias used by init_machine().
// ---------------------------------------------------------------------------
static const struct AAEDriver* gamedrv = nullptr;

struct GameOptions options;

// ---------------------------------------------------------------------------
// Volume change-filter state (avoid spamming SetVolume every frame).
// ---------------------------------------------------------------------------
static int g_lastAppliedMainVol255 = -1;

// -----------------------------------------------------------------------------
// Exit confirmation dialog state
//
// g_exitConfirmActive: 1 while the YES/NO dialog is visible, 0 otherwise.
// g_exitConfirmSel:    0 = YES is highlighted, 1 = NO is highlighted.
//
// Default selection is YES. The dialog is only shown when the player has
// already made a deliberate input to exit, so defaulting to YES is appropriate.
// Input is handled in msg_loop() each frame while g_exitConfirmActive is set.
// glcode.cpp reads these via get_exit_confirm_status() /
// get_exit_confirm_selection() to draw the overlay on top of the dim layer.
// -----------------------------------------------------------------------------
static int g_exitConfirmActive = 0;
static int g_exitConfirmSel = 0;  // default highlight: YES

int get_exit_confirm_status() { return g_exitConfirmActive; }
int get_exit_confirm_selection() { return g_exitConfirmSel; }

// ---------------------------------------------------------------------------
// Supported command-line resolution overrides (matched by gameparse()).
// ---------------------------------------------------------------------------
static const struct { const char* desc; int x, y; } gfx_res[] =
{
	{ "-320x240",   320,  240 },
	{ "-512x384",   512,  384 },
	{ "-640x480",   640,  480 },
	{ "-800x600",   800,  600 },
	{ "-1024x768", 1024,  768 },
	{ "-1152x720", 1152,  720 },
	{ "-1152x864", 1152,  864 },
	{ "-1280x768", 1280,  768 },
	{ "-1280x1024",1280, 1024 },
	{ "-1600x1200",1600, 1200 },
	{ "-1680x1050",1680, 1050 },
	{ "-1920x1080",1920, 1080 },
	{ "-1920x1200",1920, 1200 },
	{ nullptr, 0, 0 }
};

// Scale factor for the raster polygon renderer (pixels -> GL units).
float vid_scale = 3.0f;

// ---------------------------------------------------------------------------
// Forward declarations for static helpers defined later in this file.
// ---------------------------------------------------------------------------
static void ResetPerGameRuntimeState();
static int  FindGuiGameIndex();

// ---------------------------------------------------------------------------
// SetGamePerformanceMode
// Applies the configured Windows process/thread priority for game play.
// Called once per game start, after the game has fully initialized.
// ---------------------------------------------------------------------------
void SetGamePerformanceMode(const settings& cfg)
{
#ifndef _WIN32
	// POSIX has no process "priority class". The closest equivalent is the
	// nice value, and raising priority (negative nice) needs CAP_SYS_NICE or
	// root - which an emulator should not require. Deliberately a no-op that
	// says so, rather than silently pretending the setting was applied.
	(void)cfg;
	LOG_INFO("SetGamePerformanceMode: process priority is not adjustable on "
	         "this platform without elevated privileges - ignoring priority=%d",
	         cfg.priority);
}
#else
	DWORD      procPriority = NORMAL_PRIORITY_CLASS;
	const char* priorityName = "NORMAL_PRIORITY_CLASS";

	switch (cfg.priority)
	{
	case 4: procPriority = REALTIME_PRIORITY_CLASS;      priorityName = "REALTIME_PRIORITY_CLASS";      break;
	case 3: procPriority = HIGH_PRIORITY_CLASS;          priorityName = "HIGH_PRIORITY_CLASS";          break;
	case 2: procPriority = ABOVE_NORMAL_PRIORITY_CLASS;  priorityName = "ABOVE_NORMAL_PRIORITY_CLASS";  break;
	case 1: procPriority = NORMAL_PRIORITY_CLASS;        priorityName = "NORMAL_PRIORITY_CLASS";        break;
	case 0: procPriority = IDLE_PRIORITY_CLASS;          priorityName = "IDLE_PRIORITY_CLASS";          break;
	default:
		LOG_INFO("SetGamePerformanceMode: unknown priority level %d", cfg.priority);
		break;
	}

	if (!SetPriorityClass(GetCurrentProcess(), procPriority))
		LOG_INFO("Failed to set process priority to %s (Error %lu)", priorityName, GetLastError());
	else
		LOG_INFO("Process priority set to %s", priorityName);

	if (cfg.boostThread)
	{
		if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL))
			LOG_INFO("Failed to boost thread priority. Error: %lu", GetLastError());
		else
			LOG_INFO("Main thread boosted to THREAD_PRIORITY_ABOVE_NORMAL.");
	}
}
#endif // _WIN32

// ---------------------------------------------------------------------------
// FindGuiGameIndex  (static helper)
// Searches the driver registry for the "gui" named driver and returns its
// index. Returns -1 if the GUI driver is not registered.
// Result is NOT cached here - use g_guiGameIndex for the startup-resolved value.
// ---------------------------------------------------------------------------
static int FindGuiGameIndex()
{
	const auto& reg = aae::AllDrivers();
	for (int i = 0; i < (int)reg.size(); ++i)
	{
		if (reg[i] && reg[i]->name && std::strcmp(reg[i]->name, "gui") == 0)
			return i;
	}
	return -1;
}

// ---------------------------------------------------------------------------
// emulator_apply_pending_switch
// Call once per frame from WinMain after emulator_run().
// Applies a deferred game switch that was requested mid-frame via
// emulator_request_switch(). If the target game fails to start, falls back
// to the GUI driver automatically.
// ---------------------------------------------------------------------------
bool emulator_apply_pending_switch()
{
	if (g_pendingSwitchGameNum < 0)
		return false;

	const int target = g_pendingSwitchGameNum;
	g_pendingSwitchGameNum = -1;
	done = 0;

	const auto& reg = aae::AllDrivers();
	const char* targetName =
		(target >= 0 && target < (int)reg.size() && reg[target] && reg[target]->name)
		? reg[target]->name : "INVALID";

	LOG_INFO("ApplyPendingSwitch: target=%d (%s)", target, targetName);

	if (emulator_start_game(target))
		return true;

	LOG_INFO("ApplyPendingSwitch: start FAILED for %d (%s). Returning to GUI.", target, targetName);

	const int guiIdx = FindGuiGameIndex();
	if (guiIdx >= 0)
	{
		// An interactive switch that failed and fell back to the GUI is a
		// recovered failure: it must not decide the process exit code. A
		// frontend launch keeps its fatal (it asked for that game).
		if (!procres_frontend_mode())
			procres_discard_recovered();

		done = 0;
		emulator_start_game(guiIdx);
		done = 0;
		return true;
	}

	LOG_INFO("ApplyPendingSwitch: GUI driver not found; cannot recover.");
	return false;
}

// ---------------------------------------------------------------------------
// emulator_request_switch
// Request a deferred game switch. The switch is applied at the next safe
// frame boundary by emulator_apply_pending_switch(). Setting done=1 ends
// the current session cleanly before the switch happens.
// ---------------------------------------------------------------------------
void emulator_request_switch(int gameNum)
{
	g_pendingSwitchGameNum = gameNum;
	done = 1;
}

// ---------------------------------------------------------------------------
// RequestReturnToGui  (static helper)
// Converts a "quit this title" action into a "switch to GUI" request.
// If already in the GUI, does nothing (caller must set done=1 explicitly
// if they want to exit the application from the GUI).
// ---------------------------------------------------------------------------
static void RequestReturnToGui(const char* reason)
{
	const int guiIdx = FindGuiGameIndex();
	if (guiIdx < 0)
	{
		LOG_INFO("RequestReturnToGui: GUI driver not found. reason=%s", reason ? reason : "NULL");
		done = 1;   // fallback: no GUI to return to, just exit
		return;
	}

	if (gamenum == guiIdx)
	{
		LOG_INFO("RequestReturnToGui: already in GUI. reason=%s", reason ? reason : "NULL");
		return;
	}

	LOG_INFO("RequestReturnToGui: switching to GUI. reason=%s (gamenum=%d -> gui=%d)",
		reason ? reason : "NULL", gamenum, guiIdx);

	//glcode_vector_hard_clear_fbo1();
	g_pendingSwitchGameNum = guiIdx;
	done = 1;
}

// ---------------------------------------------------------------------------
// AAE_ApplyAudioVolumesFromConfig
// Pushes the three mixer-side volumes from config:
//   mainvol   -> backend master (change-filtered so we don't log every frame)
//   samplevol -> MIXER_GROUP_SAMPLE
//   pokeyvol  -> MIXER_GROUP_CHIP   (ini key kept for compatibility)
// Ambient (noisevol) is applied by setup_ambient, not here.
//   force - if non-zero, always apply the master regardless of change.
// ---------------------------------------------------------------------------
void AAE_ApplyAudioVolumesFromConfig(int force)
{
	const int v255 = (config.mainvol < 0) ? 0 : (config.mainvol > 255) ? 255 : (int)config.mainvol;

	if (force || v255 != g_lastAppliedMainVol255)
	{
		mixer_set_master_volume_255(v255);
		g_lastAppliedMainVol255 = v255;
	}

	// The mixer early-outs on an unchanged group byte, so no filter needed.
	mixer_set_group_volume(MIXER_GROUP_SAMPLE, config.samplevol);
	mixer_set_group_volume(MIXER_GROUP_CHIP,   config.pokeyvol);
}

// ---------------------------------------------------------------------------
// toLowerCase
// In-place ASCII lowercase conversion. Operates on the raw char buffer
// passed in (used for normalizing argv before parsing).
// ---------------------------------------------------------------------------
void toLowerCase(char* str)
{
	for (; *str; ++str)
		*str = (char)tolower((unsigned char)*str);
}

// ---------------------------------------------------------------------------
// to_lowercase  (static helper)
// Returns a lowercase copy of a C string as a std::string.
// Used by gameparse() and the -debug option parser.
// ---------------------------------------------------------------------------
static std::string to_lowercase(const char* str)
{
	std::string s(str ? str : "");
	std::transform(s.begin(), s.end(), s.begin(),
		[](unsigned char c) { return (char)std::tolower(c); });
	return s;
}

// ---------------------------------------------------------------------------
// run_a_game
// Sets up Machine->gamedrv and the module-level gamedrv alias to point at
// the requested game's driver. Must be called before any game-specific
// code that reads Machine->gamedrv.
// ---------------------------------------------------------------------------
int run_a_game(int game)
{
	Machine->gamedrv = gamedrv = aae::AllDrivers().at(game);
	Machine->drv = gamedrv;
	LOG_INFO("Driver set to: %s", Machine->gamedrv->name);
	return 0;
}

// ---------------------------------------------------------------------------
// list_all_roms
// Enumerates all registered drivers and writes a text dump of every ROM
// entry to "AAE All Game Roms List.txt". Called from emulator_init() when
// the -listromstotext command-line option is given.
// ---------------------------------------------------------------------------

// Sentinel value in RomModule.loadAddr that marks a ROM_REGION() header entry.
static constexpr int REGION_TAG = 999;

void list_all_roms()
{
	const auto& reg = aae::AllDrivers();
	const int game_count = static_cast<int>(reg.size());
	if (game_count <= 0) return;

	std::vector<char> buf;
	buf.reserve(0x150000);

	// Lambda helpers that append into the flat char buffer.
	const auto append_cstr = [&](const char* s) {
		if (!s) return;
		buf.insert(buf.end(), s, s + std::strlen(s));
		};
	const auto append_str = [&](const std::string& s) {
		buf.insert(buf.end(), s.begin(), s.end());
		};

	append_cstr("AAE All Games RomList\n");

	for (int g = 0; g < game_count; ++g)
	{
		const AAEDriver* d = reg[g];
		if (!d || !d->name || !d->desc || !d->rom) continue;

		append_cstr("\nGame Name: ");
		append_cstr(d->desc);
		append_cstr(":\nRom  Name: ");
		append_cstr(d->name);
		append_cstr(".zip\n");

		for (int r = 0; d->rom[r].romSize > 0; ++r)
		{
			const RomModule& rm = d->rom[r];

			if (rm.loadAddr == REGION_TAG)
			{
				const char* region_name =
					(rm.loadtype >= 0 && rm.loadtype < REGION_MAX) ? rom_regions[rm.loadtype] : "UNKNOWN";
				std::ostringstream oss;
				oss << "ROM_REGION(0x"
					<< std::hex << std::uppercase << std::setw(4) << std::setfill('0') << rm.romSize
					<< ", " << region_name << ")\n";
				append_str(oss.str());
				continue;
			}

			if (rm.filename == reinterpret_cast<char*>(-1))
				continue;

			if (rm.filename == reinterpret_cast<char*>(-2))
				append_cstr("ROM_CONTINUE");
			else
				append_cstr(rm.filename ? rm.filename : "NULL");

			std::ostringstream oss;
			oss << " Size: 0x" << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << rm.romSize
				<< " Load: 0x" << std::hex << std::uppercase << std::setw(4) << std::setfill('0') << rm.loadAddr
				<< " CRC: 0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << rm.crc
				<< " SHA1: " << (rm.sha ? rm.sha : "NULL") << '\n';
			append_str(oss.str());
		}
	}

	std::ostringstream footer;
	footer << "\n\nGames/Clones supported: " << game_count << '\n';
	append_str(footer.str());
	buf.push_back('\0');    // null-terminate for save_file_char

	LOG_INFO("Saving ROM list...");
	save_file_char("AAE All Game Roms List.txt",
		buf.data(),
		static_cast<int>(buf.size() - 1));  // exclude the null terminator
}

// ---------------------------------------------------------------------------
// emulator_exit_now
// Declared in aae_emulator.h. Used by every list-and-exit command line option
// (here and in gameparse) and by the fatal out-of-memory path in memory.cpp.
//
// All of those quit from inside emulator_init or a running game, and so never
// reach WinMain's shutdown sequence. By that point WinMain has brought up
// RawInput, the LED service thread, the joystick layer and a GL or Vulkan
// context, and its teardown for all of them sits AFTER the emulator_init call.
// Their worker threads are therefore still running, and a joinable std::thread
// destructor calls std::terminate - so the C++ static destructors must not run
// at all. Letting them run is what made the list options abort with
// 0xC0000409 (fail-fast) after doing their job correctly.
//
// _Exit ends the process without touching static destructors or atexit
// handlers. Nothing is left buffered when we get here: saveFile() fcloses any
// list file just written, and Log::close() flushes and joins the log worker.
//
// The LED service is still stopped explicitly rather than left to die with
// the process, so its keyboard device handles are closed and no further
// indicator IOCTLs are in flight - see the encoder-wedging note in winmain.
// ---------------------------------------------------------------------------
[[noreturn]] void emulator_exit_now(int code)
{
	osd_led_service_stop();
	Log::close();
	_Exit(code);
}

// ---------------------------------------------------------------------------
// gameparse
// Parses command-line arguments for the currently selected game.
// Handles -listroms, -verifyroms, -listsamples, -verifysamples, -window,
// -nowindow, -wavwrite, and resolution override flags (-WxH).
//
// Only called from emulator_init() when a matching game name was found on
// the command line AND additional arguments follow the game name.
// ---------------------------------------------------------------------------
void gameparse(int argc, char* argv[])
{
	int list = 0;
	int w = 0;
	int retval = 0;


	const AAEDriver* drv = aae::AllDrivers().at(gamenum);
	Machine->gamedrv = drv;
	Machine->drv = drv;

	// Parse all arguments to find option flags and resolution overrides.
	for (int i = 1; i < argc; i++)
	{
		std::string arg = to_lowercase(argv[i]);

		if (arg == "-listroms")       list = 1;
		else if (arg == "-verifyroms")     list = 2;
		else if (arg == "-listsamples")    list = 3;
		else if (arg == "-verifysamples")  list = 4;
		// -window / -nowindow are handled by winmain's ParseCommandLineArgs,
		// which runs before the window exists (the only place the mode counts).

		// Note: -ror / -rol / -norotate are parsed earlier in emulator_init()
		// as global options so they work even without a game name on the
		// command line (e.g. "aae -ror" rotates the GUI).

		// Artwork layer overrides (command line wins over INI)
		else if (arg == "-noartwork")      artwork_override = 0;
		else if (arg == "-nobezel")        bezel_override = 0;
		else if (arg == "-nooverlay")      overlay_override = 0;
		else if (arg == "-prescale" && i + 1 < argc)
		{
			prescale_override = std::atoi(argv[++i]);
			if (prescale_override < 1) prescale_override = 1;
		}
		else if (arg == "-wavwrite")
		{
			// MAME-style session audio recording. Filename optional: the
			// next argument is taken as the path only if it looks like one
			// (aae_wavwrite_value_follows, shared with the game-name scan);
			// empty path -> <gamename>.wav at capture start.
			config.wavwrite = 1;
			if (i + 1 < argc && aae_wavwrite_value_follows(argv[i + 1]))
			{
				snprintf(config.wavwrite_path, sizeof(config.wavwrite_path),
				         "%s", argv[++i]);
			}
		}

		for (int j = 0; gfx_res[j].desc != nullptr; j++)
		{
			if (arg == to_lowercase(gfx_res[j].desc))
			{
				x_override = gfx_res[j].x;
				y_override = gfx_res[j].y;
				break;
			}
		}
	}

	std::string logOutput;
	logOutput.reserve(4096);

	switch (list)
	{
		// -------------------------------------------------------------------------
	case 1: // -listroms: print each ROM file name and CRC for this game
		LOG_INFO("%s rom list:", drv->name);
		for (int x = 0; drv->rom[x].romSize > 0; ++x)
		{
			const auto& rom = drv->rom[x];
			const char* fname = rom.filename;

			if (rom.loadAddr == ROM_REGION_START && rom.loadtype >= 0 && rom.loadtype < REGION_MAX)
				LOG_INFO("Region: %s", rom_regions[rom.loadtype]);

			if (fname && fname != (char*)-1 && fname != (char*)-2 &&
				rom.loadAddr != ROM_REGION_START && rom.loadAddr != 0x999)
			{
				char crcbuf[16];
				snprintf(crcbuf, sizeof(crcbuf), "%08X", rom.crc);
				LOG_INFO("%s | CRC: %s | SHA1: %s", fname, crcbuf, rom.sha ? rom.sha : "NULL");
			}
		}
		emulator_exit_now(0);

		// -------------------------------------------------------------------------
	case 2: // -verifyroms: check each ROM file against expected CRC
		LOG_INFO("Starting ROM verification for %s", drv->name);
		for (int x = 0; drv->rom[x].romSize > 0; ++x)
		{
			const char* fname = drv->rom[x].filename;
			if (fname && fname != (char*)-1 && fname != (char*)-2 &&
				drv->rom[x].loadAddr != ROM_REGION_START && drv->rom[x].loadAddr != 0x999)
			{
				logOutput = fname;
				retval = verify_rom(driver_rom_archive(drv), driver_parent_archive(drv), drv->rom, x);
				switch (retval)
				{
				case 0: logOutput += " BAD? ";    break;
				case 1: logOutput += " OK ";      break;
				case 3: logOutput += " BADSIZE "; break;
				case 4: logOutput += " NOFILE ";  break;
				case 5: logOutput += " NOZIP ";   break;
				default: logOutput += " UNKNOWN "; break;
				}
				logOutput += (w > 1) ? "\n" : " ";
				w = (w > 1) ? 0 : w + 1;
				LOG_INFO("%s", logOutput.c_str());
			}
		}
		emulator_exit_now(0);

		// -------------------------------------------------------------------------
	case 3: // -listsamples: list sample names for this game
		if (drv->game_samples)
		{
			const char** samples = drv->game_samples;
			for (int i = 0; samples[i] && std::strcmp(samples[i], "NULL") != 0; ++i)
				logOutput += samples[i];
		}
		LOG_INFO("%s sample list: %s", drv->name, logOutput.c_str());
		emulator_exit_now(0);

		// -------------------------------------------------------------------------
	case 4: // -verifysamples: check sample files for this game
		LOG_INFO("Starting sample verification for %s", drv->name);
		if (drv->game_samples)
		{
			const char** samples = drv->game_samples;
			// samples[0] is the archive name, not a sample (load_samples_batch
			// starts at 1 too).
			for (int i = 1; samples[0] && samples[i] && std::strcmp(samples[i], "NULL") != 0; ++i)
			{
				logOutput = samples[i];
				retval = verify_sample(samples, i);
				switch (retval)
				{
				case 0: logOutput += " BAD? ";    break;
				case 1: logOutput += " OK ";      break;
				case 3: logOutput += " BADSIZE "; break;
				case 4: logOutput += " NOFILE ";  break;
				case 5: logOutput += " NOZIP ";   break;
				default: logOutput += " UNKNOWN "; break;
				}
				logOutput += (w > 1) ? "\n" : " ";
				w = (w > 1) ? 0 : w + 1;
			}
		}
		LOG_INFO("%s sample verify: %s", drv->name, logOutput.c_str());
		emulator_exit_now(0);

	default:
		break;
	}
}

// ---------------------------------------------------------------------------
// list_all_games
// Writes a plain-text list of every registered driver to
// "AAE All Games List.txt". Each line contains the short ROM name and the
// human-readable description, tab-separated for easy parsing.
// Called from emulator_init() when the -listallgames option is given.
// ---------------------------------------------------------------------------
void list_all_games()
{
	const auto& reg = aae::AllDrivers();
	const int game_count = static_cast<int>(reg.size());
	if (game_count <= 0) return;

	std::vector<char> buf;
	buf.reserve(65536);

	const auto append_cstr = [&](const char* s) {
		if (!s) return;
		buf.insert(buf.end(), s, s + std::strlen(s));
		};

	append_cstr("AAE Game List\n");
	append_cstr("Name            Description\n");
	append_cstr("----            -----------\n");

	// The registry is in link order, which reads backwards. List the games
	// alphabetically by description, ignoring case, the way the frontend does.
	std::vector<const AAEDriver*> sorted;
	sorted.reserve(game_count);
	for (int g = 0; g < game_count; ++g)
	{
		const AAEDriver* d = reg[g];
		// Skip null entries and the internal GUI driver.
		if (!d || !d->name || !d->desc) continue;
		if (std::strcmp(d->name, "gui") == 0) continue;
		sorted.push_back(d);
	}
	std::sort(sorted.begin(), sorted.end(), [](const AAEDriver* a, const AAEDriver* b) {
		const unsigned char* x = (const unsigned char*)a->desc;
		const unsigned char* y = (const unsigned char*)b->desc;
		for (; *x && *y; ++x, ++y)
		{
			const int cx = std::tolower(*x), cy = std::tolower(*y);
			if (cx != cy) return cx < cy;
		}
		if (*x != *y) return *x == 0;                    // the shorter one first
		return std::strcmp(a->name, b->name) < 0;        // same description: by set name
		});

	int listed = 0;
	for (const AAEDriver* d : sorted)
	{

		// Left-pad the short name to 16 chars for a tidy column.
		char namebuf[32];
		snprintf(namebuf, sizeof(namebuf), "%-16s", d->name);
		append_cstr(namebuf);
		append_cstr(d->desc);
		append_cstr("\n");
		++listed;
	}

	// Footer with total count.
	char footer[64];
	snprintf(footer, sizeof(footer), "\nTotal games: %d\n", listed);
	append_cstr(footer);
	buf.push_back('\0');    // null-terminate for save_file_char

	LOG_INFO("Saving game list (%d entries)...", listed);
	save_file_char("AAE All Games List.txt",
		buf.data(),
		static_cast<int>(buf.size() - 1));  // exclude the null terminator
}

// ---------------------------------------------------------------------------
// init_machine
// Allocates a shadow copy of the game's input port table in Machine->input_ports.
// The shadow copy is what the menu system reads and modifies; the original
// in the driver struct is read-only.
// Returns 0 on success, 1 if malloc fails.
// ---------------------------------------------------------------------------
int init_machine(void)
{
	LOG_INFO("init_machine: building shadow input port table");

	if (!gamedrv->input_ports)
		return 0;

	// Count entries including the IPT_END terminator.
	int total = 0;
	const struct InputPort* from = gamedrv->input_ports;
	do { ++total; } while ((from++)->type != IPT_END);

	Machine->input_ports = (InputPort*)malloc(total * sizeof(struct InputPort));
	if (!Machine->input_ports)
	{
		LOG_ERROR("init_machine: malloc failed for %d InputPort entries", total);
		return 1;
	}

	from = gamedrv->input_ports;
	struct InputPort* to = Machine->input_ports;
	do
	{
		memcpy(to, from, sizeof(struct InputPort));
		++to;
	} while ((from++)->type != IPT_END);

	return 0;
}

// ---------------------------------------------------------------------------
// ResetPerGameRuntimeState  (static helper)
// Clears all per-game globals so nothing leaks between game sessions.
// Called from both emulator_stop_game() and emulator_init().
// ---------------------------------------------------------------------------
static void ResetPerGameRuntimeState()
{
	paused = 0;
	done = 0;
	have_error = 0;
	hiscoreloaded = 0;
	frameavg = 0;
	fps_count = 0.0;
	frames = 0;

	leds_status = 0;
	osd_set_leds(0);

	x_override = 0;
	y_override = 0;

	for (int i = 0; i < 6; ++i)
		art_loaded[i] = 0;

	// Artwork enable flags are per-game; reset them so the next game starts clean.
	config.artwork = 0;
	config.bezel = 0;
	config.overlay = 0;

	game_loaded_sentinel = false;
}

// ---------------------------------------------------------------------------
// run_game
// Main per-game initialization sequence. Sets up all subsystems in order,
// then returns. The actual frame loop runs in emulator_run() which is called
// repeatedly by WinMain until done != 0.
//
// Uses a single goto-based fail path for early-exit cleanup so the teardown
// order is always consistent regardless of where initialization fails.
//
// Subsystem init order:
//   1. Driver pointers (run_a_game)
//   2. Config (setup_game_config / sanity_check_config)
//   3. ROM loading
//   4. OpenGL (init_gl - one-time only, guarded internally)
//   5. Scanlines texture (init_raster_overlay)
//   6. Raster FBO allocation (fbo_init_raster)
//   7. Artwork loading and resize
//   8. Video config (setup_video_config)
//   9. Audio (mixer_init, samples, ambient)
//  10. Input ports
//  11. VH open (raster games only)
//  12. Timers
//  13. Driver init_game()
//  14. CPU config
//  15. NVRAM load
//  16. Performance mode
// ---------------------------------------------------------------------------
void run_game(void)
{
	// Primary-monitor pixel size. GetSystemMetrics is Win32-only; the window
	// backend already knows its screen, so this goes through GetWindowSetup()'s
	// screenRect, which winmain/linux_main both populate at startup.
	const int cx = GetWindowSetup().screenRect.right  - GetWindowSetup().screenRect.left;
	const int cy = GetWindowSetup().screenRect.bottom - GetWindowSetup().screenRect.top;

	// Track which subsystems started so the fail path tears down correctly.
	bool did_init_gl = false;
	bool did_mixer_init = false;
	bool did_loaded_artwork = false;
	bool did_vh_open = false;
	bool did_timer_init = false;
	bool did_driver_init = false;

	num_samples = 0;
	errorlog = 0;
	game_loaded_sentinel = false;
	float gameAspect = 0;

	// New start attempt: forget the previous attempt's optional sample warnings
	// (a recorded fatal is process-level state and is left alone).
	procres_begin_attempt();

	auto& ws = GetWindowSetup();

	// Step 1: Bind Machine to the chosen driver.
	run_a_game(gamenum);

	// Step 2: Per-game configuration.
	setup_game_config();
	sanity_check_config();

	// Re-apply the command line debug override over the INI file.
	if (debug_override != -1)
		config.debug = debug_override;
	// Re-apply the command line rotation override over the INI file.
	if (rotation_override != -1)
		config.system_rotation = rotation_override;
	// Re-apply artwork layer overrides over the INI file.
	if (artwork_override != -1)
		config.artwork = artwork_override;
	if (bezel_override != -1)
		config.bezel = bezel_override;
	if (overlay_override != -1)
		config.overlay = overlay_override;
	if (prescale_override != -1)
		config.prescale = prescale_override;
	// Re-apply the command line renderer override over the INI file.
	if (renderer_override != -1)
	{
		config.renderer = renderer_override;
		LOG_INFO("Cmdline: renderer=%s", (config.renderer == RENDERER_VULKAN) ? "vulkan" : "opengl");
	}

	// Reset per-game rendering suppression flags.
	g_scanline_override = 0;

	LOG_INFO("Starting game: %s", Machine->gamedrv->desc);

	if (config.screenh > cy || config.screenw > cx)
		allegro_message("MESSAGE", "Warning: physical screen size smaller than config setting.");

	options.cheat = 1;
	leds_status = 0;
	osd_set_leds(0);

	// Compose driver rotation with system rotation (command-line -ror/-rol).
		// Per MAME convention, orientation flags compose with XOR, not OR.
		// FLIP is applied after SWAP_XY, so XOR gives correct results for
		// all combinations (e.g. vertical game + ror = landscape again).
	Machine->orientation = Machine->drv->rotation ^ config.system_rotation;

	LOG_INFO("Orientation: driver=0x%X system=0x%X composed=0x%X",
		Machine->drv->rotation, config.system_rotation, Machine->orientation);

	init_machine();
	reset_memory_tracking();    // must be before any ROM/memory allocations

	// Copy the driver's read-only visible_area into the running machine.
	Machine->visible_area = Machine->gamedrv->visible_area;

	// Step 3: ROM loading.
	if (Machine->gamedrv->rom)
	{
		if (load_roms(driver_rom_archive(Machine->gamedrv), driver_parent_archive(Machine->gamedrv), Machine->gamedrv->rom) == EXIT_FAILURE)
		{
			LOG_ERROR("ROM loading failed.");
			have_error = 10;
			goto fail;
		}
	}

	// Step 3b: Optional ROM decrypt/de-swizzle. Must run before vh_open
	// (Step 11) decodes the gfx regions and frees the ROMREGION_DISPOSE ones;
	// init_game() at Step 14 is too late for these transforms.
	if (Machine->gamedrv->rom_decrypt)
	{
		LOG_INFO("Running driver ROM decrypt hook...");
		Machine->gamedrv->rom_decrypt();
	}

	// Step 4: OpenGL init (guarded - only runs once per process lifetime).
	LOG_INFO("OpenGL init...");
	// init_gl() returns 0 only when no graphics API could be started; it has
	// then recorded the process result and set have_error, and there is no GL
	// state to tear down in the fail path.
	did_init_gl = (init_gl() != 0);
	if (!did_init_gl && have_error == 0) have_error = 4;
	if (have_error != 0) goto fail;

	// Step 5: Initialize the raster rendering pipeline (raster games only).
	// Creates the screen quad shader and VAO/VBO (one-time init, safe to call
	// multiple times). Vector games use the existing FBO pipeline instead.
	if (!(Machine->gamedrv->video_attributes & VIDEO_TYPE_VECTOR))
	{
		// fbo_init_raster is raw GL (gl_fbo.cpp create_fbo) outside the
		// renderer dispatch surface - only valid when the GL chain is live.
		// The Vulkan raster target arrives with the VK TEX system (Plan 3).
		if (active_renderer() == RENDERER_OPENGL)
			fbo_init_raster();
		init_raster_overlay();
	}
	else if (is_color_vector_attr(Machine->gamedrv->video_attributes))
	{
		// Color VECTOR games run the same screen effects as color raster
		// games (their tubes were ordinary shadow-mask CRTs), so the overlay
		// TEXTURE still has to be loaded here - none of the raster FBO
		// machinery above, just the effect image. Without this the texture
		// only ever appeared after picking it in the menu (which calls
		// init_raster_overlay directly), never on a fresh launch from a
		// per-game raster_effect.
		init_raster_overlay();
	}

	// Step 6: Legacy artwork loading and texture resize.
	// load_artwork creates GL textures (texture_handler.cpp load_texture ->
	// glGenTextures); with no GL context under Vulkan the first GL call would
	// kill the process. The Vulkan chain loads the same table through its own
	// texture loader instead (vkchain_load_artwork: same search order, same
	// art_loaded[]/config-flag/menu-flag bookkeeping, VkTexture uploads).
	// Vector-shot state is per game and must not leak across a game switch: the
	// DVG engines flag zero-length vectors as shot dots for every game, so a
	// stale flag would give llander's dots asteroid's shot sprite. Cleared here;
	// the artwork loaders below re-arm the texture flag when this game's art
	// list has a GAME_TEX 0 shot sprite, and the driver's video start re-arms
	// the has-shots flag (asteroid family only).
	set_game_has_shots(false);
	set_shot_texture_ready(false);

	if (Machine->gamedrv->artwork && active_renderer() == RENDERER_OPENGL)
	{
		load_artwork(Machine->gamedrv->artwork);
		did_loaded_artwork = true;
		if (have_error != 0) goto fail;
	}
	else if (Machine->gamedrv->artwork && active_renderer() == RENDERER_VULKAN)
	{
		vkchain_load_artwork(Machine->gamedrv->artwork);
	}

	// Step 7: MAME .lay layout loading (raster games only).
	// Searches external and local artwork paths for ZIP or loose .lay files.
	// Falls back to a synthetic screen-only layout if nothing is found.
	// Layout_LoadForGame bakes layout textures via glGenTextures, so it is
	// GL-only; the Vulkan chain runs the same search order and parser through
	// vkchain_load_layout -> LayoutVK_LoadForGame. Both end at the same
	// synthetic screen-only fallback when a game has no .lay.
	if (!(Machine->gamedrv->video_attributes & VIDEO_TYPE_VECTOR))
	{
		if (active_renderer() == RENDERER_OPENGL)
			Layout_LoadForGame(Machine->gamedrv);
		else if (active_renderer() == RENDERER_VULKAN)
			vkchain_load_layout(Machine->gamedrv);
	}

	// Step 8: Video configuration (bezel/crop layout, scale, offsets).
	setup_video_config();
	if (have_error != 0) goto fail;

	frameavg = 0;
	fps_count = 0.0;
	frames = 0;

	// Step 9: Audio.
	// Speaker request first - backend Init consumes it (see mixer.h).
	// [main] audio_output resolves into the three legacy keys here, in one
	// place. auto leaves them exactly as read from the ini.
	{
		int spk = config.speakers, hdmi = config.hdmi_passthrough;
		switch (config.audio_output) {
		case 1: hdmi = 1; break;                 // soundbar
		case 2: hdmi = 0; spk = 6; break;        // 5.1 surround
		case 3: hdmi = 0; spk = 2; break;        // stereo
		default: break;                          // auto: legacy keys as-is
		}
		mixer_set_audio_output(config.audio_output);
		mixer_set_output_filter(config.audio_filter);
		mixer_set_speaker_config(spk);
		mixer_set_surround_encode(config.surround_encode);
		mixer_set_hdmi_passthrough(hdmi);
	}
	mixer_init(config.samplerate, Machine->gamedrv->fps);
	did_mixer_init = true;
	if (have_error != 0) goto fail;

	// The mixer follows the DEVICE's native rate (the ini value is a request -
	// an HDMI sink typically turns 44100 into 48000). Every sound core that
	// inits later reads config.samplerate to size its per-frame buffers and
	// phase steps (pokey, ay8910, dac, sn76477, the discrete drivers...), so
	// write the granted rate back before init_game() at Step 14 - otherwise
	// the chips would synthesize one frame of 44100 into a mixer consuming
	// one frame of 48000. In-memory only; the ini file is not rewritten.
	if (const int granted = mixer_get_output_rate();
		granted > 0 && granted != config.samplerate)
	{
		LOG_INFO("Audio device runs at %d Hz (ini asked %d) - sound cores will follow",
		         granted, config.samplerate);
		config.samplerate = granted;
	}

	// -wavwrite: record the whole session's audio. Started here because the
	// backend (and its granted rate) must exist; stopped by mixer_end().
	if (config.wavwrite)
	{
		char wavpath[sizeof(config.wavwrite_path)];
		if (config.wavwrite_path[0] != '\0')
			snprintf(wavpath, sizeof(wavpath), "%s", config.wavwrite_path);
		else
			snprintf(wavpath, sizeof(wavpath), "%s.wav", Machine->gamedrv->name);

		if (!mixer_wavwrite_start(wavpath))
			LOG_ERROR("-wavwrite: could not start audio capture to '%s'", wavpath);
	}

	// Apply initial volume settings from config. This also sets the g_lastAppliedMainVol255
	AAE_ApplyAudioVolumesFromConfig(1);

	// Per-game sample volume declared by the driver (AAE_DRIVER_SAMPLES second
	// argument), linear, SAMPLE group only. mixer_init reset it to 255.
	mixer_set_driver_sample_volume(Machine->gamedrv->sample_volume);

	// Load game samples from the driver's game_samples list. These are typically
	// used for discrete sound effects or voice samples. Music is usually streamed
	// from ROM or loaded as artwork assets instead, but there are exceptions.
	if (Machine->gamedrv->game_samples)
	{
		load_samples_batch(Machine->gamedrv->game_samples);
		if (have_error != 0) goto fail;
	}
	LOG_INFO("Samples loaded: %d", num_samples);

	// Load optional ambient audio (flyback, psnoise, hiss) from samples\aae.zip.
	load_ambient_samples();

	setup_ambient(VECTOR);
	if (have_error != 0) goto fail;

	// Step 10: Input ports.
	LOG_INFO("Loading input port settings...");
	load_input_port_settings();
	if (have_error != 0) goto fail;

	// Step 11: VH open (raster games only - sets up color/palette tables).
	if (!(Machine->gamedrv->video_attributes & VIDEO_TYPE_VECTOR))
	{
		vh_open();
		did_vh_open = true;
		if (have_error != 0) goto fail;
	}

	// Step 12: Compute game dimensions and update window aspect ratio.
	Layout_InitGameDimensions();
	gameAspect = Layout_ComputeGameAspect();
	{
		// Menu GAME ASPECT override ("AUTO" = keep the natural computed
		// aspect). Loaded per-game from the game ini, globally from aae.ini.
		{
			const float menuAspect = aspect_from_string(config.game_aspect);
			if (menuAspect > 0.0f)
			{
				LOG_INFO("Step 12: menu GAME ASPECT override: %s (%.3f, game was %.3f)",
					config.game_aspect, menuAspect, gameAspect);
				gameAspect = menuAspect;
			}
		}

		// User aspect override: INI use_aspect=1 with aspect_ratio, or
		// command-line -aspect N:M. Command line wins over INI (handled
		// in winmain.cpp ParseCommandLineArgs). This overrides the
		// game-computed aspect entirely.
		// When aspectOverrideActive is false (the default), every game
		// uses its natural computed aspect — yiear gets its narrow window,
		// rotated games get portrait, etc. Nothing changes.
		if (ws.aspectOverrideActive && ws.aspectRatio > 0.0f)
		{
			LOG_INFO("Step 12: user aspect override: %.3f (game was %.3f)", ws.aspectRatio, gameAspect);
			gameAspect = ws.aspectRatio;
		}

		// Every game, sideways vector games included, takes its computed
		// aspect (3:4 portrait for sideways vector games, 4:3 when -ror/-rol
		// turns it). Cabinet art is drawn at true aspect around that canvas
		// (cabinet_quad.h) and spills into the side areas as "wings", so a
		// bezel no longer forces a 4:3 window. WindowUtil_UpdateAspect also
		// re-fits screen_rect for THIS game.
		if (gameAspect > 0.0f)
			WindowUtil_UpdateAspect(gameAspect);
	}

	// Step 13: Timers (must exist before init_game()).
	mclock::begin_game();   // DISPLAY SYNC starts at board speed; the driver's init opts in
	timer_init();
	did_timer_init = true;
	if (have_error != 0) goto fail;

	// Step 14: Driver-specific initialization.
	// Clear the composite defocus/whiteout level first: only Star Wars ever
	// sets it, so without this a level left over from a mid-explosion exit
	// would follow us into the next game.
	Fuzz_Set(0.0f);
	// Same idea for the generic sound command latches: a byte left over from
	// the previous game must not replay as a command into this one.
	soundlatch_reset_all();
	Machine->gamedrv->init_game();
	mclock::after_init();   // board speed: the 246.09375 Hz interrupt timer (machine_clock.h)
	did_driver_init = true;
	if (have_error != 0) goto fail;

	// Step 15: CPU configuration.
	init_cpu_config();
	if (have_error != 0) goto fail;

	hiscoreloaded = 0;

	// Step 16: NVRAM load.
	if (Machine->gamedrv->nvram_handler)
	{
		void* f = osd_fopen(Machine->gamedrv->name, 0, OSD_FILETYPE_NVRAM, 0);
		(*Machine->gamedrv->nvram_handler)(f, 0);
		if (f) osd_fclose(f);
		if (have_error != 0) goto fail;
	}

	LOG_INFO("--- Game init complete ---");

	// Step 17: Apply process/thread priority for game performance.
	SetGamePerformanceMode(config);

	game_loaded_sentinel = true;
	return;

fail:
	// -------------------------------------------------------------------------
	// Centralized cleanup. All paths converge here on any init failure.
	// Tear down in reverse init order; each step is guarded so it is safe
	// to call even if that step never started.
	// -------------------------------------------------------------------------
	game_loaded_sentinel = false;

	LOG_INFO("run_game FAIL: game=%d (%s) have_error=%d",
		gamenum,
		(Machine && Machine->gamedrv && Machine->gamedrv->name) ? Machine->gamedrv->name : "UNKNOWN",
		have_error);

	// Record the process result BEFORE the cleanup below (which resets state
	// and may itself log more failures). A specific cause recorded closer to
	// the origin (ROM loader, config check, renderer init) wins; this only
	// fills in when nothing did. Internal have_error values are not exit codes.
	if (!procres_has_fatal())
	{
		const char* gname = (Machine && Machine->gamedrv && Machine->gamedrv->name) ? Machine->gamedrv->name : "UNKNOWN";
		if (have_error == 10)
			procres_fatal(AAE_EXIT_MISSING_FILES, "AAE: unable to start game \"%s\": required ROM files unavailable.", gname);
		else if (have_error == 3)
			procres_fatal(AAE_EXIT_INVALID_CONFIG, "AAE: unable to start game \"%s\": invalid configuration", gname);
		else
			procres_fatal(AAE_EXIT_FATAL, "AAE: unable to start game \"%s\": initialization failed (internal error %d)", gname, have_error);
	}

	done = 1;

	save_input_port_settings();

	if (did_driver_init && Machine && Machine->gamedrv && Machine->gamedrv->end_game)
		Machine->gamedrv->end_game();

	if (Machine && Machine->input_ports)
	{
		free(Machine->input_ports);
		Machine->input_ports = nullptr;
		LOG_INFO("Input ports freed (fail path).");
	}

	free_cpu_memory();
	free_all_memory_regions();

	if (did_mixer_init)
		mixer_end();

	if (did_init_gl)
	{
		shutdown_raster_overlay();
		// fbo_shutdown_raster / destroy_all_textures issue raw glDelete*
		// calls outside the dispatch surface - GL chain only.
		if (active_renderer() == RENDERER_OPENGL)
		{
			fbo_shutdown_raster();
			destroy_all_textures();
		}
	}

	FrameLimiter::Shutdown();

	LOG_INFO("run_game: cleanup complete, returning to caller.");
}

// ---------------------------------------------------------------------------
// msg_loop
// Per-frame input handler for emulator-level hotkeys.
// Called at the start of emulator_run() before any game logic runs.
//
// Handles: pause, FPS toggle, snapshot, throttle, exit confirm dialog,
// menu toggle, cascading ESC/cancel, and menu navigation.
//
// All exit/cancel actions support both keyboard AND joystick:
//   - Select (menu):    OSD_KEY_UI_SELECT  or  A button only (button 0)
//   - Select (confirm): OSD_KEY_UI_SELECT  or  A button or Start (button 0 or 7)
//   - Cancel:           OSD_KEY_CANCEL     or  JOY_COMBO_ESC (LS + Back)
//   - Back (menu only): B button (button 1)
//   - Menu:             OSD_KEY_CONFIGURE  or  JOY_COMBO_MENU (LS + Start)
//   - Pause:            OSD_KEY_P          or  JOY_COMBO_PAUSE (Start + Back)
// ---------------------------------------------------------------------------
void msg_loop(void)
{
	// The first-run notice owns every key and button while it is up: the press
	// that dismisses it must not also toggle the menu, pause, or exit. The
	// panel does its own polling from video_loop().
	if (first_run_notice_active())
		return;

	// The controller guide owns input the same way while it is up.
	if (controller_help_active())
		return;

	// The Quick Setup walkthrough (and its folder picker) owns input too.
	if (setup_wizard_active())
		return;

	// Joystick routes to the menu, pause and back that need no keyboard and
	// no gamepad chord: a joystick button bound to the function in JOY CONFIG
	// (GLOBAL), or the cabinet Start 1 shift layer (Start 1 + stick right /
	// stick down / Start 2 -- see cab_shift.h). Both are polled once here and
	// give one pulse per press. They are masked while the menu is capturing a
	// button for a binding, so the button being bound does not also act.
	osd_ui_joy_poll();
	osd_cab_shift_poll();
	const CabShiftOut& cab = *osd_cab_shift();
	const bool uiJoyBlocked = get_menu_status() && menu_is_polling();
	const bool joyUiPause  = !uiJoyBlocked && (osd_ui_joy_pressed(IPT_UI_PAUSE) || cab.pause);
	const bool joyUiMenu   = !uiJoyBlocked && (osd_ui_joy_pressed(IPT_UI_CONFIGURE) || cab.menu);
	const bool joyUiCancel = !uiJoyBlocked && (osd_ui_joy_pressed(IPT_UI_CANCEL) || cab.cancel);

	if (osd_key_pressed_memory(OSD_KEY_RESET_MACHINE))
		cpu_reset(0);

	// Pause: keyboard P  -OR-  joystick Start + Back  -OR-  the routes above
	if (osd_key_pressed_memory(OSD_KEY_P) ||
		joystick_check_combo(0, JOY_COMBO_PAUSE) || joyUiPause)
	{
		if (get_menu_status() == 0)
		{
			paused ^= 1;
			if (paused) pause_audio(); else restore_audio();
		}
	}

	if (osd_key_pressed_memory(OSD_KEY_SHOW_FPS))
		show_fps ^= 1;

	if (osd_key_pressed_memory(OSD_KEY_SNAPSHOT))
		snapshot();

	if (osd_key_pressed_memory(OSD_KEY_THROTTLE))
	{
		throttle ^= 1;
		frameavg = 0;
		fps_count = 0;
		// Unthrottled always needs vsync off, but throttled must NOT force it
		// back on: FIFO paces to the display refresh and overrides the game's
		// own fps (see the note at VK_Init in vulkan_renderer.cpp). Honor the
		// user's setting instead and let FrameLimiter do the pacing.
		emulator_apply_vsync_setting();
	}

	// F9 toggles mouse capture (pointer confine + cursor hide).
	//
	// This lives here rather than in the Win32 message pump because Linux takes
	// all keyboard input from evdev and never routes keys through the window
	// event loop - see the note at the top of linux_window.h. A WndProc hotkey
	// is structurally invisible on that backend, which is why F9 did nothing
	// there. osd_key_pressed_memory is edge-triggered, so this also stops a held
	// F9 from flapping capture on every auto-repeat the way WM_KEYDOWN did.
	if (osd_key_pressed_memory(OSD_KEY_F9))
		GetSystemWindow().EnableCursorClip(!GetWindowSetup().cursorClipEnabled);

	// ALT+ENTER toggles borderless fullscreen, matching WndProc's WM_SYSKEYDOWN
	// handler on Windows. As with F9 above, Linux keyboard input never reaches a
	// window event loop, so the toggle has to live here. Windows is excluded:
	// WndProc already handles it, and both firing on the same keystroke would
	// toggle twice - visibly doing nothing.
	//
	// ALT level-check first: the && short-circuit keeps the ENTER edge memory
	// unpolled on a plain ENTER, so menu select keeps its edge. When ALT is held,
	// this runs before the menu code and consumes the ENTER edge, so ALT+ENTER
	// toggles fullscreen without also selecting whatever the menu has focused.
#ifndef _WIN32
	if (osd_key_pressed(OSD_KEY_ALT) && osd_key_pressed_memory(OSD_KEY_ENTER))
		GetSystemWindow().ToggleBorderlessFullscreen();
#endif

	// -------------------------------------------------------------------------
	// Exit confirmation dialog input handling.
	// When the confirm dialog is active, we consume all navigation and
	// selection input here and return early so nothing else fires this frame.
	//
	// Joystick support mirrors the menu navigation pattern:
	//   - A button or Start button acts as UI_SELECT (confirm)
	//   - LS + Back combo acts as CANCEL (dismiss dialog)
	//   - Left stick / D-pad left/right moves the highlight
	//
	// Start is permitted here as a confirm because the menu combo (LS + Start)
	// cannot fire while the dialog is consuming all input, so there is no
	// risk of Start accidentally reopening the menu.
	// -------------------------------------------------------------------------
	if (g_exitConfirmActive)
	{
		// Read joystick directional state for left/right navigation.
		// Use Check_Input for proper repeat timing on the stick.
		// The pad is Player 1's, not raw joy[0] (see osd_menu_joy_index).
		const JOYSTICK_INFO& mj = joy[osd_menu_joy_index()];
		// osd_menu_dir_pressed also reads the hat on raw (non-gamepad) devices.
		const bool joyLeft = Check_Input(JOY_INPUT_LEFT, osd_menu_dir_pressed(OSD_JOY_LEFT)) != 0;
		const bool joyRight = Check_Input(JOY_INPUT_RIGHT, osd_menu_dir_pressed(OSD_JOY_RIGHT)) != 0;

		// A button (0) or Start (7) for select in the confirm dialog.
		// Start is safe here because the dialog consumes all input this frame.
		// Not with the cabinet shift layer on, though: there the dialog is
		// reached by Start 1 + Start 2, button 7 is commonly Start 2, and it is
		// still held when the dialog appears -- it would confirm YES at once.
		const bool startSelects = (mj.button[7].b != 0) && !osd_cab_shift_active();
		const bool joySelect = KeyFlip(JOY_INPUT_SELECT,
			(mj.button[0].b != 0) || startSelects) != 0;

		// Left/Right move the highlight between YES (0) and NO (1).
		if (osd_key_pressed_memory(OSD_KEY_UI_LEFT) || joyLeft ||
			osd_key_pressed_memory(OSD_KEY_UI_RIGHT) || joyRight)
		{
			g_exitConfirmSel ^= 1;  // toggle between 0 and 1
		}

		// Enter / A button / Start confirms the highlighted choice.
		if (osd_key_pressed_memory(OSD_KEY_UI_SELECT) || joySelect)
		{
			if (g_exitConfirmSel == 0)
			{
				// YES selected - perform the exit action that originally triggered
				// the dialog (same logic as the un-guarded path below).
				g_exitConfirmActive = 0;
				const int guiIdx = FindGuiGameIndex();
				if (guiIdx >= 0 && gamenum != guiIdx && !started_from_command_line)
					RequestReturnToGui("CONFIRM_EXIT");
				else
					done = 1;
			}
			else
			{
				// NO selected - dismiss the dialog, resume normally.
				g_exitConfirmActive = 0;
			}
		}

		// ESC/Cancel or joystick LS+Back always dismisses without exiting.
		if (osd_key_pressed_memory(OSD_KEY_CANCEL) ||
			joystick_check_combo(0, JOY_COMBO_ESC) || joyUiCancel)
		{
			g_exitConfirmActive = 0;
		}

		// While the dialog is up, do not process any other input this frame.
		return;
	}

	// -------------------------------------------------------------------------
	// Menu toggle: keyboard Tab (OSD_KEY_CONFIGURE)  -OR-  joystick LS + Start
	// -------------------------------------------------------------------------
	if (osd_key_pressed_memory(OSD_KEY_CONFIGURE) ||
		joystick_check_combo(0, JOY_COMBO_MENU) || joyUiMenu)
	{
		int newStatus = get_menu_status() ^ 1;
		set_menu_status(newStatus);

		// Reset the menu-open input guard so stick deflection from the
		// combo press does not immediately trigger menu navigation.
		// (The guard counter lives in the menu navigation block below.)
	}

	// -------------------------------------------------------------------------
	// Cascading ESC / cancel: keyboard ESC  -OR-  joystick LS + Back
	//
	// Behavior depends on context:
	//   1. Menu is open and at a sub-level (>100): collapse to top level
	//   2. Menu is open at top level: close the menu
	//   3. Menu is closed, playing a game launched from GUI:
	//      return to GUI (no confirm needed, not actually exiting)
	//   4. Menu is closed, at GUI or launched from command line:
	//      exit the emulator (with optional confirm dialog)
	// -------------------------------------------------------------------------
	// While the menu is waiting for a key/button (PRESS KEY/BUTTON OR ESC TO
	// CANCEL), keyboard ESC belongs to MenuManager::PollInput, which runs later
	// this frame from do_the_menu() and treats it as "cancel the capture" only.
	// Consuming the ESC edge here would navigate back a level as well (and
	// clear the capture before PollInput could see the key), so the edge is
	// left unread. Snapshotted before anything below can change it; the pad
	// shortcuts in the menu block use it too.
	const bool menuPollingAtStart = get_menu_status() && menu_is_polling();

	if ((!menuPollingAtStart && osd_key_pressed_memory(OSD_KEY_CANCEL)) ||
		joystick_check_combo(0, JOY_COMBO_ESC) || joyUiCancel)
	{
		if (get_menu_status())
		{
			// In menu: back up one level, or close the menu from the root.
			// menu_navigate_back() is parent-aware: the monitor setup
			// submenus return to VIDEO SETUP rather than the main menu.
			if (get_menu_level() > 100)
				menu_navigate_back();
			else
			{
				set_menu_level_top();
				set_menu_status(0);
			}
		}
		else
		{
			// Outside menu: decide whether this is an exit or a return-to-GUI.
			const int guiIdx = FindGuiGameIndex();
			const bool wouldExit = (guiIdx < 0 || gamenum == guiIdx || started_from_command_line);

			if (wouldExit && config.confirm_exit)
			{
				// Show the YES/NO overlay instead of exiting immediately.
				g_exitConfirmActive = 1;
				g_exitConfirmSel = 0;  // default highlight: YES
			}
			else if (wouldExit)
			{
				done = 1;  // confirm_exit disabled - exit straight away
			}
			else
			{
				// Return to GUI (no confirm needed - not actually exiting).
				RequestReturnToGui("CANCEL");
			}
		}
	}

	// -------------------------------------------------------------------------
	// Menu navigation (only active when the menu is visible).
	// Uses Check_Input for joystick acceleration/repeat timing and
	// KeyFlip for single-pulse button detection.
	// -------------------------------------------------------------------------
	if (get_menu_status())
	{
		// Suppress navigation for a few frames after menu open to avoid
		// stick deflection from the combo press triggering movement.
		// The counter resets each time the menu is opened (toggled on).
		static int  s_menuOpenGuard = 0;
		static bool s_wasMenuOpen = false;

		const bool menuOpen = (get_menu_status() != 0);
		if (menuOpen && !s_wasMenuOpen)
			s_menuOpenGuard = 0;  // menu just opened: reset guard
		s_wasMenuOpen = menuOpen;

		if (s_menuOpenGuard < 6)
		{
			++s_menuOpenGuard;
			return;
		}

		// Run joystick directional state through Check_Input for proper
		// acceleration and repeat timing - same system used by the GUI driver.
		// Slots JOY_INPUT_UP/DOWN/LEFT/RIGHT/SELECT/BACK are reserved for
		// menu joystick navigation (see inptport.h).
		//
		// The pad is Player 1's, not raw joy[0] (see osd_menu_joy_index).
		//
		// While a key/button capture is waiting the pad's menu shortcuts must do
		// nothing: B in particular is a button the user may want to BIND, and
		// "back" would abort the capture and leave the submenu. The functions
		// below are still called every frame, deliberately - Check_Input and
		// KeyFlip keep per-slot edge/repeat state, and skipping them would leave
		// a B that is still held after being bound looking like a fresh press on
		// the first frame after the capture ends. Their results are then masked
		// out. The mask covers "was polling at the start of this frame OR is
		// polling now" so the frame the capture ends (and the frame it starts,
		// when select begins it mid-block) is ignored too.
		const JOYSTICK_INFO& mj = joy[osd_menu_joy_index()];
		// cab.swallow: Start 1 is being held as the cabinet shift key. The
		// stick push that opened the menu (Start 1 + right) is still down
		// then and must not also change the first row's value.
		const bool padMenuBlocked = menuPollingAtStart || menu_is_polling() || cab.swallow;
		// osd_menu_dir_pressed also reads the hat on raw (non-gamepad) devices.
		const bool joyUp = Check_Input(JOY_INPUT_UP, osd_menu_dir_pressed(OSD_JOY_UP)) != 0 && !padMenuBlocked;
		const bool joyDown = Check_Input(JOY_INPUT_DOWN, osd_menu_dir_pressed(OSD_JOY_DOWN)) != 0 && !padMenuBlocked;
		const bool joyLeft = Check_Input(JOY_INPUT_LEFT, osd_menu_dir_pressed(OSD_JOY_LEFT)) != 0 && !padMenuBlocked;
		const bool joyRight = Check_Input(JOY_INPUT_RIGHT, osd_menu_dir_pressed(OSD_JOY_RIGHT)) != 0 && !padMenuBlocked;

		// A button (0) only for select inside the menu.
		// Start (7) is intentionally excluded here - it is reserved for the
		// LS + Start combo that opens/closes the menu, and allowing it as a
		// bare select would make it too easy to accidentally confirm items
		// when attempting to close the menu with the combo.
		const bool joySelect = KeyFlip(JOY_INPUT_SELECT,
			mj.button[0].b != 0) != 0 && !padMenuBlocked;

		// B button (1) acts as Back/ESC within the menu only.
		// Uses KeyFlip so it fires once per press rather than every frame.
		const bool joyBack = KeyFlip(JOY_INPUT_BACK,
			mj.button[1].b != 0) != 0 && !padMenuBlocked;

		// Shoulder buttons step through the tabs from anywhere in a tab's
		// list. Gamepad-class devices only: on an arcade encoder buttons 5
		// and 6 are ordinary play buttons. A cabinet reaches the tabs by
		// pushing up past the first row instead.
		const bool isPad = (mj.is_gamepad != 0);
		const bool tabPrev = KeyFlip(JOY_INPUT_TAB_PREV, isPad && mj.button[4].b != 0) != 0 && !padMenuBlocked;
		const bool tabNext = KeyFlip(JOY_INPUT_TAB_NEXT, isPad && mj.button[5].b != 0) != 0 && !padMenuBlocked;
		if (tabPrev) menu_change_tab(-1);
		if (tabNext) menu_change_tab(1);

		// Cabinets with only left/right on the stick (Asteroids layout): the
		// keys bound to P1 Button 1 / Button 2 move down / up, with the same
		// repeat as the stick, and the spinner (P1 mouse X) moves a row per
		// small turn, right = down. Nothing else in the menu uses those keys.
		// Not while a capture waits (the key is being bound) and not on a
		// mouse's page, whose MOVEMENT row is showing the spinner.
		const bool b1Down = Check_Input(JOY_INPUT_MENU_B1,
			osd_key_pressed(input_type_key(IPT_BUTTON1 | IPF_PLAYER1))) != 0 && !padMenuBlocked;
		const bool b2Up = Check_Input(JOY_INPUT_MENU_B2,
			osd_key_pressed(input_type_key(IPT_BUTTON2 | IPF_PLAYER1))) != 0 && !padMenuBlocked;
		static int s_menuDial = 0;
		int dialSteps = input_ui_dial_steps(&s_menuDial);
		if (padMenuBlocked || menu_mouse_page_open()) dialSteps = 0;

		if (osd_key_pressed_memory_repeat(OSD_KEY_UI_UP, 4) || joyUp || b2Up)     change_menu_level(0);
		if (osd_key_pressed_memory_repeat(OSD_KEY_UI_DOWN, 4) || joyDown || b1Down) change_menu_level(1);
		for (; dialSteps > 0; --dialSteps) change_menu_level(1);
		for (; dialSteps < 0; ++dialSteps) change_menu_level(0);

		// LEFT/RIGHT: keyboard uses hold-to-ramp, joystick uses Check_Input ramp.
		static int left_hold = 0, left_counter = 0;
		static int right_hold = 0, right_counter = 0;

		const bool left_key_down = (osd_key_pressed(OSD_KEY_UI_LEFT) != 0);
		const bool right_key_down = (osd_key_pressed(OSD_KEY_UI_RIGHT) != 0);

		if (!left_key_down) { left_hold = 0; left_counter = 0; }
		if (!right_key_down) { right_hold = 0; right_counter = 0; }

		// Joystick left handled entirely by Check_Input (has its own ramp).
		if (joyLeft)
		{
			change_menu_item(0);
		}
		else if (osd_key_pressed_memory(OSD_KEY_UI_LEFT))
		{
			change_menu_item(0);
			left_hold = left_counter = 0;
		}
		else if (left_key_down)
		{
			++left_hold;
			if (left_hold > 10)
			{
				int div = (left_hold > 45) ? 2 : (left_hold > 25) ? 3 : 5;
				if ((++left_counter % div) == 0) change_menu_item(0);
			}
		}

		// Joystick right handled entirely by Check_Input (has its own ramp).
		if (joyRight)
		{
			change_menu_item(1);
		}
		else if (osd_key_pressed_memory(OSD_KEY_UI_RIGHT))
		{
			change_menu_item(1);
			right_hold = right_counter = 0;
		}
		else if (right_key_down)
		{
			++right_hold;
			if (right_hold > 10)
			{
				int div = (right_hold > 45) ? 2 : (right_hold > 25) ? 3 : 5;
				if ((++right_counter % div) == 0) change_menu_item(1);
			}
		}

		if (osd_key_pressed_memory(OSD_KEY_UI_SELECT) || joySelect)
			select_menu_item();

		// -------------------------------------------------------------------------
		// B button Back: collapse sub-menus or close the menu entirely.
		// Mirrors exactly what keyboard ESC does when the menu is open.
		// Only reachable here (inside get_menu_status() block) so it cannot
		// accidentally trigger an exit when the menu is closed.
		// -------------------------------------------------------------------------
		// Re-checked: the select above can start a capture this very frame, and a
		// B pressed together with A must not back out of the row just entered.
		if (joyBack && !menu_is_polling())
		{
			if (get_menu_level() > 100)
			{
				// In a sub-menu: back up one level (parent-aware, matches ESC).
				menu_navigate_back();
			}
			else
			{
				// Already at the top menu level: close the menu entirely.
				set_menu_level_top();
				set_menu_status(0);
			}
		}
	}
}

// ---------------------------------------------------------------------------
// emulator_exit_from_menu
// The menu's EXIT GAME / EXIT AAE row. Closes the menu and then does exactly
// what Cancel does in msg_loop with the menu closed: return to the game list
// from a game that was launched from it, otherwise exit -- through the YES/NO
// dialog when confirm_exit is on. It gives a cabinet a way out that needs no
// key and no chord.
// ---------------------------------------------------------------------------
void emulator_set_paused(int on)
{
	const int want = on ? 1 : 0;
	if (paused == want) return;
	paused = want;
	if (paused) pause_audio(); else restore_audio();
}

void emulator_exit_from_menu()
{
	set_menu_level_top();
	set_menu_status(0);

	const int guiIdx = FindGuiGameIndex();
	const bool wouldExit = (guiIdx < 0 || gamenum == guiIdx || started_from_command_line);

	if (wouldExit && config.confirm_exit)
	{
		g_exitConfirmActive = 1;
		g_exitConfirmSel = 0;  // default highlight: YES
	}
	else if (wouldExit)
	{
		done = 1;
	}
	else
	{
		RequestReturnToGui("MENU_EXIT");
	}
}

// ---------------------------------------------------------------------------
// emulator_run
// Per-frame update function. Called once per frame from WinMain's message
// loop. Drives the full emulation cycle: input -> CPU -> video -> audio.
//
// NOTE: All ESC/cancel/exit logic is now unified in msg_loop() above.
// The old duplicate OSD_KEY_ESC check that lived here has been removed
// because msg_loop() already handles OSD_KEY_CANCEL (which maps to ESC)
// with full joystick combo support and confirm_exit dialog integration.
// ---------------------------------------------------------------------------
void emulator_run()
{
	// Handle hotkeys (pause, throttle, menu, ESC, etc.) before any game logic.
	msg_loop();

	// If msg_loop() triggered an exit or game switch, bail out immediately.
	if (done)
		return;

	static double s_lastAudioMs = 0.0;
	const double  nowMs = TimerGetTimeMS();

	chrono::steady_clock::time_point begin;
	if (config.debug_profile_code)
	{
		begin = chrono::steady_clock::now();
		LOG_INFO("Frame start");
	}

	// Try to load the high score table if not yet done.
	if (hiscoreloaded == 0 && Machine->gamedrv->hiscore_load)
		hiscoreloaded = (*Machine->gamedrv->hiscore_load)();

	// For vector games, prepare the FBO render target before CPU/game runs.
	// Raster games also call set_render() now -- it binds fbo_raster with the
	// correct Y-down ortho so raster_poly_update() lands in the right place.
	set_render();

	// ALWAYS poll inputs so that hotkeys, menu, and joystick mapping
	// continue to function even when the game is paused.
	if (have_error == 0)
	{
		update_input_ports();
		osd_poll_joysticks();
	}

	if (!paused && have_error == 0)
	{
		if (config.debug_profile_code) LOG_INFO("CPU run");

		cpu_run();

		if (Machine->gamedrv->run_game)
			Machine->gamedrv->run_game();
	}

	// Complete rendering and present to the screen.
	// render() dispatches to final_render() (vector) or final_render_raster()
	// (raster) which handles all compositing, artwork, overlays, and the blit.
	render();

	inputport_vblank_end();
	cpu_clear_cyclecount_eof();

	if (config.debug_profile_code)
	{
		auto diff = chrono::steady_clock::now() - begin;
		LOG_INFO("Frame time (pre-throttle): %.3f ms",
			chrono::duration<double, milli>(diff).count());
	}

	GLSwapBuffers();

	if (throttle)
	{
		FrameLimiter::Throttle();
		mixer_update();
	}
	else
	{
		// Uncapped (benchmark) mode: cap audio servicing to ~60 Hz.
		if ((nowMs - s_lastAudioMs) >= (1000.0 / 60.0))
		{
			mixer_update();
			s_lastAudioMs = nowMs;
		}
	}

	// Rolling FPS average (skip first 60 frames while things settle).
	const double now = TimerGetTimeMS();
	if (frames > 60)
	{
		++frameavg;
		if (frameavg > 10000) { frameavg = 0; fps_count = 0.0; }
		const double dt = now - g_lastFrameTimestampMs;
		if (dt > 0.0) fps_count += 1000.0 / dt;
	}
	g_lastFrameTimestampMs = now;

	if (++frames > 0x0fffffff) frames = 0;

	if (config.debug_profile_code) LOG_INFO("Frame end");
}

// ---------------------------------------------------------------------------
// emulator_init
// Entry point called from WinMain. Parses command-line arguments, selects
// the starting game (or GUI), and kicks off the first run_game() call.
// ---------------------------------------------------------------------------
void emulator_init(int argc, char** argv)
{
	os_init_input();

	const auto& reg = aae::AllDrivers();
	num_games = static_cast<int>(reg.size());
	LOG_INFO("Registered drivers: %d", num_games);

	// Resolve the GUI driver index at runtime (not hardcoded).
	g_guiGameIndex = -1;
	{
		const AAEDriver* guiDrv = aae::FindDriverByName("gui");
		if (guiDrv)
		{
			for (int i = 0; i < (int)reg.size(); ++i)
			{
				if (reg[i] == guiDrv) { g_guiGameIndex = i; break; }
			}
		}
	}

	if (g_guiGameIndex < 0)
	{
		LOG_INFO("WARNING: GUI driver not found. Defaulting to gamenum=0.");
		gamenum = 0;
	}
	else
	{
		gamenum = g_guiGameIndex;
	}

	// Log the desktop resolution, but do NOT write it into config.screenw/h.
	// screenw/screenh now keep their ini-loaded
	// meaning: 0 = AUTO window sizing, positive = exact window client size.
	int horizontal = 0, vertical = 0;
	GetDesktopResolution(horizontal, vertical);
	LOG_INFO("Desktop resolution: %d x %d", horizontal, vertical);

	game_loaded_sentinel = false;

	// Parse -debug flag early so it is active before run_game() starts.
	// Minimal, correct parsing for "-debug [0|1]".
	// -debug       => config.debug = 1
	// -debug 0/1   => config.debug = 0/1

	bool bad_cmdline = false;
	for (int i = 1; i < argc; ++i)
	{
		if (!argv[i]) continue;
		const std::string arg = to_lowercase(argv[i]);
		if (arg == "-debug")
		{
			int val = 1;
			if (i + 1 < argc && argv[i + 1] &&
				(std::strcmp(argv[i + 1], "0") == 0 || std::strcmp(argv[i + 1], "1") == 0))
			{
				val = (argv[i + 1][0] == '1') ? 1 : 0;
			}
			config.debug = val;
			debug_override = val;
		}
		else if (arg == "-renderer")
		{
			const char* rv = (i + 1 < argc && argv[i + 1]) ? argv[i + 1] : "";
			const std::string val = to_lowercase(rv);
			if (val == "vulkan")      renderer_override = RENDERER_VULKAN;
			else if (val == "opengl") renderer_override = RENDERER_OPENGL;
			else
			{
				LOG_INFO("-renderer: unknown value '%s' (use opengl|vulkan)", rv);
				procres_fatal(AAE_EXIT_INVALID_CONFIG,
					"AAE: invalid value \"%s\" for -renderer (allowed: opengl, vulkan)", rv);
				bad_cmdline = true;
			}
		}
	}

	if (bad_cmdline)
	{
		// No game is started; the entry point unwinds and returns the result.
		done = 1;
		return;
	}

	// Parse rotation flags early as global options, so they work regardless of
	// whether a game name was supplied on the command line.
	//   aae -ror             => rotate right at the GUI
	//   aae quantum -ror     => rotate right at the game
	// Without this, -ror/-rol would only be picked up by gameparse(), which
	// only runs when a known game name appears on the command line.
	for (int i = 1; i < argc; ++i)
	{
		if (!argv[i]) continue;
		const std::string arg = to_lowercase(argv[i]);
		if (arg == "-ror")      rotation_override = ROT90;
		else if (arg == "-rol")      rotation_override = ROT270;
		else if (arg == "-norotate") rotation_override = ROT0;
	}

	// Find the game token BEFORE any lowercasing (option arity is judged on the
	// original tokens), and keep its original spelling for diagnostics.
	const int gameArgIndex = aae_find_game_arg(argc, argv);
	const std::string gameArgOriginal = (gameArgIndex >= 0) ? std::string(argv[gameArgIndex]) : std::string();

	// Normalize option names and the game name to lowercase before further
	// parsing. Option VALUES (a -wavwrite path, an -aspect, a monitor id...) are
	// left exactly as given so their case and UTF-8 survive.
	for (int i = 1; i < argc; ++i)
	{
		if (!argv[i]) continue;
		if (i == gameArgIndex)
		{
			toLowerCase(argv[i]);
		}
		else if (argv[i][0] == '-' || argv[i][0] == '/')
		{
			const int valueTokens = aae_option_value_count(argc, argv, i);
			toLowerCase(argv[i] + 1);   // skip the dash/slash prefix
			i += valueTokens;           // leave the option's value untouched
		}
	}

	// Handle global utility options that do not require a game to be loaded.
	// These run before any game is selected and exit immediately when done.
	for (int i = 1; i < argc; ++i)
	{
		if (!argv[i]) continue;

		if (std::strcmp(argv[i], "-listromstotext") == 0)
		{
			LOG_INFO("Listing all ROMs to text...");
			list_all_roms();
			emulator_exit_now(0);
		}

		if (std::strcmp(argv[i], "-listallgames") == 0)
		{
			LOG_INFO("Listing all games to text...");
			list_all_games();
			emulator_exit_now(0);
		}
	}

	// Pick the first non-option token as the game name (if any).
	// If none is found, the GUI will start instead.
	// (gameArgIndex was found above, with option values skipped.)
	const char* gameArg = (gameArgIndex >= 0) ? argv[gameArgIndex] : nullptr;

	started_from_command_line = 0;

	if (gameArg)
	{
		LOG_INFO("Game argument: %s (argv[%d])", gameArg, gameArgIndex);
		for (int i = 0; i < num_games; ++i)
		{
			if (reg[i] && reg[i]->name && std::strcmp(gameArg, reg[i]->name) == 0)
			{
				gamenum = i;
				started_from_command_line = 1;
				break;
			}
		}
		// Not a game name as given: a frontend may pass the ROM set's path
		// (D:\RetroBat\roms\aae\asteroid.zip). Try the name in it. The ROMs
		// are still loaded from mame_rom_path / roms, not from that folder.
		if (!started_from_command_line)
		{
			const std::string fromPath = aae_game_name_from_arg(gameArg);
			if (!fromPath.empty() && fromPath != gameArg)
			{
				for (int i = 0; i < num_games; ++i)
				{
					if (reg[i] && reg[i]->name && fromPath == reg[i]->name)
					{
						gamenum = i;
						started_from_command_line = 1;
						LOG_INFO("Game argument is a path: using game '%s'", reg[i]->name);
						break;
					}
				}
			}
		}
		if (!started_from_command_line)
		{
			// An explicit game that does not exist is an error for whoever
			// launched us, not a cue to open the game selector.
			LOG_ERROR("Unknown game '%s'", gameArg);
			procres_fatal(AAE_EXIT_NO_SUCH_GAME, "AAE: unknown game \"%s\"", gameArgOriginal.c_str());
			done = 1;
			return;
		}
	}
	else
	{
		LOG_INFO("No game on command line -> starting GUI (gamenum=%d).", gamenum);
	}

	// gameparse() handles -listroms, -verifyroms, resolution overrides, etc.
	// Only call it when a matching game was found and extra args were provided.
	if (started_from_command_line)
		gameparse(argc, argv);

	frames = 0;
	showinfo = 0;
	done = 0;
	have_error = 0;

	srand((unsigned)time(nullptr));

	FrameLimiter::Init(reg.at(gamenum)->fps);
	g_lastFrameTimestampMs = TimerGetTimeMS();

	// Clear any stale per-game state before the first run.
	ResetPerGameRuntimeState();

	run_game();
	LOG_INFO("run_game() returned.");
}

// ---------------------------------------------------------------------------
// emulator_is_game_running
// Returns true only when a game has successfully completed initialization.
// ---------------------------------------------------------------------------
bool emulator_is_game_running()
{
	return game_loaded_sentinel;
}

// ---------------------------------------------------------------------------
// emulator_get_current_game
// Returns the registry index of the currently running (or last started) game.
// ---------------------------------------------------------------------------
int emulator_get_current_game()
{
	return gamenum;
}

// ---------------------------------------------------------------------------
// emulator_is_gui_active
// Returns true when the currently running "game" is the GUI frontend driver.
// Compares gamenum against the index of the driver named "gui" in the
// registry. Any code that needs to distinguish GUI context from real gameplay
// (e.g. deciding whether to save settings to aae.ini vs a per-game ini)
// should call this rather than comparing gamenum directly.
// ---------------------------------------------------------------------------
bool emulator_is_gui_active()
{
	const int guiIdx = FindGuiGameIndex();
	return (guiIdx >= 0 && gamenum == guiIdx);
}

// ---------------------------------------------------------------------------
// emulator_stop_game
// Stops the current game and releases all per-game resources.
// Safe to call when no game is running.
// ---------------------------------------------------------------------------
void emulator_stop_game()
{
	if (!game_loaded_sentinel)
	{
		ResetPerGameRuntimeState();
		return;
	}

	LOG_INFO("Stopping game: %s",
		(Machine && Machine->gamedrv) ? Machine->gamedrv->name : "UNKNOWN");

	// 1) Save persistent data before teardown.
	if (hiscoreloaded != 0 && Machine->gamedrv->hiscore_save)
		(*Machine->gamedrv->hiscore_save)();

	if (Machine->gamedrv->nvram_handler)
	{
		void* f = osd_fopen(Machine->gamedrv->name, 0, OSD_FILETYPE_NVRAM, 1);
		if (f)
		{
			(*Machine->gamedrv->nvram_handler)(f, 1);
			osd_fclose(f);
		}
	}

	// 2) Driver-specific shutdown.
	if (Machine->gamedrv->end_game)
		Machine->gamedrv->end_game();

	// 3) Input ports.
	save_input_port_settings();
	if (Machine->input_ports)
	{
		free(Machine->input_ports);
		Machine->input_ports = nullptr;
		LOG_INFO("Input ports freed.");
	}

	// 4) CPU and memory.
	free_cpu_memory();
	free_all_memory_regions();

	// 5) Audio.
	mixer_end();

	// 6) Video and per-game GL assets.
	shutdown_raster_overlay();
	// fbo_shutdown_raster / destroy_all_textures / Layout_FreeTextures issue
	// raw glDelete* calls outside the dispatch surface - GL chain only.
	// Under Vulkan nothing was created, so there is nothing to free.
	if (active_renderer() == RENDERER_OPENGL)
	{
		fbo_shutdown_raster();
		destroy_all_textures();
	}

	// 6.5) Layout teardown (new artwork system).
	if (active_renderer() == RENDERER_OPENGL)
		Layout_FreeTextures(g_layoutData);
	g_layoutData.elements.clear();
	g_layoutData.views.clear();
	g_activeView = nullptr;
	g_layoutEnabled = false;

	// 7) Frame limiter (per-game because FPS varies between games).
	FrameLimiter::Shutdown();
	osd_set_leds(0); // Turn off LEDS

	// 8) Reset the RunningMachine struct for the next game.
	// machine's storage now lives in machine_state.cpp; Machine already
	// points at it (nothing ever reassigns Machine to another object), so
	// zeroing through the pointer is equivalent to the old memset(&machine, ...)
	// + no-op reassignment.
	memset(Machine, 0, sizeof(*Machine));

	// 9) Clear all per-game globals.
	ResetPerGameRuntimeState();
	// Layout state is per-game; reset for the next game.
	g_activeView = nullptr;
	g_layoutEnabled = false;

	LOG_INFO("Game stopped.");
}

// ---------------------------------------------------------------------------
// emulator_start_game
// Stops any running game and starts the one at the given registry index.
// Returns true on success, false if the index is invalid or init fails.
// ---------------------------------------------------------------------------
bool emulator_start_game(int newGameNum)
{
	const auto& reg = aae::AllDrivers();
	if (newGameNum < 0 || newGameNum >= (int)reg.size())
	{
		LOG_INFO("emulator_start_game: invalid index %d", newGameNum);
		return false;
	}

	// Blank the window BEFORE the teardown, not after: 
	// Before emulator_stop_game() specifically, because that memsets Machine
	// and glchain_set_render dereferences Machine->drv unguarded.
	present_blank_frame();

	emulator_stop_game();

	// Drop the outgoing driver's retained vector geometry before the incoming
	// one gets a renderer.
	cache_clear();

	gamenum = newGameNum;
	have_error = 0;
	done = 0;

	FrameLimiter::Init(reg.at(gamenum)->fps);
	g_lastFrameTimestampMs = TimerGetTimeMS();

	LOG_INFO("emulator_start_game: %d (%s)", gamenum, reg.at(gamenum)->name);

	run_game();

	return (have_error == 0);
}

// ---------------------------------------------------------------------------
// emulator_end
// Final application teardown. Always safe to call.
// ---------------------------------------------------------------------------
void emulator_end()
{
	LOG_INFO("Emulator shutting down...");
	emulator_stop_game();
	osd_set_leds(0);
	LOG_INFO("Emulator shutdown complete.");
}