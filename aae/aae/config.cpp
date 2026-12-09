#ifdef _WIN32
#include <windows.h>  // MAX_PATH
#else
// POSIX spells it PATH_MAX and it lives in <limits.h>. Aliased rather than
// replaced so the (many) MAX_PATH-sized buffers below stay as they are.
#include <limits.h>
#ifndef MAX_PATH
#define MAX_PATH PATH_MAX
#endif
#endif
#include "config.h"
#ifdef _WIN32
#include "audio_backend.h"
#endif
#include "iniFile.h"
#include "sys_str.h"   // aae_stricmp
#include "aae_mame_driver.h"
#include "aae_emulator.h"  // emulator_is_gui_active
#include "menu.h"
#include "sys_log.h"
#include "path_helper.h"
#include "process_result.h"
#include "aae_video_vk/hdr_math.h"
#include "joy_shape_pass.h"
#include "input_settings.h"
#include "gui/frontend_core.h"   // fe::invalidate_files
#include <cstring>
#include <string>
#include <cstdio>
#include <cmath>

char g_aaeIniPath[MAX_PATH];
char g_videoIniPath[MAX_PATH];
char g_gameIniPath[MAX_PATH];

// ----------------------------------------------------------------------
// Built-in defaults for the picture settings (beam, mono CRT, color CRT).
// One set of values for two users: setup_config() below, as the fallback
// when aae.ini has no entry, and config_reset_picture_defaults(), which the
// menu's RESET row calls. Keep them here so the two cannot drift apart.
// ----------------------------------------------------------------------
namespace {
    // Beam
    constexpr int   kDefMLine          = 20;      // beam width 2.0
    constexpr int   kDefVecGlow        = 5;
    constexpr int   kDefVecTrail       = 1;
    constexpr int   kDefGlowFilter     = 0;
    constexpr int   kDefGain           = 1;
    constexpr float kDefLineSmoothing  = 1.0f;
    constexpr float kDefCornerStrength = 0.85f;
    constexpr int   kDefShotsTextured  = 1;
    // Pyramid glow. On the Pi 5 (Mesa v3d, the only aarch64 target) the same
    // values render visibly hotter than on desktop drivers, so every default
    // is halved there.
#if defined(__linux__) && defined(__aarch64__)
    constexpr float kDefGlow2Gain   = 5.0f;
    constexpr float kDefGlow2Spread = 0.5f;
    constexpr float kDefGlow2Tail   = 0.3f;
    constexpr float kDefGlow2Core   = 0.5f;
    // Raster CRT treatment: a cheap texture overlay, and no mono pass.
    constexpr const char* kDefRasterEffect = "scanlines.png";
    constexpr int   kDefMonoEnable  = 0;
#else
    constexpr float kDefGlow2Gain   = 10.0f;
    constexpr float kDefGlow2Spread = 1.0f;
    constexpr float kDefGlow2Tail   = 0.6f;
    constexpr float kDefGlow2Core   = 1.0f;
    constexpr const char* kDefRasterEffect = "NONE";
    constexpr int   kDefMonoEnable  = 1;
#endif
    // Mono monitor
    constexpr float kDefMonoBlurH          = 0.8f;
    constexpr float kDefMonoBlurV          = 0.35f;
    constexpr float kDefMonoHalation       = 0.15f;
    constexpr float kDefMonoHalationRadius = 4.0f;
    constexpr float kDefMonoScanline       = 0.0f;
    constexpr float kDefMonoContrast       = 1.0f;
    constexpr float kDefMonoBrightness     = 0.0f;
    constexpr int   kDefMonoTint           = 0;
    // Color monitor
    constexpr int   kDefColorEnable         = 1;
    constexpr float kDefColorBlurH          = 0.25f;
    constexpr float kDefColorBlurV          = 0.10f;
    constexpr float kDefColorConverge       = 0.05f;
    constexpr float kDefColorHalation       = 0.06f;
    constexpr float kDefColorHalationRadius = 4.0f;
    constexpr float kDefColorScanline       = 0.10f;
    constexpr float kDefColorContrast       = 1.15f;
    constexpr float kDefColorBrightness     = 0.0f;
    constexpr float kDefColorSaturation     = 1.0f;
    constexpr int   kDefColorMaskType       = 1;
    constexpr float kDefColorMaskStrength   = 0.10f;
    constexpr float kDefColorMaskScale      = 2.0f;
}

// Put one group of picture settings back to the built-in defaults above.
// These are the values a fresh install starts with, not whatever aae.ini
// currently holds. The caller saves and applies them.
void config_reset_picture_defaults(int group)
{
    switch (group)
    {
    case CONFIG_PICTURE_VECTOR:
        config.m_line          = kDefMLine;
        config.linewidth       = config.m_line * 0.1f;
        config.vecglow         = kDefVecGlow;
        config.vectrail        = kDefVecTrail;
        config.glow_filter     = kDefGlowFilter;
        config.glow2_gain      = kDefGlow2Gain;
        config.glow2_spread    = kDefGlow2Spread;
        config.glow2_tail      = kDefGlow2Tail;
        config.glow2_core      = kDefGlow2Core;
        config.gain            = kDefGain;
        config.line_smoothing  = kDefLineSmoothing;
        config.corner_strength = kDefCornerStrength;
        config.shots_textured  = kDefShotsTextured;
        break;

    case CONFIG_PICTURE_MONO:
        config.mono_enable          = kDefMonoEnable;
        config.mono_blur_h          = kDefMonoBlurH;
        config.mono_blur_v          = kDefMonoBlurV;
        config.mono_halation        = kDefMonoHalation;
        config.mono_halation_radius = kDefMonoHalationRadius;
        config.mono_scanline        = kDefMonoScanline;
        config.mono_contrast        = kDefMonoContrast;
        config.mono_brightness      = kDefMonoBrightness;
        config.mono_tint            = kDefMonoTint;
        break;

    case CONFIG_PICTURE_COLOR:
        // Color vector games start with the shader off (see setup_config).
        config.color_enable =
            (Machine && Machine->gamedrv &&
             is_color_vector_attr(Machine->gamedrv->video_attributes) &&
             !emulator_is_gui_active()) ? 0 : kDefColorEnable;
        // A string literal, as the menu's own SCREEN EFFECT row assigns.
        config.raster_effect         = (char*)kDefRasterEffect;
        config.color_blur_h          = kDefColorBlurH;
        config.color_blur_v          = kDefColorBlurV;
        config.color_converge        = kDefColorConverge;
        config.color_halation        = kDefColorHalation;
        config.color_halation_radius = kDefColorHalationRadius;
        config.color_scanline        = kDefColorScanline;
        config.color_contrast        = kDefColorContrast;
        config.color_brightness      = kDefColorBrightness;
        config.color_saturation      = kDefColorSaturation;
        config.color_mask_type       = kDefColorMaskType;
        config.color_mask_strength   = kDefColorMaskStrength;
        config.color_mask_scale      = kDefColorMaskScale;
        break;

    default:
        break;
    }
}

// ----------------------------------------------------------------------
// Stick shaping settings (aae.ini [input]). Percent ints in `config`; the
// backends get floats through joystick_set_shape_settings().
// ----------------------------------------------------------------------
namespace {
    constexpr int kDefStickDzPad = 10, kDefStickSatPad = 100, kDefStickThrPad = 25;
    constexpr int kDefStickDzArc = 0,  kDefStickSatArc = 100, kDefStickThrArc = 50;
    constexpr int kDefStickDzAna = 0,  kDefStickSatAna = 100, kDefStickThrAna = 50;
    constexpr int kDefStickHyst = 0, kDefTriggerThr = 12;

    int clamp_pct(int v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }
}

