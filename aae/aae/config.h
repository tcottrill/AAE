#ifndef CONFIG_H
#define CONFIG_H

// Renderer backend selection ([main] renderer= in aae.ini, -renderer on the
// command line). Resolved once at startup; no runtime switching (Phase 4 spec §3.1).
#define RENDERER_OPENGL 0
#define RENDERER_VULKAN 1

// Cabinet controls ([input] cabinet_controls= in aae.ini): which joystick
// devices get the "Start 1 as shift" layer. See cab_shift.h and
// osd_cab_shift_poll() in os_input.cpp.
#define CAB_CONTROLS_AUTO     0   // on for a Player 1 device that is not gamepad-class
#define CAB_CONTROLS_SOFTWARE 1   // on for any device; chords off on P1/P2 devices
#define CAB_CONTROLS_APAC     2   // reserved (Ultimarc A-PAC preset, not built); acts as off
#define CAB_CONTROLS_OFF      3   // off: gamepad chords only

// Picture-setting groups for config_reset_picture_defaults(): the menu's
// RESET row puts one group back to the built-in defaults (the values a fresh
// install starts with, not what aae.ini currently holds). The caller saves.
#define CONFIG_PICTURE_VECTOR 0   // beam: glow, trail, width, gain, corners, smoothing, shots
#define CONFIG_PICTURE_MONO   1   // mono (B/W raster) monitor
#define CONFIG_PICTURE_COLOR  2   // color monitor and screen effect
void config_reset_picture_defaults(int group);

int         cabinet_controls_from_string(const char* s);   // unknown text -> AUTO
const char* cabinet_controls_to_string(int v);

// DVG engine selection for the Asteroids family ([main] dvg_engine= in
// aae.ini or a per-game ini): the MAME 0.111 avgdvg port (default) or the
// legacy Eric Smith VECSIM simulator. Latched by the driver at game init.
// DISPLAY SYNC for the boards whose interrupt is 246.09375 Hz ([main]
// display_sync= in aae.ini or a per-game ini; see machine_clock.h): the whole
// machine underclocked 2.5% to fit a 60 Hz display (default), or board speed.
#define DISPLAY_SYNC_LOCK60 0
#define DISPLAY_SYNC_BOARD  1

#define DVG_ENGINE_MAME   0
#define DVG_ENGINE_VECSIM 1

