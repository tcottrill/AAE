//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#include "joy_shape_pass.h"
#include <chrono>
#include <cmath>

using namespace stickshape;

static_assert(MAX_JOYSTICK_BUTTONS >= 16, "the shaping pass writes buttons 14 and 15");

static JoyShapeSettings g_settings;   // constant-initialised to the defaults (see JoyShapeSettings)

static stickshape::DigitalState g_latch[MAX_JOYSTICKS][MAX_JOYSTICK_STICKS][MAX_JOYSTICK_AXIS];
static stickshape::ButtonState  g_trig[MAX_JOYSTICKS][2];
static stickshape::Gate4        g_gate4[MAX_JOYSTICKS][MAX_JOYSTICK_STICKS];   // the gate's previous result per stick

JoyShapeSettings joy_shape_default_settings()
{
    JoyShapeSettings s;
    s.pad = Params{};
    s.pad.deadzone = 0.10f; s.pad.saturation = 1.0f; s.pad.threshold = 0.25f;
    s.pad.hysteresis = 0.0f; s.pad.radial = true;
    s.arcade = Params{};
    s.arcade.deadzone = 0.0f; s.arcade.saturation = 1.0f; s.arcade.threshold = 0.5f;
    s.arcade.hysteresis = 0.0f; s.arcade.radial = false;
    s.analog = s.arcade;
    s.trigger_threshold = 0.12f;
    return s;
}

// Per-device slots: main thread only, no lock (same rule as g_settings).
static JoyDeviceShape g_slot[MAX_JOYSTICKS];
static bool           g_slot_resolved[MAX_JOYSTICKS];
static bool           g_require_resolve = false;

// Smoothing state (main thread only). Per device: the time of its last smoothed apply; per stick:
// whether the previous smoothed values below are valid. A device or stick without valid state takes
// its target as is (no lag from a stale value).
static double g_sm_time[MAX_JOYSTICKS];
static bool   g_sm_time_valid[MAX_JOYSTICKS];
static bool   g_sm_valid[MAX_JOYSTICKS][MAX_JOYSTICK_STICKS];
static float  g_sm_prev[MAX_JOYSTICKS][MAX_JOYSTICK_STICKS][MAX_JOYSTICK_AXIS];

static double (*g_clock)() = nullptr;

void joy_shape_set_clock_for_test(double (*now_seconds)()) { g_clock = now_seconds; }