JoyShapeSettings config_shape_settings()
{
    const JoyShapeSettings def = joy_shape_default_settings();
    JoyShapeSettings s = def;
    stickshape::Params pad;
    pad.deadzone   = clamp_pct(config.stick_deadzone_pad) / 100.0f;
    pad.saturation = clamp_pct(config.stick_saturation_pad) / 100.0f;
    pad.threshold  = clamp_pct(config.stick_threshold_pad) / 100.0f;
    pad.hysteresis = clamp_pct(config.stick_hysteresis_pad) / 100.0f;
    pad.radial     = true;    // gamepad 2-axis sticks: round dead zone
    s.pad = stickshape::Sanitize(pad, def.pad);

    stickshape::Params arc;
    arc.deadzone   = clamp_pct(config.stick_deadzone_arcade) / 100.0f;
    arc.saturation = clamp_pct(config.stick_saturation_arcade) / 100.0f;
    arc.threshold  = clamp_pct(config.stick_threshold_arcade) / 100.0f;
    arc.hysteresis = clamp_pct(config.stick_hysteresis_arcade) / 100.0f;
    arc.radial     = false;
    s.arcade = stickshape::Sanitize(arc, def.arcade);

    stickshape::Params ana;
    ana.deadzone   = clamp_pct(config.stick_deadzone_analog) / 100.0f;
    ana.saturation = clamp_pct(config.stick_saturation_analog) / 100.0f;
    ana.threshold  = clamp_pct(config.stick_threshold_analog) / 100.0f;
    ana.hysteresis = clamp_pct(config.stick_hysteresis_analog) / 100.0f;
    ana.radial     = false;
    s.analog = stickshape::Sanitize(ana, def.analog);

    float trig = clamp_pct(config.trigger_threshold_pad) / 100.0f;
    if (!(trig > 0.0f)) trig = def.trigger_threshold;
    s.trigger_threshold = trig;
    return s;
}

void config_push_stick_settings()
{
    joystick_set_shape_settings(config_shape_settings());
    input_settings_resolve_all();   // class defaults changed; no-op until input_settings_init()
}

// Logs the stick settings only when they differ from the last logged set.
void config_log_stick_settings()
{
    static int last[13];
    static bool have_last = false;

    const int cur[13] = { config.stick_deadzone_pad, config.stick_saturation_pad,
                          config.stick_threshold_pad, config.stick_deadzone_arcade,
                          config.stick_saturation_arcade, config.stick_threshold_arcade,
                          config.stick_deadzone_analog, config.stick_saturation_analog,
                          config.stick_threshold_analog,
                          config.stick_hysteresis_pad, config.stick_hysteresis_arcade,
                          config.stick_hysteresis_analog, config.trigger_threshold_pad };
    if (!have_last || memcmp(last, cur, sizeof(last)) != 0) {
        memcpy(last, cur, sizeof(last));
        have_last = true;
        LOG_INFO("Stick settings: gamepad dz %d%% sat %d%% thr %d%% hyst %d%%; arcade dz %d%% sat %d%% thr %d%% hyst %d%%; analog dz %d%% sat %d%% thr %d%% hyst %d%%; trigger %d%%",
                 cur[0], cur[1], cur[2], cur[9], cur[3], cur[4], cur[5], cur[10], cur[6], cur[7], cur[8], cur[11], cur[12]);
    }
}

void config_reset_stick_defaults()
{
    config.stick_deadzone_pad = kDefStickDzPad;
    config.stick_saturation_pad = kDefStickSatPad;
    config.stick_threshold_pad = kDefStickThrPad;
    config.stick_deadzone_arcade = kDefStickDzArc;
    config.stick_saturation_arcade = kDefStickSatArc;
    config.stick_threshold_arcade = kDefStickThrArc;
    config.stick_deadzone_analog = kDefStickDzAna;
    config.stick_saturation_analog = kDefStickSatAna;
    config.stick_threshold_analog = kDefStickThrAna;
    config.stick_hysteresis = kDefStickHyst;
    config.trigger_threshold = kDefTriggerThr;
    config.stick_hysteresis_pad = config.stick_hysteresis_arcade = config.stick_hysteresis_analog = kDefStickHyst;
    config.trigger_threshold_pad = kDefTriggerThr;
}