typedef struct {
	char rompath[256];
	char samplepath[256];
	char artpath[256];
	// (Old kreset/ktest/ktestadv/kpause/ksnap fields removed 2026-05-29 as
	// part of the UI-key remap refactor — they had no consumers. UI hotkeys
	// now live as IPT_UI_* rows in inputport_defaults[] and persist to
	// default.cfg via the same path as game inputs.)

	int drawzero;
	int widescreen;
	int overlay;
	int colordepth;
	int screenw;
	int screenh;
	int windowed;
	int language;
	int translucent;
	float translevel;
	int lives;

	int m_line;
	int m_point;
	int monitor;

	float linewidth;
	float pointsize;

	int gamma;
	int bright;
	int contrast;
	int gain;
	int fire_point_size;
	int explode_point_size;
	//int colorhack;
	int shotsize;
	int cocktail;
	int mainvol;
	int pokeyvol;
	int samplevol;   // game-sample group volume (0..255), see mixer_groups.h
	int artwork;
	int bezel;
	int burnin;
	int artcrop;
	int vid_rotate;
	int vecglow;
	int vectrail;

	// GUI game browser: 1 = list only vector games, hiding the raster ones.
	// Global only (a per-game override of a list-wide filter is meaningless).
	// Hides games from the browser; it does not remove support - launching a
	// raster game by name from the command line still works, and
	// -listallgames still reports everything.
	int gui_vector_only;
	// Frontend style, an fe::Style from gui/frontend_core.h: 0 = CLASSIC (the
	// original centred list), 1 = WHEEL, 2 = DECK. aae.ini [main] gui_style =
	// classic | wheel | deck. Set from FRONTEND STYLE in the menu; takes
	// effect at once.
	int gui_style;
	// Which games the frontend lists, an fe::GameSet: 0 = all, 1 = vector
	// only, 2 = vector and B/W raster. aae.ini [main] gui_filter =
	// none | vector | vector_bw (FRONTEND FILTER in the menu). Replaces
	// gui_vector_only above, which is still read when gui_filter is absent.
	int gui_filter;
	// 1 = clone sets are left out of the frontend's list, whatever the
	// filter. aae.ini [main] gui_hide_clones (HIDE CLONES in the menu).
	int gui_hide_clones;

	// Star Wars only: defocus the screen and blow the picture out to white for
	// the length of the Death Star explosion. Driven from the game's own
	// explosion phase bytes (see drivers/starwars.cpp), so it needs no timer.
	// 0 = off, 1 = on. Shaping constants live in the composite shaders.
	int starwars_fuzz;

	// Star Wars / Empire Strikes Back: keep the game's own yoke calibration
	// (pot low limit and spread) at the values of a centred full-travel pot,
	// so a centred stick is the centre of the screen. 0 = leave the game's
	// self-calibration alone (it drifts left until the stick is held against
	// both stops). See "Yoke calibration" in drivers/starwars.cpp.
	int starwars_yoke_cal;

	// Red Baron: keep the game's own stick calibration (pot minimum and range
	// per axis) at the values of a centred full-travel pot, so a centred
	// stick flies straight. 0 = leave the game's self-calibration alone (it
	// rolls until the stick has been held against both stops). See "Red
	// Baron stick calibration" in drivers/bzone.cpp.
	int redbaron_pot_cal;

	// --- Glow blur selector + dual-filter pyramid tuning (glow_filter=1) ---
	// All live-adjustable from the VECTOR MONITOR SETUP menu; both renderers
	// read them per frame. gain is deliberately large: the pyramid is
	// energy-preserving, unlike the classic accumulate blur it replaces.
	// Defaults are per-platform (see setup_config): desktop 10.0/1.0/0.6/1.0,
	// Pi 5 (aarch64 Linux, Mesa v3d) HALF of each - v3d renders the pyramid
	// visibly hotter than AMD/NVIDIA at the same values.
	int   glow_filter;    // 0 = classic 8-pass accumulate, 1 = dual-filter pyramid
	float glow2_gain;     // overall glow brightness       (default 10.0; Pi 5.0)
	float glow2_spread;   // halo width (tap radius scale) (default 1.0; Pi 0.5)
	float glow2_tail;     // tail body (mid re-injection)  (default 0.6; Pi 0.3)
	float glow2_core;     // hot-core hardness             (default 1.0; Pi 0.5)

	// --- HDR10 output (Vulkan renderer only; see aae_video_vk/hdr_math.h) ---
	// [main] hdr = "auto" | "on" | "off" (default auto), per-game overridable.
	// Menu items live in VIDEO SETUP. The mode applies at next launch.
	int   hdr;              // 0 = off, 1 = auto, 2 = on (hdr::kModeOff/Auto/On)
	float hdr_paper_white;  // SDR white in nits, 80..500   (default 150)
	float hdr_beam_peak;    // beam peak in nits, 200..4000 (default 1000)
	float hdr_beam_curve;   // highlight curve exponent, 0.5..16.0 (default 2.0); high = only near-max beams expand
	float hdr_shot_boost;   // HDR-only brightness multiplier for shot cores, 1.0..4.0, default 1.5, 1.0 = off; also the headroom above beam peak (ceiling = peak * this)

	// --- Modern vector beam renderer (menu + aae.ini; per-game overridable) ---
	float line_smoothing;   // edge AA feather in px (0.4..2.0)
	float corner_strength;  // beam corner/point disc size (0.3..2.5)
	int   shots_textured;   // 0 = procedural shots, 1 = legacy textured shots

	int psnoise;
	int hvnoise;
	int pshiss;
	int noisevol;
	int snappng;

	char* aspect;
	float prescale;
	int anisfilter;
	int priority;
	int forcesync;
	int dblbuffer;
	int showinfo; //Show readme info message
	char* exrompath; //optional path for roms
	// Frontend previews (see gui/frontend_video.h). Each is a folder holding
	// one file per driver name, either directly in it or under a
	// first-letter subfolder; empty = none.
	//   video_path  <name>.mp4 clips       aae.ini [main] video_path
	//   snap_path   <name>.png snapshots   aae.ini [main] snap_path
	// A game shows its own clip, else its own snapshot; only with neither
	// does it show its parent set's clip, else the parent's snapshot.
	char* video_path;
	char* snap_path;
	// MAME's history.xml (arcade-history.com), for the year, maker and
	// description shown in the frontend (gui/frontend_history.h).
	// aae.ini [main] history_path; empty = history/history.xml beside the
	// executable. Read-only, optional: a missing file just means less detail.
	char* history_path;
	char* exartpath; // optional path for artwork files
	int hack;
	int cheat;
	int debug;
	// DVG_ENGINE_MAME (default) or DVG_ENGINE_VECSIM. [main] dvg_engine=
	// "mame"|"vecsim", per-game overridable. Only the asteroid driver
	// (asteroid/astdelux + bootlegs) and Omega Race consult it; every other vector game is
	// hard-wired to the MAME engine. Read once at game init - no runtime
	// switching, same policy as `renderer` below. VIDEO SETUP's DVG ENGINE
	// item (shown only when the running driver honors it) edits the _pending
	// value and saves it to the game's ini.
	int dvg_engine;
	int dvg_engine_pending;   // what VIDEO SETUP's DVG ENGINE item edits; written to the game's ini, applies next launch of that game
	int dvg_engine_selectable; // 1 while the running driver honors dvg_engine (set in its init, cleared per game load)
	// DISPLAY_SYNC_LOCK60 (default) or DISPLAY_SYNC_BOARD. [main] display_sync=
	// "lock60"|"board", per-game overridable. Read once at game init by the
	// drivers that call mclock::declare_246hz_board() (machine_clock.h); same
	// pending/selectable scheme as dvg_engine above.
	int display_sync;
	int display_sync_pending;    // what VIDEO SETUP's DISPLAY SYNC item edits; applies next launch of that game
	int display_sync_selectable; // 1 while the running driver honors display_sync
	int renderer;         // RENDERER_VULKAN (default) or RENDERER_OPENGL
	// The VIDEO menu's RENDERER item edits THIS, never `renderer` above.
	// init_gl() latches s_active from config.renderer on EVERY game load, so
	// changing the live value mid-session would try to switch chains at the
	// next launch - impossible, because the window and its context were
	// created for one API at startup (winmain's EarlyRendererIsVulkan). This
	// pending value is written to aae.ini on menu exit and only takes effect
	// on the next run, which is exactly what the menu tells the user.
	int renderer_pending;
	int vk_validation;    // [main] vk_validation: 1 = enable Vulkan validation layer (default 0)
	// [main] vk_ssaa: supersample factor for the VULKAN vector beam target.
	// The beam render target is 1024 * vk_ssaa square, and the composite's
	// trilinear minification resolves it. 1 (default) matches the GL chain,
	// whose beam_init(1) has always used a plain 1024 buffer; 2 is visibly
	// smoother but costs 4x the beam fill AND a 4x larger per-frame mip
	// cascade - measured as roughly a 6x frame-rate difference against GL on
	// the same hardware. Read once when the vector post chain initialises,
	// so a change takes effect at the next launch.
	int vk_ssaa;
	// [main] vk_profile: 1 = GPU timestamp profiler for the VULKAN chain
	// (default 0). Wraps each pass of the frame in a VkQueryPool timestamp
	// pair and logs a per-section average-ms / %-of-frame summary to
	// aae_log.txt every 120 measured frames. Read once when the Vulkan
	// chain initialises, so a change takes effect at the next launch.
	// At 0 no query pool is created and not one timestamp is recorded - the
	// command stream is byte-identical to a build without the profiler.
	int vk_profile;
	int debug_profile_code;
	// [main] m68000_address_errors = off | warn | strict: what every MC68000
	// core does with an odd word/long access (cpu_m68000::AddressErrorMode).
	// 0 = off (access happens misaligned, silent), 1 = warn (default: access
	// happens, first one logged at Info, later ones at Debug), 2 = strict (the
	// real chip: address-error exception, double fault halts). Applied when the
	// cores are constructed; a driver's set_address_error_mode() call from its
	// post_cpu_init hook (after construction) wins.
	int m68000_address_errors;
	int audio_force_resample;
	int kbleds;
	int samplerate;
	// Output speaker request, [main] speakers: 0 = follow the output's
	// reported layout (default - the native PipeWire backend opens the
	// default sink's real layout and fills every channel with AAE's own
	// upmix), 2 = always stereo, 6 = legacy "surround when available" (same
	// as 0). Linux backend only; Windows XAudio2 output is unaffected.
	int speakers;
	// Matrix surround ENCODE, [main] surround_encode (default 1); only used
	// when the output ends up stereo. Arcade audio is near-mono, and every
	// difference-driven upmixer (PipeWire psd, Pro Logic, soundbar
	// processing) derives rears from L-R - which is ~zero for mono content,
	// so the rears stay silent no matter how good the chain is (measured:
	// Dolphin's rich-stereo games light the same upmixer up; our mono
	// content doesn't). This injects a delayed mono ambience ANTIPHASE into
	// L/R, giving those decoders real difference content to send rearward.
	// 0 = plain untouched stereo.
	int surround_encode;
	// [main] hdmi_passthrough (Linux): stereo PCM processing for a TV/soundbar
	// that does its own surround - mono sources widened, output on FL/FR only
	// (mono_stereo_width.h). NOT bitstream passthrough. -1 = auto (on for an
	// HDMI PipeWire sink), 0 = off, 1 = on.
	int hdmi_passthrough;
	// [main] audio_output: the one user-facing output setting. 0 = auto
	// (legacy speakers / surround_encode / hdmi_passthrough keys decide),
	// 1 = soundbar (plain stereo PCM on FL/FR, mono widened), 2 = surround
	// (5.1, discrete upmix), 3 = stereo. Global device setting: read from
	// aae.ini only, never from a per-game ini. Applies at next game start.
	int audio_output;
	// [main] audio_filter: global output "cabinet tone" low-pass (output_tone.h).
	// 0 = off, 1 = light (12 kHz), 2 = warm (7 kHz). Live from the Sound menu.
	int audio_filter;

	char* raster_effect;
	// Display aspect override: "AUTO" (natural computed aspect, the default)
	// or "W:H" (e.g. "4:3", "3:4"). [main] game_aspect; per-game overridable.
	char* game_aspect;

	// --- NEW FIELDS for performance options ---
	int useMMCSS;         // 1 = enable MMCSS for main thread
	int boostThread;      // 1 = boost thread priority above normal
	int setTimerRes;      // 1 = enable 1ms timer resolution
	int preventSleep;     // 1 = prevent system sleep during gameplay
	// --- Exit confirmation dialog ---
	// 1 = show YES/NO prompt before exiting (default)
	// 0 = exit immediately with no prompt
	int confirm_exit;
	// --- First-run acknowledgement notice ---
	// 1 = show the credits/thank-you panel over whatever runs first (the GUI
	// or a game launched straight from the command line). Cleared to 0 in
	// aae.ini the moment the user dismisses it, so it only ever shows once.
	int first_run;
	int quick_setup_shown;   // aae.ini [main] quick_setup_shown: 0 = first-start walkthrough not yet shown
	// Controller guide one-shot: 0 = not yet shown; set to 1 when dismissed.
	int controller_help_shown;
	int flip_gui_controls;
	int starting_monitor;
	

	// --- Mono monitor CRT effect (B/W raster games only) ---
	// Ported from the PET emulator's mono monitor shader. Applied as a
	// post-process on img5a when the driver has VIDEO_TYPE_RASTER_BW.
	// Persisted in aae.ini [monitormono]; per-game ini can override.
	int   mono_enable;            // 0 = off, 1 = on
	float mono_blur_h;            // horizontal beam sigma, source px (0..2.5)
	float mono_blur_v;            // vertical beam sigma, source px (0..1)
	float mono_halation;          // glow strength (0..1)
	float mono_halation_radius;   // glow radius, source px (1..16)
	float mono_scanline;          // beam ripple strength (0..1)
	float mono_contrast;          // video gain / beam overdrive (1..3)
	float mono_brightness;        // black-level lift (0..0.25)
	int   mono_tint;              // 0 = P4 white, 1 = P1 green, 2 = P3 amber

	// --- Multi-mouse: per-player device assignment ---
	// -2 = none, -1 = system (all mice merged, the legacy behavior),
	// 0..RI_MAX_MICE-1 = a specific Raw Input mouse device.
	// Persisted in aae.ini [input] mouse_player1..4.
	int mouse_player[4];

	// Stable identity for specific-device assignments: the full Raw Input
	// device path ("" when the player is NONE/SYSTEM). Windows does not
	// guarantee enumeration order across boots, so when this is set it WINS
	// over the index above -- the device is found wherever it enumerated,
	// and if it is unplugged the player simply gets no input (never a wrong
	// device). Persisted in aae.ini [input] mouse_player1..4_path.
	char mouse_player_path[4][260];

	// --- Joystick: per-player device assignment ---
	// -2 = none, -1 = AUTO (joystick N drives player N, the legacy default),
	// 0.. = a specific joystick slot. Persisted in aae.ini [input]
	// joy_player1..4.
	int joy_player[4];

	// Stable identity for specific assignments ("" for NONE/AUTO): a
	// "DI:{guid}" / "XINPUT:n" / "WINMM:n" string from joystick_get_id().
	// When set it WINS over the index -- the device is found wherever it
	// currently sits, and an unplugged device means no input rather than
	// someone else's stick. DI instance GUIDs are stable per machine, so
	// two identical Ultimarc sticks stay pinned to their players across
	// reboots. Persisted in aae.ini [input] joy_player1..4_id.
	char joy_player_id[4][256];

	// --- Cabinet controls: Start 1 as a shift key (see cab_shift.h) ---
	// One of CAB_CONTROLS_* below. Persisted in aae.ini [input]
	// cabinet_controls = auto | software | apac | off. "apac" is reserved
	// for the Ultimarc A-PAC preset, which is not built yet; it is kept as
	// written and behaves as off.
	int cabinet_controls;

	// --- Stick shaping (aae.ini [input]), integer percents 0..100 ---
	// stick_*_pad: gamepads; stick_*_arcade: arcade sticks / encoders.
	// Pushed to the joystick backends by config_push_stick_settings().
	int stick_deadzone_pad, stick_saturation_pad, stick_threshold_pad;
	int stick_deadzone_arcade, stick_saturation_arcade, stick_threshold_arcade;
	// stick_*_analog: analog sticks (UltraStik), same defaults as arcade.
	int stick_deadzone_analog, stick_saturation_analog, stick_threshold_analog;
	// stick_hysteresis / trigger_threshold: the pre-per-type keys. Kept equal to the gamepad values below
	// (an older build reading aae.ini gets a sensible number) and the defaults of the four keys below.
	int stick_hysteresis;
	int trigger_threshold;
	// Per class hysteresis and the gamepad trigger threshold (aae.ini [input] stick_hysteresis_pad|arcade|analog,
	// trigger_threshold_pad). A device set to custom can override both in input_devices.ini.
	int stick_hysteresis_pad, stick_hysteresis_arcade, stick_hysteresis_analog;
	int trigger_threshold_pad;
	// aae.ini [input] input_advanced: 1 shows the advanced input device pages (0 = off).
	int input_advanced;
	// aae.ini [input] stick_4way_gate: 1 (default) = an analog stick reports one direction at a time in 4-way games.
	int stick_4way_gate;

	// --- Multi-keyboard: per-player device assignment ---
	// Same scheme as the mice. ALL players default to -1 (SYSTEM = merged),
	// which preserves the classic model of several players sharing one
	// keyboard with different keys. Assign specific devices (e.g. two
	// Ultimarc I-PACs) to route each player's GAME keys to its own encoder;
	// coin/start/service bits carry the player-1 tag and follow player 1's
	// device, and UI/menu keys always read the merged state.
	// Persisted in aae.ini [input] kbd_player1..4(+_path).
	int  kbd_player[4];
	char kbd_player_path[4][260];

	// --- Color monitor CRT effect (color raster games only) ---
	// Sibling of the mono monitor pass: same beam/halation/scanline pipeline
	// plus RGB misconvergence, saturation and shadow-mask emulation. Applied
	// on img5a when the driver has VIDEO_TYPE_RASTER_COLOR.
	// Persisted in aae.ini [monitorcolor]; per-game ini can override.
	int   color_enable;           // 0 = off, 1 = legacy CRT, 2 = 6100 soft phosphor
	float color_blur_h;           // horizontal beam sigma, source px (0..2.5)
	float color_blur_v;           // vertical beam sigma, source px (0..1)
	float color_converge;         // RGB misconvergence, source px (0..2)
	float color_halation;         // glow strength (0..1)
	float color_halation_radius;  // glow radius, source px (1..16)
	float color_scanline;         // scanline strength (0..1)
	float color_contrast;         // video gain / beam overdrive (1..3)
	float color_brightness;       // black-level lift (0..0.25)
	float color_saturation;       // 0 = grayscale, 1 = neutral, 2 = punchy
	int   color_mask_type;        // 0 = aperture grille, 1 = slot mask, 2 = dot triad
	float color_mask_strength;    // shadow-mask depth (0..1)
	float color_mask_scale;       // phosphor stripe width in output px (1..6)

	// --- System rotation (command-line -ror / -rol) ---
	// Stored as ORIENTATION_xxx flags (0 = none, ROT90, ROT180, ROT270).
	// Composed with driver rotation via XOR into Machine->orientation.
	// Persisted in aae.ini [main] system_rotation as an integer (0,1,3,5,6).
	int system_rotation;

	// --- Session WAV recording (command-line -wavwrite, MAME-style) ---
	// CLI-only: never read from or written to any ini. Path may be empty,
	// in which case emulator_init substitutes <gamename>.wav at capture
	// start. 260 = Windows MAX_PATH (config.h avoids <windows.h>, same as
	// kbd_player_path above).
	int  wavwrite;
	char wavwrite_path[260];

}settings;

