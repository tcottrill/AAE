//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// stick_shape: portable, dependency-free math for joystick shaping.
// Master copy: C:\Source2026\shared\stick_shape\ (vendored byte-identical).
//
// Usage:
//   AxisCal cal{min, centre, max, invert};
//   float v = Normalize(raw, cal);                 // -1..1 (unipolar: NormalizeUnipolar, 0..1)
//   Vec2 s = ShapeStick({vx, vy}, params);         // 2-axis stick: round dead zone
//   float a = ShapeAxis(v, params);                // 1-axis / arcade: per-axis dead zone
//   UpdateDigital(v, params, state);               // threshold on the RAW value (before dead zone)
//   UpdateTrigger(t01, thr, hyst, buttonState);    // unipolar trigger as a button
//   int8_t b = ToInt8(a);                          // -127..127, never -128
// ShapeAxis / ShapeStick / UpdateDigital expect Params that went through Sanitize
// (saturation > deadzone, hysteresis <= threshold); unsanitised values can divide by zero.
// No globals, no allocation.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace stickshape {

struct Params {
    float deadzone = 0.10f, saturation = 1.00f, threshold = 0.25f, hysteresis = 0.00f;
    bool radial = true;
};

// NaN field -> fallback's value; clamps to 0..1; keeps saturation > deadzone and
// hysteresis <= threshold.
Params Sanitize(Params p, const Params& fallback = Params{});

struct AxisCal { int32_t min, centre, max; bool invert; };
float Normalize(int32_t raw, const AxisCal&);          // -1..1
float NormalizeUnipolar(int32_t raw, const AxisCal&);  // 0..1

struct Vec2 { float x, y; };
Vec2  ShapeStick(Vec2 raw, const Params&);
float ShapeAxis(float raw, const Params&);

struct DigitalState { uint8_t neg = 0, pos = 0; };
void  UpdateDigital(float raw, const Params&, DigitalState&);

struct ButtonState { uint8_t down = 0; };
void  UpdateTrigger(float raw01, float threshold, float hysteresis, ButtonState&);

int8_t ToInt8(float v);                                 // -127..127

// ---- Calibration on already-normalised values -------------------------------
// A NormCal maps a device's real min / rest / max (as the backend reports them
// in -1..1) onto a full -1..0..1 range. The default is the identity.
struct NormCal { float min = -1.0f, centre = 0.0f, max = 1.0f; };
bool  IsIdentity(const NormCal&);
float Calibrate(float v, const NormCal&);               // -1..1: two half-slopes about centre, clamped; NaN -> 0
float CalibrateUnipolar(float v01, const NormCal&);     // 0..1: (v - min) / (max - min), clamped; centre unused

// Learner for one axis: feed rest samples, then sweep samples, then CalFinish.
// POD, caller owns it, NaN samples are ignored.
struct CalLearner {
    int   rest_n = 0;  double rest_sum = 0.0;  float rest_lo = 0.0f, rest_hi = 0.0f;
    float sweep_lo = 0.0f, sweep_hi = 0.0f;  bool swept = false;
};
void CalBegin(CalLearner&);
void CalFeedRest(CalLearner&, float v);
void CalFeedSweep(CalLearner&, float v);

struct CalResult {
    NormCal cal;
    float rest_jitter = 0.0f;         // peak deviation of the rest samples from the centre
    float suggested_deadzone = 0.0f;  // 0..0.30, a whole percent (0 when the rest was noiseless)
    bool  ok = false;                 // enough rest and travel on both sides
    bool  end_resting = false;        // rests at one end (a slider / throttle): centre is mid-range
};
CalResult CalFinish(const CalLearner&);

// ---- Feel: response curve, anti-dead-zone, smoothing ------------------------
// Applied after ShapeStick / ShapeAxis. The default Feel changes nothing: every
// function below returns its input unchanged (exact ==) for a default Feel.
struct Feel { float curve = 1.0f, anti_deadzone = 0.0f, smoothing_tau = 0.0f; };
bool  IsDefault(const Feel&);                 // curve == 1, anti_deadzone == 0, smoothing_tau == 0
Feel  SanitizeFeel(Feel f);                   // curve 0.5..3.0 (NaN -> 1); anti_deadzone 0..0.5 (NaN -> 0); tau 0..0.5 (NaN/negative -> 0)
float ApplyCurve(float shaped, float exponent);        // sign(x) * |x|^exponent; exponent 1 returns x; NaN -> 0
float ApplyAntiDeadzone(float shaped, float adz);      // x != 0: sign(x) * (adz + (1 - adz) * |x|); 0 stays 0; adz 0 returns x
Vec2  ApplyFeelStick(Vec2 shaped, const Feel&);        // curve then anti-dead-zone on the magnitude, direction kept; axes clamped to +-1
float ApplyFeelAxis(float shaped, const Feel&);        // curve then anti-dead-zone on one axis
// One-pole lag: previous + (target - previous) * (1 - exp(-dt / tau)). tau <= 0 returns
// target, dt <= 0 returns previous, a target of exactly 0 snaps to 0 below 0.002.
float Smooth(float previous, float target, float dt_seconds, float tau);

// ---- 4-way gate -------------------------------------------------------------
// For 4-way games: reduce a 2-axis stick to a single direction (a real 4-way stick has a
// restrictor plate). Left = negative x, Up = negative y.
enum class Gate4 : uint8_t { None = 0, Left = 1, Right = 2, Up = 3, Down = 4 };
// x, y: the values the digital thresholds read. dx, dy: the axes' digital latches after
// UpdateDigital. previous: the gate's last result for this stick. sticky_ratio: the
// near-diagonal band (smaller / larger deflection) in which the previous direction is kept.
Gate4 UpdateGate4(float x, float y, const DigitalState& dx, const DigitalState& dy, Gate4 previous, float sticky_ratio = 0.70f);

} // namespace stickshape