void setup_config() {
    std::string temppath;

    auto clamp_int = [](int v, int lo, int hi) -> int {
        if (v < lo) return lo;
        if (v > hi) return hi;
        return v;
        };

    // Load base config: aae.ini (GLOBAL CONFIG PATH - DO NOT OVERWRITE THIS)
    temppath = getpathM(0, "aae.ini");
    aae_strcpy(g_aaeIniPath, sizeof(g_aaeIniPath), temppath.c_str());
    SetIniFile(g_aaeIniPath);
    LOG_DEBUG("INI PATH (aae.ini) %s", g_aaeIniPath);

    // Load all fields from aae.ini
    // 48000 is default
    config.samplerate = get_config_int("main", "samplerate", 48000);

#ifdef _WIN32
    // Read from the global aae.ini before any game-specific overrides.
    const std::string audio_backend = get_config_string(
        std::string("main"), std::string("audio_backend"), std::string("xaudio2"));
    audio_backend_select(audio_backend.c_str());
#endif

    // Speaker request (Linux output only). 0 = follow the output's reported
    // layout (the default): the native PipeWire backend opens the stream in
    // the default sink's real layout, as the sibling video player does, and
    // fills EVERY channel itself - arcade audio is near-mono, so any
    // downstream difference-driven upmixer would leave the rears silent.
    // 2 = always stereo (explicit override). 6 = legacy "surround when
    // available", now the same as 0. Anything else falls back to 0.
    config.speakers = get_config_int("main", "speakers", 0);
    if (config.speakers != 2 && config.speakers != 6 && config.speakers != 0)
        config.speakers = 0;

    // Matrix surround encode, which only matters when the output ends up
    // stereo (speakers=2, or a stereo-only sink) - see config.h. Default ON:
    // it is what makes downstream upmixers produce rears from our mono-heavy
    // content, verified against the PipeWire graph (both AAE's and Dolphin's
    // stereo streams get identical 6-port upmix treatment; only the L-R
    // content differs).
    config.surround_encode = get_config_int("main", "surround_encode", 1) ? 1 : 0;
    // Linux: stereo PCM processing for a TV/soundbar that does its own surround
    // (NOT bitstream passthrough). auto (default, -1) = on for an HDMI PipeWire
    // sink; 1/on forces it, 0/off disables it. Windows ignores the key.
    {
        const std::string h = get_config_string(std::string("main"), std::string("hdmi_passthrough"), std::string("auto"));
        if (aae_stricmp(h.c_str(), "auto") == 0)                                  config.hdmi_passthrough = -1;
        else if (h == "1" || aae_stricmp(h.c_str(), "on") == 0)                   config.hdmi_passthrough = 1;
        else if (h == "0" || aae_stricmp(h.c_str(), "off") == 0)                  config.hdmi_passthrough = 0;
        else {
            LOG_WARN("Config: hdmi_passthrough='%s' not understood (auto/on/off/1/0) - using auto", h.c_str());
            config.hdmi_passthrough = -1;
        }
    }

    // [main] audio_output = auto | soundbar | surround | stereo. GLOBAL device
    // setting (aae.ini only; the per-game re-read below does not touch it).
    {
        const std::string a = get_config_string(std::string("main"), std::string("audio_output"), std::string("auto"));
        if (aae_stricmp(a.c_str(), "auto") == 0)                                   config.audio_output = 0;
        else if (aae_stricmp(a.c_str(), "soundbar") == 0)                          config.audio_output = 1;
        else if (aae_stricmp(a.c_str(), "surround") == 0 || a == "5.1")            config.audio_output = 2;
        else if (aae_stricmp(a.c_str(), "stereo") == 0)                            config.audio_output = 3;
        else {
            LOG_WARN("Config: audio_output='%s' not understood (auto/soundbar/surround/stereo) - using auto", a.c_str());
            config.audio_output = 0;
        }
    }

    // [main] audio_filter = off | light | warm. GLOBAL, live from the Sound menu.
    {
        const std::string f = get_config_string(std::string("main"), std::string("audio_filter"), std::string("light"));
        if (aae_stricmp(f.c_str(), "off") == 0)        config.audio_filter = 0;
        else if (aae_stricmp(f.c_str(), "light") == 0) config.audio_filter = 1;
        else if (aae_stricmp(f.c_str(), "warm") == 0)  config.audio_filter = 2;
        else {
            LOG_WARN("Config: audio_filter='%s' not understood (off/light/warm) - using light", f.c_str());
            config.audio_filter = 1;
        }
    }

    // Per-player mouse assignment: player 1 defaults to the merged system
    // mouse (legacy behavior), the rest to none. When a specific device is
    // assigned, its PATH (stable across reboots) is stored alongside the
    // index and takes precedence at resolution time.
    config.mouse_player[0] = get_config_int("input", "mouse_player1", -1);
    config.mouse_player[1] = get_config_int("input", "mouse_player2", -2);
    config.mouse_player[2] = get_config_int("input", "mouse_player3", -2);
    config.mouse_player[3] = get_config_int("input", "mouse_player4", -2);
    for (int p = 0; p < 4; p++)
    {
        char keyname[32];
        snprintf(keyname, sizeof(keyname), "mouse_player%d_path", p + 1);
        const char* s = get_config_string("input", keyname, "");
        aae_strncpy(config.mouse_player_path[p], sizeof(config.mouse_player_path[p]),
                  s ? s : "");
    }

    // Per-player joystick assignment: AUTO (stick N -> player N) by default.
    // Specific assignments carry a stable id string that wins over the index.
    for (int p = 0; p < 4; p++)
    {
        char keyname[32];
        snprintf(keyname, sizeof(keyname), "joy_player%d", p + 1);
        config.joy_player[p] = get_config_int("input", keyname, -1);

        snprintf(keyname, sizeof(keyname), "joy_player%d_id", p + 1);
        const char* s = get_config_string("input", keyname, "");
        aae_strncpy(config.joy_player_id[p], sizeof(config.joy_player_id[p]),
                  s ? s : "");
    }

    // Stick shaping (percents), then push to the joystick backends.
    config.stick_deadzone_pad       = clamp_pct(get_config_int("input", "stick_deadzone_pad", kDefStickDzPad));
    config.stick_saturation_pad     = clamp_pct(get_config_int("input", "stick_saturation_pad", kDefStickSatPad));
    config.stick_threshold_pad      = clamp_pct(get_config_int("input", "stick_threshold_pad", kDefStickThrPad));
    config.stick_deadzone_arcade    = clamp_pct(get_config_int("input", "stick_deadzone_arcade", kDefStickDzArc));
    config.stick_saturation_arcade  = clamp_pct(get_config_int("input", "stick_saturation_arcade", kDefStickSatArc));
    config.stick_threshold_arcade   = clamp_pct(get_config_int("input", "stick_threshold_arcade", kDefStickThrArc));
    config.stick_deadzone_analog    = clamp_pct(get_config_int("input", "stick_deadzone_analog", kDefStickDzAna));
    config.stick_saturation_analog  = clamp_pct(get_config_int("input", "stick_saturation_analog", kDefStickSatAna));
    config.stick_threshold_analog   = clamp_pct(get_config_int("input", "stick_threshold_analog", kDefStickThrAna));
    config.stick_hysteresis         = clamp_pct(get_config_int("input", "stick_hysteresis", kDefStickHyst));
    config.trigger_threshold        = clamp_pct(get_config_int("input", "trigger_threshold", kDefTriggerThr));
    // Per class hysteresis and the gamepad trigger threshold: absent keys take the two older global values.
    config.stick_hysteresis_pad     = clamp_pct(get_config_int("input", "stick_hysteresis_pad", config.stick_hysteresis));
    config.stick_hysteresis_arcade  = clamp_pct(get_config_int("input", "stick_hysteresis_arcade", config.stick_hysteresis));
    config.stick_hysteresis_analog  = clamp_pct(get_config_int("input", "stick_hysteresis_analog", config.stick_hysteresis));
    config.trigger_threshold_pad    = clamp_pct(get_config_int("input", "trigger_threshold_pad", config.trigger_threshold));
    config.stick_hysteresis         = config.stick_hysteresis_pad;     // the old keys follow the gamepad values
    config.trigger_threshold        = config.trigger_threshold_pad;
    config.input_advanced          = get_config_int("input", "input_advanced", 0) ? 1 : 0;
    config.stick_4way_gate          = get_config_int("input", "stick_4way_gate", 1) ? 1 : 0;
    // Linux only (a no-op elsewhere): the kernel's fuzz on gamepad analog axes.
    // "clear" (default) or "keep"; anything else means clear.
    {
        const char* fz = get_config_string("input", "linux_axis_fuzz", "clear");
        joystick_set_axis_fuzz_clear((fz && aae_stricmp(fz, "keep") == 0) ? 0 : 1);
    }
    config_push_stick_settings();
    config_log_stick_settings();
    input_settings_init();   // first call loads input_devices.ini and resolves; later calls do nothing
    input_settings_mouse_refresh();   // the mouse_player*_path keys above were just re-read

    // Cabinet controls: Start 1 as a shift key for menu / pause / back.
    {
        const char* s = get_config_string("input", "cabinet_controls", "auto");
        config.cabinet_controls = cabinet_controls_from_string(s);
        if (config.cabinet_controls == CAB_CONTROLS_APAC)
            LOG_INFO("cabinet_controls=apac is not implemented yet; treated as off");
    }

    // Per-player keyboard assignment: everyone defaults to the merged system
    // keyboard (the classic several-players-one-keyboard model).
    for (int p = 0; p < 4; p++)
    {
        char keyname[32];
        snprintf(keyname, sizeof(keyname), "kbd_player%d", p + 1);
        config.kbd_player[p] = get_config_int("input", keyname, -1);

        snprintf(keyname, sizeof(keyname), "kbd_player%d_path", p + 1);
        const char* s = get_config_string("input", keyname, "");
        aae_strncpy(config.kbd_player_path[p], sizeof(config.kbd_player_path[p]),
                  s ? s : "");
    }
    config.prescale = get_config_float("main", "prescale", 1);
    config.vid_rotate = get_config_int("main", "vid_rotate", 1);
    config.anisfilter = get_config_int("main", "anisfilter", 0);
    config.translucent = get_config_int("main", "translucent", 0);
    config.m_line = get_config_int("main", "m_line", kDefMLine);
    config.m_point = get_config_int("main", "m_point", 16);
    config.linewidth = get_config_float("main", "linewidth", 2.0f);
    config.pointsize = get_config_float("main", "pointsize", 1.6f);
    config.bezel = get_config_int("main", "bezel", 1);
    config.artwork = get_config_int("main", "artwork", 0);
    config.artcrop = get_config_int("main", "artcrop", 0);
    config.overlay = get_config_int("main", "overlay", 0);
    config.explode_point_size = get_config_int("main", "explode_point_size", 12);
    config.fire_point_size = get_config_int("main", "fire_point_size", 12);
    config.vecglow = get_config_int("main", "vectorglow", kDefVecGlow);
    config.vectrail = get_config_int("main", "vectortrail", kDefVecTrail);
    config.starwars_fuzz = get_config_int("main", "starwars_fuzz", 1);
    config.starwars_yoke_cal = get_config_int("main", "starwars_yoke_cal", 1);
    config.redbaron_pot_cal = get_config_int("main", "redbaron_pot_cal", 1);
    config.gui_vector_only = get_config_int("main", "gui_vector_only", 0);
    {
        // Frontend style: "classic" (the original centered list), "wheel" or
        // "deck". Values match fe::Style in gui/frontend_core.h. WHEEL is the
        // default when the key is missing (release 2.5); unknown text means
        // classic.
        const char* s = get_config_string("main", "gui_style", "wheel");
        config.gui_style = (s && aae_stricmp(s, "wheel") == 0) ? 1
                         : (s && aae_stricmp(s, "deck") == 0)  ? 2 : 0;
    }
    {
        // Which games the frontend lists (fe::GameSet in gui/frontend_core.h):
        // none | vector | vector_bw. An ini from before this setting existed
        // has only gui_vector_only, which is honoured when gui_filter is
        // absent.
        const char* s = get_config_string("main", "gui_filter", "");
        if (s && s[0])
            config.gui_filter = (aae_stricmp(s, "vector") == 0) ? 1
                              : (aae_stricmp(s, "vector_bw") == 0) ? 2 : 0;
        else
            config.gui_filter = config.gui_vector_only ? 1 : 0;
        // Leave clone sets out of the frontend's list (1 = hide).
        config.gui_hide_clones = get_config_int("main", "gui_hide_clones", 0) ? 1 : 0;
    }
    config.glow_filter  = get_config_int("main", "glow_filter", kDefGlowFilter);
    // Pyramid glow (glow_filter=1) defaults. On the Pi 5 (Mesa v3d - the
    // project's only aarch64 target) the same values render visibly hotter
    // than on desktop AMD/NVIDIA drivers, so every default is HALVED there to
    // match the desktop picture. Defaults only: an ini-set value always wins,
    // and the per-game re-read below falls back to these loaded globals, so
    // it inherits the platform default automatically. WSL is x86_64 and
    // renders through the desktop GPU (d3d12), so it keeps desktop values.
    // (The halved Pi 5 values are in the kDefGlow2* constants at the top.)
    config.glow2_gain   = get_config_float("main", "glow2_gain",   kDefGlow2Gain);
    config.glow2_spread = get_config_float("main", "glow2_spread", kDefGlow2Spread);
    config.glow2_tail   = get_config_float("main", "glow2_tail",   kDefGlow2Tail);
    config.glow2_core   = get_config_float("main", "glow2_core",   kDefGlow2Core);
    {
        // HDR10 mode string: "off" / "on" / "auto"; a missing key or anything
        // else is the factory default (hdr::kDefaultMode, off).
        const char* h = get_config_string("main", "hdr", "");
        config.hdr = (h && strcmp(h, "off") == 0) ? hdr::kModeOff
                   : (h && strcmp(h, "on") == 0)  ? hdr::kModeOn
                   : (h && strcmp(h, "auto") == 0) ? hdr::kModeAuto
                                                  : hdr::kDefaultMode;
    }
    config.hdr_paper_white = get_config_float("main", "hdr_paper_white", hdr::kDefaultPaperWhite);
    config.hdr_beam_peak   = get_config_float("main", "hdr_beam_peak",   hdr::kDefaultBeamPeak);
    config.hdr_beam_curve  = get_config_float("main", "hdr_beam_curve",  hdr::kDefaultBeamCurve);
    config.hdr_shot_boost  = get_config_float("main", "hdr_shot_boost",  hdr::kDefaultShotBoost);
    config.gain = get_config_int("main", "gain", kDefGain);
    config.line_smoothing  = get_config_float("main", "line_smoothing",  kDefLineSmoothing);
    config.corner_strength = get_config_float("main", "corner_strength", kDefCornerStrength);
    // Textured shots are the default look for the asteroid family (the only
    // games this flag affects - see emu_vector_draw.cpp add_tex).
    config.shots_textured  = get_config_int  ("main", "shots_textured",  kDefShotsTextured);
    config.debug = get_config_int("main", "debug", 0);
    {
        // Value is expected lowercase in the ini, matching house style.
        // Default is now "vulkan" (Phase 4b): the VK chain reached parity with
        // GL on Windows and runs on Linux. init_gl() falls back to OpenGL
        // automatically - once, with a popup - if Vulkan init fails, so a
        // machine without a usable Vulkan driver still starts.
        const char* r = get_config_string("main", "renderer", "vulkan");
        config.renderer = (r && strcmp(r, "opengl") == 0) ? RENDERER_OPENGL : RENDERER_VULKAN;
        // What the VIDEO menu edits; applies at the next launch (see config.h).
        config.renderer_pending = config.renderer;
        LOG_INFO("Config: renderer=%s", (config.renderer == RENDERER_VULKAN) ? "vulkan" : "opengl");
    }
    {
        // DVG engine for the Asteroids family: "mame" (the MAME 0.111 avgdvg
        // port, default) or "vecsim" (the legacy Eric Smith simulator).
        // Lowercase expected, like renderer=. See config.h.
        const char* d = get_config_string("main", "dvg_engine", "mame");
        config.dvg_engine = (d && strcmp(d, "vecsim") == 0) ? DVG_ENGINE_VECSIM : DVG_ENGINE_MAME;
        config.dvg_engine_pending = config.dvg_engine;
        LOG_INFO("Config: dvg_engine=%s", (config.dvg_engine == DVG_ENGINE_VECSIM) ? "vecsim" : "mame");

        // DISPLAY SYNC for the 246.09375 Hz boards: "lock60" (whole machine
        // underclocked 2.5%, default) or "board". See machine_clock.h.
        const char* ds = get_config_string("main", "display_sync", "lock60");
        config.display_sync = (ds && strcmp(ds, "board") == 0) ? DISPLAY_SYNC_BOARD : DISPLAY_SYNC_LOCK60;
        config.display_sync_pending = config.display_sync;
    }
    config.vk_validation = get_config_int("main", "vk_validation", 0);
    // Beam supersampling for the Vulkan vector chain: 1 = 1024x1024 beam
    // target (GL parity - beam_init(1)), 2 = 2048x2048 (smoother, ~4x the
    // beam fill and mip cost). Default 1; see config.h.
    config.vk_ssaa = get_config_int("main", "vk_ssaa", 1);
    // GPU timestamp profiler for the Vulkan chain; see config.h. Off costs
    // nothing at all (no query pool, no timestamps).
    config.vk_profile = get_config_int("main", "vk_profile", 0);
    config.debug_profile_code = get_config_int("main", "debug_profile_code", 0);
    // [main] m68000_address_errors = off | warn | strict (see config.h). Missing -> warn.
    {
        const std::string m = get_config_string(std::string("main"), std::string("m68000_address_errors"), std::string("warn"));
        if (aae_stricmp(m.c_str(), "off") == 0)         config.m68000_address_errors = 0;
        else if (aae_stricmp(m.c_str(), "warn") == 0)   config.m68000_address_errors = 1;
        else if (aae_stricmp(m.c_str(), "strict") == 0) config.m68000_address_errors = 2;
        else {
            LOG_INFO("Config: m68000_address_errors='%s' not understood (off/warn/strict) - using warn", m.c_str());
            config.m68000_address_errors = 1;
        }
    }
    config.audio_force_resample = get_config_int("main", "audio_force_resample", 0);

    config.psnoise = get_config_int("main", "psnoise", 0);
    config.hvnoise = get_config_int("main", "hvnoise", 0);
    config.pshiss = get_config_int("main", "pshiss", 0);

    // Volumes are stored as real byte volumes (0..255) only.
    config.mainvol = clamp_int(get_config_int("main", "mainvol", 220), 0, 255);
    config.pokeyvol = clamp_int(get_config_int("main", "pokeyvol", 255), 0, 255);
    config.samplevol = clamp_int(get_config_int("main", "samplevol", 255), 0, 255);
    config.noisevol = clamp_int(get_config_int("main", "noisevol", 50), 0, 255);

    config.drawzero = get_config_int("main", "drawzero", 0);
    config.widescreen = get_config_int("main", "widescreen", 0);
    config.priority = get_config_int("main", "priority", 1);

    // Performance setting
    config.boostThread = get_config_int("main", "boostThread", 1);
    // Exit confirmation dialog (1 = show prompt, 0 = exit immediately)
    config.confirm_exit = get_config_int("main", "confirm_exit", 1);
    // First-run notice. Absent from the ini means "never shown", so a fresh
    // install (and anyone upgrading over an old aae.ini) sees it once.
    config.first_run = get_config_int("main", "first_run", 1);
    // Quick setup walkthrough one-shot: 0 = not yet shown. first_run=1 always
    // brings it back, whatever the ini says: the walkthrough is part of the
    // first start. Otherwise an absent key means shown, so an existing install
    // (first_run already 0) is left alone and reaches it from the QUICK tab.
    // Setting it to 0 by hand shows it once.
    config.quick_setup_shown = config.first_run ? 0 : get_config_int("main", "quick_setup_shown", 1);
    // Controller guide one-shot: 0 = not yet shown; set to 1 when dismissed.
    config.controller_help_shown = get_config_int("main", "controller_help_shown", 0);

    config.kbleds = get_config_int("main", "kbleds", 1);
    config.colordepth = get_config_int("main", "colordepth", 32);
    config.dblbuffer = get_config_int("main", "doublebuffer", 1);
    config.forcesync = get_config_int("main", "force_vsync", 0);
    config.snappng = get_config_int("main", "snappng", 1);
    config.gamma = get_config_int("main", "gamma", 127);
    config.bright = get_config_int("main", "bright", 127);
    config.contrast = get_config_int("main", "contrast", 127);
    config.showinfo = get_config_int("main", "showinfo", 0);
    config.windowed = get_config_int("window", "fullscreen", 0);
    config.aspect = get_config_string("window", "aspect_ratio", "4:3");
    // 0 = AUTO: size the window to the largest aspect-fit on the monitor at
    // startup. Any positive pair is an exact client size, honored literally.
    // The 0 sentinel lives ONLY in the ini/config/menu layer - the window
    // startup code (GenerateFinalWindowSetup / linux_main) resolves it to real
    // pixels before anything downstream sees a size.
    config.screenw = get_config_int("main", "screenw", 0);
    config.screenh = get_config_int("main", "screenh", 0);
    config.exrompath = get_config_string("main", "mame_rom_path", "roms");
    config.exartpath = get_config_string("main", "mame_artwork_path", "artwork");
    // Frontend previews (gui/frontend_video.h): video clips and still
    // snapshots, one file per driver name. Empty = none.
    config.video_path = get_config_string("main", "video_path", "");
    config.snap_path  = get_config_string("main", "snap_path", "");
    // MAME history.xml for year / maker / description (gui/frontend_history.h).
    config.history_path = get_config_string("main", "history_path", "");
    config.hack = get_config_int("main", "hack", 0);
    // Raster CRT treatment default is PER-PLATFORM. Desktop: NONE, so color
    // raster games get the color monitor shader (color_enable=1). Pi 5 (the
    // only aarch64 target): the scanlines.png texture overlay instead - a
    // selected overlay stands the color shader down (VkColorMonitorActive /
    // color_monitor_active), trading the multi-tap CRT passes for one cheap
    // textured quad on the v3d GPU. Default only; an ini-set value wins.
    // (The per-platform value is kDefRasterEffect at the top.)
    config.raster_effect = get_config_string("main", "raster_effect", kDefRasterEffect);
    config.game_aspect = get_config_string("main", "game_aspect", "AUTO");
    config.flip_gui_controls = get_config_int("main", "flip_gui_controls", 0);
    // Monitor selection (1-based: 1 = primary).
    // Also read early in LoadWindowIniConfig() (winmain.cpp) before the window
    // is created, so the window lands on the right monitor at startup.
    // This copy in config.starting_monitor is available to the rest of the
    // emulator after emulator_init() completes.
    config.starting_monitor = get_config_int("main", "starting_monitor", 1);
    if (config.starting_monitor <= 0)
        config.starting_monitor = 1;

    // System rotation: persisted as raw ORIENTATION_xxx flags.
    // 0=none, 5=ROT90(-ror), 3=ROT180, 6=ROT270(-rol).
    // Command-line -ror/-rol overrides this after loading.
    config.system_rotation = get_config_int("main", "system_rotation", 0);

    // Mono monitor CRT effect (B/W raster games). Defaults are the accepted
    // PET emulator look; tint default is P4 white for arcade monitors.
    //
    // Whether it is ON by default is PER-PLATFORM, the direct sibling of
    // raster_effect above and for the same reason: the mono pass is multi-tap
    // (separable blur plus a halation gather at radius 4), and on the Pi 5's
    // v3d GPU that costs more than these games can spare. Desktop and SteamOS
    // keep it; the only aarch64 target starts without it.
    //
    // Default only - an ini-set value wins either way, so MONO EFFECT in the
    // MONO MONITOR SETUP menu turns it back on and the choice persists.
    // (The per-platform value is kDefMonoEnable at the top.)
    config.mono_enable          = get_config_int  ("monitormono", "mono_enable",          kDefMonoEnable);
    config.mono_blur_h          = get_config_float("monitormono", "mono_blur_h",          kDefMonoBlurH);
    config.mono_blur_v          = get_config_float("monitormono", "mono_blur_v",          kDefMonoBlurV);
    config.mono_halation        = get_config_float("monitormono", "mono_halation",        kDefMonoHalation);
    config.mono_halation_radius = get_config_float("monitormono", "mono_halation_radius", kDefMonoHalationRadius);
    config.mono_scanline        = get_config_float("monitormono", "mono_scanline",        kDefMonoScanline);
    config.mono_contrast        = get_config_float("monitormono", "mono_contrast",        kDefMonoContrast);
    config.mono_brightness      = get_config_float("monitormono", "mono_brightness",      kDefMonoBrightness);
    config.mono_tint            = get_config_int  ("monitormono", "mono_tint",            kDefMonoTint);

    // Color monitor CRT effect (color raster games). Defaults model a real
    // 80s arcade cab at play distance: operators ran brightness high enough
    // that the beam spot bloomed over the scanline gaps, and the shadow mask
    // was invisible except nose-to-glass. So: soft bright spot with a touch
    // of overdrive, barely-there scanlines and mask, subtle convergence.
    config.color_enable          = get_config_int  ("monitorcolor", "color_enable",          kDefColorEnable);
    config.color_blur_h          = get_config_float("monitorcolor", "color_blur_h",          kDefColorBlurH);
    config.color_blur_v          = get_config_float("monitorcolor", "color_blur_v",          kDefColorBlurV);
    config.color_converge        = get_config_float("monitorcolor", "color_converge",        kDefColorConverge);
    config.color_halation        = get_config_float("monitorcolor", "color_halation",        kDefColorHalation);
    config.color_halation_radius = get_config_float("monitorcolor", "color_halation_radius", kDefColorHalationRadius);
    config.color_scanline        = get_config_float("monitorcolor", "color_scanline",        kDefColorScanline);
    config.color_contrast        = get_config_float("monitorcolor", "color_contrast",        kDefColorContrast);
    config.color_brightness      = get_config_float("monitorcolor", "color_brightness",      kDefColorBrightness);
    config.color_saturation      = get_config_float("monitorcolor", "color_saturation",      kDefColorSaturation);
    config.color_mask_type       = get_config_int  ("monitorcolor", "color_mask_type",       kDefColorMaskType);
    config.color_mask_strength   = get_config_float("monitorcolor", "color_mask_strength",   kDefColorMaskStrength);
    config.color_mask_scale      = get_config_float("monitorcolor", "color_mask_scale",      kDefColorMaskScale);

    // Color VECTOR games share the [monitorcolor] knobs with the color raster
    // games, but the shader starts OFF for them: only an explicit color_enable
    // in the game's own ini (written by COLOR MONITOR SETUP during gameplay)
    // turns it on - the aae.ini global value does not carry over. The GUI
    // driver also declares VECTOR_USES_COLOR; it is skipped so a GUI-side
    // menu save doesn't write this forced 0 back to aae.ini as the global.
    if (is_color_vector_attr(Machine->gamedrv->video_attributes) && !emulator_is_gui_active())
        config.color_enable = 0;

    // Load game-specific overrides for select fields
    // Let getpathM join the filename: it uses std::filesystem, so the separator
    // is correct on both platforms. The old hand-appended "\\" produced a
    // filename with a literal backslash on Linux ("ini\game.ini"), so per-game
    // overrides silently never loaded there - every game inherited whatever
    // config the previous game left behind (wrong aspect on vertical games from
    // the GUI being the visible symptom) - and per-game SAVES (g_gameIniPath is
    // reused by my_set_config_value) landed in a junk file of that name.
    temppath = getpathM("ini", (std::string(Machine->gamedrv->name) + ".ini").c_str());
    aae_strcpy(g_gameIniPath, sizeof(g_gameIniPath), temppath.c_str());
    if (file_exists(g_gameIniPath)) {
        SetIniFile(g_gameIniPath);
        LOG_INFO("Game Config Path: %s", g_gameIniPath);

        // somegame.ini available - video override options
        config.bezel = get_config_int("main", "bezel", config.bezel);
        config.artwork = get_config_int("main", "artwork", config.artwork);
        config.artcrop = get_config_int("main", "artcrop", config.artcrop);
        config.overlay = get_config_int("main", "overlay", config.overlay);
        config.explode_point_size = get_config_int("main", "explode_point_size", config.explode_point_size);
        config.fire_point_size = get_config_int("main", "fire_point_size", config.fire_point_size);
        config.vecglow = get_config_int("main", "vectorglow", config.vecglow);
        config.vectrail = get_config_int("main", "vectortrail", config.vectrail);
        config.starwars_fuzz = get_config_int("main", "starwars_fuzz", config.starwars_fuzz);
        config.starwars_yoke_cal = get_config_int("main", "starwars_yoke_cal", config.starwars_yoke_cal);
        config.redbaron_pot_cal = get_config_int("main", "redbaron_pot_cal", config.redbaron_pot_cal);
        config.glow_filter  = get_config_int("main", "glow_filter", config.glow_filter);
        config.glow2_gain   = get_config_float("main", "glow2_gain",   config.glow2_gain);
        config.glow2_spread = get_config_float("main", "glow2_spread", config.glow2_spread);
        config.glow2_tail   = get_config_float("main", "glow2_tail",   config.glow2_tail);
        config.glow2_core   = get_config_float("main", "glow2_core",   config.glow2_core);
        {
            // A missing key or an unrecognised value keeps the global setting
            // (same rule as the global load above: only off/on/auto count).
            const char* h = get_config_string("main", "hdr", "");
            config.hdr = (h && strcmp(h, "off") == 0)  ? hdr::kModeOff
                       : (h && strcmp(h, "on") == 0)   ? hdr::kModeOn
                       : (h && strcmp(h, "auto") == 0) ? hdr::kModeAuto
                                                       : config.hdr;
        }
        config.hdr_paper_white = get_config_float("main", "hdr_paper_white", config.hdr_paper_white);
        config.hdr_beam_peak   = get_config_float("main", "hdr_beam_peak",   config.hdr_beam_peak);
        config.hdr_beam_curve  = get_config_float("main", "hdr_beam_curve",  config.hdr_beam_curve);
        config.hdr_shot_boost  = get_config_float("main", "hdr_shot_boost",  config.hdr_shot_boost);
        config.gain = get_config_int("main", "gain", config.gain);
        config.line_smoothing  = get_config_float("main", "line_smoothing",  config.line_smoothing);
        config.corner_strength = get_config_float("main", "corner_strength", config.corner_strength);
        config.shots_textured  = get_config_int  ("main", "shots_textured",  config.shots_textured);
        config.prescale = get_config_float("main", "prescale", config.prescale);
        config.vid_rotate = get_config_int("main", "vid_rotate", config.vid_rotate);
        config.anisfilter = get_config_int("main", "anisfilter", config.anisfilter);
        config.translucent = get_config_int("main", "translucent", config.translucent);
        config.m_line = get_config_int("main", "m_line", config.m_line);
        config.m_point = get_config_int("main", "m_point", config.m_point);
        config.linewidth = get_config_float("main", "linewidth", config.linewidth);
        config.pointsize = get_config_float("main", "pointsize", config.pointsize);
        config.raster_effect = get_config_string("main", "raster_effect", config.raster_effect);
        config.game_aspect = get_config_string("main", "game_aspect", config.game_aspect);

        // Per-game system rotation override (e.g. for cab-specific setups)
        config.system_rotation = get_config_int("main", "system_rotation", config.system_rotation);

        // Per-game DVG engine override (asteroid family only; see config.h)
        {
            const char* d = get_config_string("main", "dvg_engine",
                (config.dvg_engine == DVG_ENGINE_VECSIM) ? "vecsim" : "mame");
            config.dvg_engine = (d && strcmp(d, "vecsim") == 0) ? DVG_ENGINE_VECSIM : DVG_ENGINE_MAME;
            config.dvg_engine_pending = config.dvg_engine; // VIDEO SETUP edits this
        }

        // Per-game DISPLAY SYNC override (246.09375 Hz boards; see machine_clock.h)
        {
            const char* ds = get_config_string("main", "display_sync",
                (config.display_sync == DISPLAY_SYNC_BOARD) ? "board" : "lock60");
            config.display_sync = (ds && strcmp(ds, "board") == 0) ? DISPLAY_SYNC_BOARD : DISPLAY_SYNC_LOCK60;
            config.display_sync_pending = config.display_sync; // VIDEO SETUP edits this
        }

        // somegame.ini available - sound override options
        config.psnoise = get_config_int("main", "psnoise", config.psnoise);
        config.hvnoise = get_config_int("main", "hvnoise", config.hvnoise);
        config.pshiss = get_config_int("main", "pshiss", config.pshiss);

        // Volumes are stored as real byte volumes (0..255) only.
        config.mainvol = clamp_int(get_config_int("main", "mainvol", config.mainvol), 0, 255);
        config.pokeyvol = clamp_int(get_config_int("main", "pokeyvol", config.pokeyvol), 0, 255);
        config.samplevol = clamp_int(get_config_int("main", "samplevol", config.samplevol), 0, 255);
        config.noisevol = clamp_int(get_config_int("main", "noisevol", config.noisevol), 0, 255);

        config.samplerate = get_config_int("main", "samplerate", config.samplerate);

        // Per-game mono monitor overrides.
        config.mono_enable          = get_config_int  ("monitormono", "mono_enable",          config.mono_enable);
        config.mono_blur_h          = get_config_float("monitormono", "mono_blur_h",          config.mono_blur_h);
        config.mono_blur_v          = get_config_float("monitormono", "mono_blur_v",          config.mono_blur_v);
        config.mono_halation        = get_config_float("monitormono", "mono_halation",        config.mono_halation);
        config.mono_halation_radius = get_config_float("monitormono", "mono_halation_radius", config.mono_halation_radius);
        config.mono_scanline        = get_config_float("monitormono", "mono_scanline",        config.mono_scanline);
        config.mono_contrast        = get_config_float("monitormono", "mono_contrast",        config.mono_contrast);
        config.mono_brightness      = get_config_float("monitormono", "mono_brightness",      config.mono_brightness);
        config.mono_tint            = get_config_int  ("monitormono", "mono_tint",            config.mono_tint);

        // Per-game color monitor overrides.
        config.color_enable          = get_config_int  ("monitorcolor", "color_enable",          config.color_enable);
        config.color_blur_h          = get_config_float("monitorcolor", "color_blur_h",          config.color_blur_h);
        config.color_blur_v          = get_config_float("monitorcolor", "color_blur_v",          config.color_blur_v);
        config.color_converge        = get_config_float("monitorcolor", "color_converge",        config.color_converge);
        config.color_halation        = get_config_float("monitorcolor", "color_halation",        config.color_halation);
        config.color_halation_radius = get_config_float("monitorcolor", "color_halation_radius", config.color_halation_radius);
        config.color_scanline        = get_config_float("monitorcolor", "color_scanline",        config.color_scanline);
        config.color_contrast        = get_config_float("monitorcolor", "color_contrast",        config.color_contrast);
        config.color_brightness      = get_config_float("monitorcolor", "color_brightness",      config.color_brightness);
        config.color_saturation      = get_config_float("monitorcolor", "color_saturation",      config.color_saturation);
        config.color_mask_type       = get_config_int  ("monitorcolor", "color_mask_type",       config.color_mask_type);
        config.color_mask_strength   = get_config_float("monitorcolor", "color_mask_strength",   config.color_mask_strength);
        config.color_mask_scale      = get_config_float("monitorcolor", "color_mask_scale",      config.color_mask_scale);
    }

    // Clamp mono monitor knobs to the shader's designed ranges (same limits
    // as the PET emulator's tuning table) so a hand-edited ini can't push
    // the effect into broken territory.
    auto clamp_float = [](float v, float lo, float hi) -> float {
        if (v < lo) return lo;
        if (v > hi) return hi;
        return v;
        };
    config.mono_enable          = clamp_int  (config.mono_enable,          0, 1);
    config.mono_blur_h          = clamp_float(config.mono_blur_h,          0.0f, 2.5f);
    config.mono_blur_v          = clamp_float(config.mono_blur_v,          0.0f, 1.0f);
    config.mono_halation        = clamp_float(config.mono_halation,        0.0f, 1.0f);
    config.mono_halation_radius = clamp_float(config.mono_halation_radius, 1.0f, 16.0f);
    config.mono_scanline        = clamp_float(config.mono_scanline,        0.0f, 1.0f);
    config.mono_contrast        = clamp_float(config.mono_contrast,        1.0f, 3.0f);
    config.mono_brightness      = clamp_float(config.mono_brightness,      0.0f, 0.25f);
    config.mono_tint            = clamp_int  (config.mono_tint,            0, 2);

    config.color_enable          = clamp_int  (config.color_enable,          0, 2);
    config.color_blur_h          = clamp_float(config.color_blur_h,          0.0f, 2.5f);
    config.color_blur_v          = clamp_float(config.color_blur_v,          0.0f, 1.0f);
    config.color_converge        = clamp_float(config.color_converge,        0.0f, 2.0f);
    config.color_halation        = clamp_float(config.color_halation,        0.0f, 1.0f);
    config.color_halation_radius = clamp_float(config.color_halation_radius, 1.0f, 16.0f);
    config.color_scanline        = clamp_float(config.color_scanline,        0.0f, 1.0f);
    config.color_contrast        = clamp_float(config.color_contrast,        1.0f, 3.0f);
    config.color_brightness      = clamp_float(config.color_brightness,      0.0f, 0.25f);
    config.color_saturation      = clamp_float(config.color_saturation,      0.0f, 2.0f);
    config.color_mask_type       = clamp_int  (config.color_mask_type,       0, 2);
    config.color_mask_strength   = clamp_float(config.color_mask_strength,   0.0f, 1.0f);
    config.color_mask_scale      = clamp_float(config.color_mask_scale,      1.0f, 6.0f);

    config.linewidth = config.m_line * 0.1f;
    config.pointsize = config.m_point * 0.1f;

    LOG_INFO("Configured Mame Rom Path is %s", config.exrompath);
}