// This setting required c++ 17 to compile
inline settings config;

// section: optional video.ini section to read instead of the driver's own
// (the Tempest Multigame passes the set name of the bank it switched to).
// Falls back to the driver's section when that one is absent.
void setup_video_config(const char* section = nullptr);
void setup_config();

// Stick shaping settings (see config.stick_* above).
struct JoyShapeSettings;
JoyShapeSettings config_shape_settings();      // percent/100, sanitized
void config_push_stick_settings();             // -> joystick_set_shape_settings (no log)
void config_log_stick_settings();              // log line only if changed since last log
void config_reset_stick_defaults();            // built-in defaults; caller saves
void setup_game_config();
void sanity_check_config();

void my_set_config_int(const char* section, const char* key, int val, int path);
void my_set_config_float(const char* section, const char* key, float val, int path);
void my_set_config_string(const char* section, const char* key, const char* val, int path);
// Sets the MAME ROM and/or artwork folder at run time: writes aae.ini, updates
// config.exrompath / config.exartpath and forgets the frontend's cached file
// lookups. nullptr (or "") leaves that folder alone.
void config_set_ext_paths(const char* romDir, const char* artDir);

// Parse a "W:H" aspect string ("4:3", "16:9"...). Returns w/h, or 0 for
// "AUTO"/empty/unparsable (callers treat 0 as "no override").
float aspect_from_string(const char* s);

#endif // CONFIG_H