static double clock_now()
{
    if (g_clock) return g_clock();
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void reset_smoothing(int i)
{
    g_sm_time_valid[i] = false;
    for (int st = 0; st < MAX_JOYSTICK_STICKS; ++st) g_sm_valid[i][st] = false;
}

static Params sanitize_params(Params p, const Params& fb)
{
    if (!(p.saturation > 0.0f)) p.saturation = fb.saturation;   // 0 (an unset struct) would read any deflection as full
    return Sanitize(p, fb);
}

static float sanitize_trigger(float t, float fb)
{
    if (!(t > 0.0f)) t = fb;   // also catches NaN
    if (t > 1.0f) t = 1.0f;
    return t;
}

// Main thread only (set from setup_config, read by the poll in the same loop): no lock.
void joystick_set_shape_settings(const JoyShapeSettings& s)
{
    const JoyShapeSettings def = joy_shape_default_settings();
    JoyShapeSettings n = s;
    n.pad = sanitize_params(s.pad, def.pad);
    n.arcade = sanitize_params(s.arcade, def.arcade);
    n.analog = sanitize_params(s.analog, def.arcade);
    n.trigger_threshold = sanitize_trigger(s.trigger_threshold, def.trigger_threshold);
    g_settings = n;
}
JoyShapeSettings joystick_get_shape_settings() { return g_settings; }

// Trigger calibration identity: min 0, max 1 (centre unused).
static bool trigger_cal_is_identity(const NormCal& c) { return c.min == 0.0f && c.max == 1.0f; }

void joystick_set_device_shape(int index, const JoyDeviceShape& d)
{
    if (index < 0 || index >= MAX_JOYSTICKS) return;
    const JoyShapeSettings def = joy_shape_default_settings();
    JoyDeviceShape n = d;
    n.params = sanitize_params(d.params, d.cls == JoyClass::Gamepad ? def.pad : def.arcade);
    n.trigger_threshold = sanitize_trigger(d.trigger_threshold, def.trigger_threshold);
    n.has_cal = false;
    for (int st = 0; st < MAX_JOYSTICK_STICKS; ++st) {
        n.has_cal = n.has_cal || n.swap_xy[st];
        for (int a = 0; a < MAX_JOYSTICK_AXIS; ++a)
            n.has_cal = n.has_cal || n.invert[st][a] || !IsIdentity(n.cal[st][a]);
    }
    for (int t = 0; t < 2; ++t)
        n.has_cal = n.has_cal || !trigger_cal_is_identity(n.trigger_cal[t]);
    n.feel = SanitizeFeel(d.feel);
    n.has_feel = !IsDefault(n.feel);
    // Smoothing state restarts only when the smoothing time changes (or the slot is new), so a menu
    // tweak of another setting does not make the stick jump.
    if (!g_slot_resolved[index] || g_slot[index].feel.smoothing_tau != n.feel.smoothing_tau)
        reset_smoothing(index);
    g_slot[index] = n;
    g_slot_resolved[index] = true;
}
bool joystick_get_device_shape(int index, JoyDeviceShape* out)
{
    if (index < 0 || index >= MAX_JOYSTICKS || !g_slot_resolved[index]) return false;
    if (out) *out = g_slot[index];
    return true;
}
void joystick_clear_device_shape(int index)
{
    if (index < 0 || index >= MAX_JOYSTICKS) return;
    g_slot[index] = JoyDeviceShape{};
    g_slot_resolved[index] = false;
    reset_smoothing(index);
}
void joystick_shape_require_resolve(bool on) { g_require_resolve = on; }

static void write_axis(JOYSTICK_AXIS_INFO& ax, float shaped, const DigitalState& d)
{
    ax.shaped = shaped;
    ax.pos = (int)ToInt8(shaped);
    ax.d1 = d.neg ? 1 : 0;
    ax.d2 = d.pos ? 1 : 0;
}

void joy_shape_apply(JOYSTICK_INFO* joys, int count, const JoyShapeSettings& s)
{
    if (!joys) return;
    if (count > MAX_JOYSTICKS) count = MAX_JOYSTICKS;
    double now = 0.0;          // read lazily, once per call, only if a resolved slot smooths
    bool have_now = false;
    for (int i = 0; i < count; ++i) {
        JOYSTICK_INFO& j = joys[i];
        const bool resolved = g_slot_resolved[i];
        int ns = j.num_sticks;
        if (ns > MAX_JOYSTICK_STICKS) ns = MAX_JOYSTICK_STICKS;
        if (!resolved && g_require_resolve) {
            j.trigger_shaped[0] = 0.0f; j.trigger_shaped[1] = 0.0f;
            // Unresolved device: reads neutral. Buttons and unsigned extras stay as the backend wrote them.
            for (int st = 0; st < ns; ++st) {
                JOYSTICK_STICK_INFO& stick = j.stick[st];
                stick.gate4 = 0;
                g_gate4[i][st] = Gate4::None;
                if (!stick.has_raw || (stick.flags & JOYFLAG_UNSIGNED)) continue;
                int na = stick.num_axis;
                if (na > MAX_JOYSTICK_AXIS) na = MAX_JOYSTICK_AXIS;
                for (int a = 0; a < na; ++a) {
                    g_latch[i][st][a] = DigitalState{};
                    write_axis(stick.axis[a], 0.0f, g_latch[i][st][a]);
                }
            }
            g_trig[i][0] = ButtonState{};
            g_trig[i][1] = ButtonState{};
            reset_smoothing(i);
            continue;
        }
        const Params& p = resolved ? g_slot[i].params : (j.is_gamepad ? s.pad : s.arcade);
        const float trigger_threshold = resolved ? g_slot[i].trigger_threshold : s.trigger_threshold;
        const bool round_dz = resolved ? p.radial : (j.is_gamepad != 0);
        // Only a resolved slot with calibration, invert or swap gets a pointer; otherwise the
        // calibration arrays are never touched (rule 2: identical to the phase 1 values).
        const JoyDeviceShape* cs = (resolved && g_slot[i].has_cal) ? &g_slot[i] : nullptr;
        // Same for feel: a pointer only for a slot whose feel is not the default.
        const Feel* fs = (resolved && g_slot[i].has_feel) ? &g_slot[i].feel : nullptr;
        const bool smoothing = fs && fs->smoothing_tau > 0.0f;
        float sm_dt = 0.0f, sm_k = -1.0f;
        double sm_now = 0.0;
        if (smoothing) {
            if (!have_now) { now = clock_now(); have_now = true; }
            sm_now = now;
            sm_dt = g_sm_time_valid[i] ? (float)(sm_now - g_sm_time[i]) : 0.0f;
            // One exp per device: the one-pole gain, as Smooth() computes it. -1 = take Smooth's own
            // path (dt <= 0 returns the previous value).
            if (sm_dt > 0.0f) {
                sm_k = 1.0f - std::exp(-sm_dt / fs->smoothing_tau);
                sm_k = sm_k < 0.0f ? 0.0f : (sm_k > 1.0f ? 1.0f : sm_k);
            }
        }
        for (int st = 0; st < ns; ++st) {
            JOYSTICK_STICK_INFO& stick = j.stick[st];
            stick.gate4 = 0;
            if (!stick.has_raw) { g_gate4[i][st] = Gate4::None; continue; }
            int na = stick.num_axis;
            if (na > MAX_JOYSTICK_AXIS) na = MAX_JOYSTICK_AXIS;
            // The values the thresholds and the shaping read: the backend's raw, or (slot with
            // calibration / invert / swap) the transformed copy. raw itself is never written.
            float in[MAX_JOYSTICK_AXIS];
            for (int a = 0; a < na; ++a) in[a] = stick.axis[a].raw;
            if (cs) {
                for (int a = 0; a < na; ++a) {
                    float v = Calibrate(in[a], cs->cal[st][a]);
                    in[a] = cs->invert[st][a] ? -v : v;
                }
                if (na == 2 && cs->swap_xy[st]) { const float t = in[0]; in[0] = in[1]; in[1] = t; }
            }
            if (stick.flags & JOYFLAG_UNSIGNED) {
                g_gate4[i][st] = Gate4::None;
                for (int a = 0; a < na; ++a)
                    stick.axis[a].shaped = ShapeAxis(in[a], p);   // legacy pos/d1/d2 stay
                if (fs)   // curve and anti-dead-zone only; extras are never smoothed
                    for (int a = 0; a < na; ++a)
                        stick.axis[a].shaped = ApplyFeelAxis(stick.axis[a].shaped, *fs);
                continue;
            }
            float out[MAX_JOYSTICK_AXIS] = {0, 0, 0};
            if (round_dz && na == 2) {
                Vec2 v = ShapeStick({in[0], in[1]}, p);
                out[0] = v.x; out[1] = v.y;
            } else {
                for (int a = 0; a < na; ++a) out[a] = ShapeAxis(in[a], p);
            }
            if (fs) {
                if (round_dz && na == 2) {
                    Vec2 v = ApplyFeelStick({out[0], out[1]}, *fs);
                    out[0] = v.x; out[1] = v.y;
                } else {
                    for (int a = 0; a < na; ++a) out[a] = ApplyFeelAxis(out[a], *fs);
                }
                if (smoothing) {
                    // The first apply (no valid state) takes the target as is. A repeat apply at the
                    // same time has dt 0, and Smooth leaves the value where it is.
                    const bool have_prev = g_sm_time_valid[i] && g_sm_valid[i][st];
                    for (int a = 0; a < na; ++a) {
                        if (have_prev) {
                            const float pv = g_sm_prev[i][st][a], tg = out[a];
                            if (sm_k >= 0.0f && pv == pv && tg == tg) {
                                // Smooth()'s result with its exp hoisted out of the axis loop.
                                float r = pv + (tg - pv) * sm_k;
                                if (tg == 0.0f && std::fabs(r) < 0.002f) r = 0.0f;
                                out[a] = r;
                            } else {
                                out[a] = Smooth(pv, tg, sm_dt, fs->smoothing_tau);
                            }
                        }
                        g_sm_prev[i][st][a] = out[a];
                    }
                    g_sm_valid[i][st] = true;
                }
            }
            for (int a = 0; a < na; ++a) {
                DigitalState& d = g_latch[i][st][a];
                UpdateDigital(in[a], p, d);
                write_axis(stick.axis[a], out[a], d);
            }
            // 4-way gate: one direction from a plain 2-axis stick, read by 4-way game inputs only.
            if (na == 2) {
                g_gate4[i][st] = UpdateGate4(in[0], in[1], g_latch[i][st][0], g_latch[i][st][1], g_gate4[i][st]);
                stick.gate4 = (int)g_gate4[i][st];
            } else {
                g_gate4[i][st] = Gate4::None;
            }
        }
        if (smoothing) { g_sm_time[i] = sm_now; g_sm_time_valid[i] = true; }
        // D-pad overlay on stick 0 (never touches shaped).
        if (j.num_sticks > 0 && j.stick[0].num_axis >= 2) {
            const int dp[2] = { j.dpad_x, j.dpad_y };
            for (int a = 0; a < 2; ++a) {
                if (dp[a] == 0) continue;
                JOYSTICK_AXIS_INFO& ax = j.stick[0].axis[a];
                ax.pos = dp[a] > 0 ? 127 : -127;
                ax.d1 = dp[a] < 0 ? 1 : 0;
                ax.d2 = dp[a] > 0 ? 1 : 0;
            }
        }
        for (int t = 0; t < 2; ++t) {
            float tv = j.trigger[t];
            if (cs && !trigger_cal_is_identity(cs->trigger_cal[t])) tv = CalibrateUnipolar(tv, cs->trigger_cal[t]);
            j.trigger_shaped[t] = tv;
        }
        if (j.num_triggers == 2) {
            for (int t = 0; t < 2; ++t) {
                ButtonState& b = g_trig[i][t];
                UpdateTrigger(j.trigger_shaped[t], trigger_threshold, p.hysteresis, b);
                if (b.down) j.button[14 + t].b = 1;
            }
        }
    }
}

void joy_shape_clear(JOYSTICK_INFO& j, int index)
{
    for (int st = 0; st < MAX_JOYSTICK_STICKS; ++st) {
        j.stick[st].has_raw = 0;
        j.stick[st].gate4 = 0;
        for (int a = 0; a < MAX_JOYSTICK_AXIS; ++a) {
            JOYSTICK_AXIS_INFO& ax = j.stick[st].axis[a];
            ax.raw = 0.0f; ax.shaped = 0.0f;
            ax.pos = 0; ax.d1 = 0; ax.d2 = 0;
        }
    }
    j.dpad_x = 0; j.dpad_y = 0;
    j.num_triggers = 0;
    j.trigger[0] = 0.0f; j.trigger[1] = 0.0f;
    j.trigger_shaped[0] = 0.0f; j.trigger_shaped[1] = 0.0f;
    if (index >= 0 && index < MAX_JOYSTICKS) {
        for (int st = 0; st < MAX_JOYSTICK_STICKS; ++st)
            for (int a = 0; a < MAX_JOYSTICK_AXIS; ++a)
                g_latch[index][st][a] = DigitalState{};
        for (int st = 0; st < MAX_JOYSTICK_STICKS; ++st) g_gate4[index][st] = Gate4::None;
        g_trig[index][0] = ButtonState{};
        g_trig[index][1] = ButtonState{};
        joystick_clear_device_shape(index);
    }
}