void setup_video_config(const char* section) {

    LOG_DEBUG("SETUP VIDEO CONFIG CALLED");
    std::string name = Machine->gamedrv->name;

    // video.ini carries the on-screen geometry for EVERY game.
    // video_vecsim.ini (named video2.ini before 2026-11) is a second set of
    // rects for the VECSIM DVG engine - but only for the drivers that actually
    // consult config.dvg_engine (the Asteroids family and Omega Race, see
    // config.h). Every other vector game is hard-wired to the MAME engine and
    // has no section there.
    //
    // Why two calibrations: the MAME path (mame_vector.cpp vector_update)
    // stretches the driver's visible area to 0..1024 on each axis, while
    // VECSIM hands its raw (x - xmin, ymax - y) coordinates straight to
    // add_line. The same rect therefore shows the MAME picture 1024/880 too
    // tall for the asteroid family. Converting a VECSIM rect to MAME keeps
    // left and top: right = L + (R-L)*width/1024, bottom = T - (T-B)*height/1024.
    //
    // Selecting the file globally off the flag therefore stranded all of them
    // (~38 sections, the whole Cinematronics set among them) on the
    // 0/1024/0/1024 defaults below - no bezel/crop rect, and for the
    // Cinematronics games no Y-flip, since these encode the flip by inverting
    // the rect (solarq: bottom=1023, top=0). Choose per game instead: take
    // video_vecsim.ini only when it has something to say about THIS game.
    std::string temppath = getpathM(0, "video.ini");
    if (config.dvg_engine == DVG_ENGINE_VECSIM)
    {
        // Old installs may still have only the pre-rename video2.ini.
        const char* altName = "video_vecsim.ini";
        if (!file_exists(getpathM(0, altName)) && file_exists(getpathM(0, "video2.ini")))
        {
            altName = "video2.ini";
            LOG_INFO("VIDEO CONFIG: no video_vecsim.ini - using the old video2.ini");
        }
        const std::string alt = getpathM(0, altName);
        SetIniFile(alt.c_str());
        if (has_config_section(name))
            temppath = alt;
        else
            LOG_INFO("VIDEO CONFIG: no [%s] in %s - using video.ini", name.c_str(), altName);
    }
    aae_strcpy(g_videoIniPath, sizeof(g_videoIniPath), temppath.c_str());
    SetIniFile(g_videoIniPath);

    // A driver may ask for another set's geometry: the Tempest Multigame's
    // banks map to the sets they contain (tempmg_setbank), so Vector Breakout
    // inside the multigame gets its own [vbrakout] rect. Fall back to the
    // driver's own section when the requested one is absent.
    if (section && has_config_section(section))
        name = section;
    else if (section)
        LOG_INFO("VIDEO CONFIG: no [%s] section - using [%s]", section, name.c_str());

    const char* scalePrefix = "full";
    if (config.bezel && !config.artcrop)  scalePrefix = "bezel";
    else if (config.bezel && config.artcrop) scalePrefix = "crop";

    auto key = [&](const char* suffix) -> std::string {
        return std::string(scalePrefix) + suffix;
        };

    // Default Bezel Settings.
    bezelzoom = 1.0;
    bezelx = 0;
    bezely = 0;

    if (config.bezel && config.artcrop == 0)
    {
        bezelzoom = 1.0;
        bezelx = 0;
        bezely = 0;
    }
    else if (config.bezel && config.artcrop)
    {
        bezelzoom = get_config_float(name.c_str(), "bezcropzoom", 1.0f);
        bezelx = get_config_int(name.c_str(), "bezcropx", 0);
        bezely = get_config_int(name.c_str(), "bezcropy", 0);
    }
   
    // An empty key ("bezel_left=") reads back as "" and atoi("") is 0, not the
    // default, so a section with blank bezel/crop keys (ripoff, demon,
    // spacewar...) produced a 0x0 rect and the game vanished in that mode -
    // and the -debug arrows then had to walk each side out from 0. Read the
    // four values as a set: if any is blank or the rect has no area, start
    // from the full_ rect (then 0..1024), so -debug has a visible picture to
    // adjust and F2 saves a real rect.
    auto read_rect = [&](const char* prefix, int& l, int& r, int& b, int& t) -> bool {
        const std::string p(prefix);
        const std::string sl = get_config_string(name, p + "_left", "");
        const std::string sr = get_config_string(name, p + "_right", "");
        const std::string sb = get_config_string(name, p + "_bottom", "");
        const std::string st = get_config_string(name, p + "_top", "");
        if (sl.empty() || sr.empty() || sb.empty() || st.empty())
            return false;
        l = atoi(sl.c_str()); r = atoi(sr.c_str());
        b = atoi(sb.c_str()); t = atoi(st.c_str());
        return l != r && b != t;
        };

    int l = 0, r = 1024, b = 0, t = 1024;
    if (!read_rect(scalePrefix, l, r, b, t))
    {
        if (strcmp(scalePrefix, "full") != 0 && read_rect("full", l, r, b, t))
            LOG_INFO("VIDEO CONFIG: [%s] %s_ rect blank or empty - using full_ rect", name.c_str(), scalePrefix);
        else
        {
            l = 0; r = 1024; b = 0; t = 1024;
            LOG_INFO("VIDEO CONFIG: [%s] %s_ rect blank or empty - using 0..1024", name.c_str(), scalePrefix);
        }
    }
    game_rect_left = l;
    game_rect_right = r;
    game_rect_bottom = b;
    game_rect_top = t;

    LOG_INFO("VIDEO CONFIG: Left %d, Right %d, Bottom %d, Top %d ", game_rect_left, game_rect_right, game_rect_bottom, game_rect_top);
}


void setup_game_config() {
    config.dvg_engine_selectable = 0; // the driver's init sets it again if it honors dvg_engine
    setup_config();
    set_points_lines();
}


void sanity_check_config()
{
    //SANITY CHECKS GO HERE
    if (config.prescale < 1 || config.prescale > 5)
    {
        LOG_INFO("!!!!!Raster prescale set to unsupported value, supported values are 1 - 5");
        procres_fatal(AAE_EXIT_INVALID_CONFIG, "AAE: invalid configuration: prescale=%g (allowed: 1 to 5)", (double)config.prescale);
        config.prescale = 2; have_error = 3;
    }

    // Only the two beam-buffer sizes are offered: 1 -> 1024x1024,
    // 2 -> 2048x2048. Higher factors are not clamped-to but rejected, because
    // 3 would ask for a 3072-square target whose per-frame mip cascade costs
    // more than the extra smoothness is worth on any GPU this runs on.
    if (config.vk_ssaa != 1 && config.vk_ssaa != 2)
    {
        LOG_INFO("!!!!!vk_ssaa set to unsupported value, supported values are 1 (1024x1024 beam buffer) or 2 (2048x2048)");
        procres_fatal(AAE_EXIT_INVALID_CONFIG, "AAE: invalid configuration: vk_ssaa=%d (allowed: 1 or 2)", (int)config.vk_ssaa);
        config.vk_ssaa = 1; have_error = 3;
    }

    // HDR settings: clamp to the ranges in hdr_math.h (display peak unknown here).
    {
        hdr::Settings hs;
        hs.mode       = config.hdr;
        hs.paperWhite = config.hdr_paper_white;
        hs.beamPeak   = config.hdr_beam_peak;
        hs.curve      = config.hdr_beam_curve;
        hs = hdr::ClampSettings(hs, 0.0f);
        config.hdr             = hs.mode;
        config.hdr_paper_white = hs.paperWhite;
        config.hdr_beam_peak   = hs.beamPeak;
        config.hdr_beam_curve  = hs.curve;
        config.hdr_shot_boost  = hdr::ClampShotBoost(config.hdr_shot_boost);
    }

    // Diagnostic toggle, so anything non-zero means "on" - but pin it to 0/1
    // so the log line and the profiler's own gate agree.
    if (config.vk_profile != 0)
        config.vk_profile = 1;

    if (config.anisfilter < 2 || config.anisfilter > 16 || (config.anisfilter % 2 != 0))
    {
        if (config.anisfilter != 0) { //FINAL CHECK
            LOG_INFO("!!!!!Ansitropic Filterings set to unsupported value, supported values are 2,4,8,16 !!!!!");
            procres_fatal(AAE_EXIT_INVALID_CONFIG, "AAE: invalid configuration: anisfilter=%d (allowed: 0, 2, 4, 8 or 16)", (int)config.anisfilter);
            have_error = 3;
            config.anisfilter = 0; //RESET TIL FIXED
        }
    }

    if (config.priority < 0 || config.priority > 4)
    {
        LOG_INFO("!!!!!Priority set to unsupported value, supported values are 0,1,2,3,4 - defaulted to 1!!!!!");
        config.priority = 1;
    }

    // Vector glow and trail effects are only meaningful for vector games.
    // Force them off for any raster game regardless of ini settings.
    if (Machine && Machine->drv && (Machine->drv->video_attributes & VIDEO_RASTER_CLASS_MASK))
    {
        if (config.vecglow)
        {
            LOG_INFO("sanity_check_config: vecglow disabled (raster game).");
            config.vecglow = 0;
        }
        if (config.vectrail)
        {
            LOG_INFO("sanity_check_config: vectrail disabled (raster game).");
            config.vectrail = 0;
        }
    }

}
// Writes an int, float, or string value to either aae.ini or game.ini
void my_set_config_value(const char* section, const char* key, const std::string& value, int path) {
    // path==0 writes to the global aae.ini in the program root.
    // path!=0 writes to the per-game ini under ini\ (game name).
    const char* target_path = (path == 0) ? g_aaeIniPath : g_gameIniPath;

    SetIniFile(target_path);
    set_config_string(section, key, value.c_str());
    LOG_DEBUG("INI SAVE [%s] %s.%s = %s", target_path, section, key, value.c_str());
}

void my_set_config_int(const char* section, const char* key, int val, int path) {
    my_set_config_value(section, key, std::to_string(val), path);
}

void my_set_config_float(const char* section, const char* key, float val, int path) {
    my_set_config_value(section, key, std::to_string(val), path);
}

void my_set_config_string(const char* section, const char* key, const char* val, int path) {
    my_set_config_value(section, key, std::string(val), path);
}

// Sets the MAME ROM and/or artwork folder at run time (see config.h).
void config_set_ext_paths(const char* romDir, const char* artDir)
{
    // config.exrompath / exartpath point into these, so they live as long as
    // the program does. Assigning a new value never leaves a stale pointer:
    // the pointer is refreshed right after each assignment.
    static std::string s_romPath;
    static std::string s_artPath;

    if (romDir && romDir[0]) {
        my_set_config_string("main", "mame_rom_path", romDir, 0);
        s_romPath = romDir;
        config.exrompath = &s_romPath[0];
    }
    if (artDir && artDir[0]) {
        my_set_config_string("main", "mame_artwork_path", artDir, 0);
        s_artPath = artDir;
        config.exartpath = &s_artPath[0];
    }
    fe::invalidate_files();
    LOG_INFO("MAME ROM path is now %s, artwork path is now %s",
             config.exrompath ? config.exrompath : "", config.exartpath ? config.exartpath : "");
}

// aae.ini [input] cabinet_controls. Unknown or empty text means AUTO.
int cabinet_controls_from_string(const char* s)
{
    if (s) {
        if (aae_stricmp(s, "software") == 0) return CAB_CONTROLS_SOFTWARE;
        if (aae_stricmp(s, "apac") == 0)     return CAB_CONTROLS_APAC;
        if (aae_stricmp(s, "off") == 0)      return CAB_CONTROLS_OFF;
    }
    return CAB_CONTROLS_AUTO;
}

const char* cabinet_controls_to_string(int v)
{
    switch (v) {
    case CAB_CONTROLS_SOFTWARE: return "software";
    case CAB_CONTROLS_APAC:     return "apac";
    case CAB_CONTROLS_OFF:      return "off";
    default:                    return "auto";
    }
}

// Parse a "W:H" aspect string ("4:3", "16:9"...). Returns w/h, or 0 for
// "AUTO"/empty/unparsable (callers treat 0 as "no override").
float aspect_from_string(const char* s)
{
    if (!s || !s[0]) return 0.0f;
    if (aae_stricmp(s, "AUTO") == 0) return 0.0f;
    float w = 0.0f, h = 0.0f;
#ifdef _WIN32
    // sscanf_s on Windows: MSVC raises C4996 for plain sscanf and this project
    // builds with that as an error. For %f with no string conversions the two
    // take identical arguments.
    if (sscanf_s(s, "%f:%f", &w, &h) == 2 && w > 0.0f && h > 0.0f)
#else
    if (sscanf(s, "%f:%f", &w, &h) == 2 && w > 0.0f && h > 0.0f)
#endif
        return w / h;
    return 0.0f;
}
