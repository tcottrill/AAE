//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#include "stick_shape.h"

namespace stickshape {

static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

Params Sanitize(Params p, const Params& fb)
{
    if (std::isnan(p.deadzone))   p.deadzone   = fb.deadzone;
    if (std::isnan(p.saturation)) p.saturation = fb.saturation;
    if (std::isnan(p.threshold))  p.threshold  = fb.threshold;
    if (std::isnan(p.hysteresis)) p.hysteresis = fb.hysteresis;
    p.deadzone   = clampf(p.deadzone, 0.0f, 1.0f);
    p.saturation = clampf(p.saturation, 0.0f, 1.0f);
    p.threshold  = clampf(p.threshold, 0.0f, 1.0f);
    p.hysteresis = clampf(p.hysteresis, 0.0f, 1.0f);
    if (p.saturation <= p.deadzone) {
        p.deadzone = std::min(p.deadzone, 0.99f);
        p.saturation = std::min(1.0f, p.deadzone + 0.01f);
    }
    p.hysteresis = std::min(p.hysteresis, p.threshold);
    return p;
}

static float norm_core(int32_t raw, const AxisCal& c, bool bipolar)
{
    float v;
    if (bipolar) {
        if (raw >= c.centre) {
            int64_t span = (int64_t)c.max - c.centre;
            v = span > 0 ? (float)((double)((int64_t)raw - c.centre) / (double)span) : 0.0f;
        } else {
            int64_t span = (int64_t)c.centre - c.min;
            v = span > 0 ? (float)((double)((int64_t)raw - c.centre) / (double)span) : 0.0f;
        }
        v = clampf(v, -1.0f, 1.0f);
    } else {
        int64_t span = (int64_t)c.max - c.min;
        v = span > 0 ? (float)((double)((int64_t)raw - c.min) / (double)span) : 0.0f;
        v = clampf(v, 0.0f, 1.0f);
    }
    if (c.invert) v = bipolar ? -v : 1.0f - v;
    return v;
}

float Normalize(int32_t raw, const AxisCal& c) { return norm_core(raw, c, true); }
float NormalizeUnipolar(int32_t raw, const AxisCal& c) { return norm_core(raw, c, false); }

float ShapeAxis(float v, const Params& p)
{
    float a = std::fabs(v);
    float o;
    if (a <= p.deadzone) o = 0.0f;
    else if (a >= p.saturation) o = 1.0f;
    else o = (a - p.deadzone) / (p.saturation - p.deadzone);
    return v < 0 ? -o : o;
}

Vec2 ShapeStick(Vec2 v, const Params& p)
{
    if (!p.radial) return Vec2{ShapeAxis(v.x, p), ShapeAxis(v.y, p)};
    float m = std::sqrt(v.x * v.x + v.y * v.y);
    if (m <= p.deadzone || m <= 0.0f) return Vec2{0.0f, 0.0f};
    float g = (m - p.deadzone) / (p.saturation - p.deadzone);
    return Vec2{clampf(v.x * g / m, -1.0f, 1.0f), clampf(v.y * g / m, -1.0f, 1.0f)};
}

void UpdateDigital(float raw, const Params& p, DigitalState& s)
{
    float thr = std::max(p.threshold, 1e-4f);
    float rel = thr - p.hysteresis;
    if (s.pos) { if (raw < rel) s.pos = 0; }
    else if (raw >= thr) s.pos = 1;
    if (s.neg) { if (-raw < rel) s.neg = 0; }
    else if (-raw >= thr) s.neg = 1;
}

void UpdateTrigger(float raw01, float threshold, float hysteresis, ButtonState& b)
{
    float thr = std::max(threshold, 1e-4f);
    if (b.down) { if (raw01 < thr - hysteresis) b.down = 0; }
    else if (raw01 >= thr) b.down = 1;
}

int8_t ToInt8(float v)
{
    if (std::isnan(v)) return 0;
    float r = std::round(clampf(v, -1.0f, 1.0f) * 127.0f);
    return (int8_t)r;
}

bool IsIdentity(const NormCal& c) { return c.min == -1.0f && c.centre == 0.0f && c.max == 1.0f; }

float Calibrate(float v, const NormCal& c)
{
    if (std::isnan(v)) return 0.0f;
    if (IsIdentity(c)) return clampf(v, -1.0f, 1.0f);
    float o;
    if (v >= c.centre) {
        float span = c.max - c.centre;
        o = span > 0.0f ? (v - c.centre) / span : 0.0f;
    } else {
        float span = c.centre - c.min;
        o = span > 0.0f ? (v - c.centre) / span : 0.0f;
    }
    if (std::isnan(o)) return 0.0f;
    return clampf(o, -1.0f, 1.0f);
}

float CalibrateUnipolar(float v, const NormCal& c)
{
    if (std::isnan(v)) return 0.0f;
    float span = c.max - c.min;
    if (!(span > 0.0f)) return clampf(v, 0.0f, 1.0f);
    return clampf((v - c.min) / span, 0.0f, 1.0f);
}

void CalBegin(CalLearner& l) { l = CalLearner{}; }

void CalFeedRest(CalLearner& l, float v)
{
    if (std::isnan(v)) return;
    if (l.rest_n == 0) { l.rest_lo = v; l.rest_hi = v; }
    else { l.rest_lo = std::min(l.rest_lo, v); l.rest_hi = std::max(l.rest_hi, v); }
    l.rest_sum += (double)v;
    ++l.rest_n;
}

void CalFeedSweep(CalLearner& l, float v)
{
    if (std::isnan(v)) return;
    if (!l.swept) { l.sweep_lo = v; l.sweep_hi = v; l.swept = true; }
    else { l.sweep_lo = std::min(l.sweep_lo, v); l.sweep_hi = std::max(l.sweep_hi, v); }
}

CalResult CalFinish(const CalLearner& l)
{
    CalResult r;
    if (l.rest_n <= 0) return r;
    float centre = (float)(l.rest_sum / (double)l.rest_n);
    float lo = l.rest_lo, hi = l.rest_hi;
    if (l.swept) { lo = std::min(lo, l.sweep_lo); hi = std::max(hi, l.sweep_hi); }
    if (!std::isfinite(centre) || !std::isfinite(lo) || !std::isfinite(hi)) return r;

    r.rest_jitter = std::max(std::fabs(l.rest_hi - centre), std::fabs(l.rest_lo - centre));

    // Suggested dead zone: 1.5 x the rest deviation, rounded up to a whole percent,
    // at least 1%, none when the rest was noiseless, at most 30%. The small offset
    // keeps float error from turning an exact 2.0 into 3.
    if (r.rest_jitter >= 0.005f) {
        double pct = std::ceil((double)r.rest_jitter * 1.5 * 100.0 - 1e-4);
        pct = std::min(30.0, std::max(1.0, pct));
        r.suggested_deadzone = (float)(pct / 100.0);
    }

    r.end_resting = std::fabs(centre) >= 0.8f;
    r.cal.min = lo;
    r.cal.max = hi;
    if (r.end_resting) {
        r.cal.centre = 0.5f * (lo + hi);
        r.ok = (hi - lo) >= 0.5f;
    } else {
        r.cal.centre = centre;
        r.ok = (centre - lo) >= 0.25f && (hi - centre) >= 0.25f;
    }
    return r;
}

bool IsDefault(const Feel& f) { return f.curve == 1.0f && f.anti_deadzone == 0.0f && f.smoothing_tau == 0.0f; }

Feel SanitizeFeel(Feel f)
{
    f.curve         = std::isnan(f.curve) ? 1.0f : clampf(f.curve, 0.5f, 3.0f);
    f.anti_deadzone = std::isnan(f.anti_deadzone) ? 0.0f : clampf(f.anti_deadzone, 0.0f, 0.5f);
    f.smoothing_tau = std::isnan(f.smoothing_tau) ? 0.0f : clampf(f.smoothing_tau, 0.0f, 0.5f);
    return f;
}

float ApplyCurve(float x, float e)
{
    if (std::isnan(x)) return 0.0f;
    if (e == 1.0f) return x;
    float o = std::pow(std::fabs(x), e);
    return x < 0.0f ? -o : o;
}

float ApplyAntiDeadzone(float x, float adz)
{
    if (std::isnan(x)) return 0.0f;
    if (adz == 0.0f || x == 0.0f) return x;
    float o = adz + (1.0f - adz) * std::fabs(x);
    return x < 0.0f ? -o : o;
}

Vec2 ApplyFeelStick(Vec2 v, const Feel& f)
{
    if (f.curve == 1.0f && f.anti_deadzone == 0.0f) return v;
    float m = std::sqrt(v.x * v.x + v.y * v.y);
    if (!(m > 0.0f)) return Vec2{0.0f, 0.0f};          // zero or NaN
    float mc = std::min(m, 1.0f);
    float m2 = ApplyAntiDeadzone(ApplyCurve(mc, f.curve), f.anti_deadzone);
    float s = m2 / mc;
    return Vec2{clampf(v.x * s, -1.0f, 1.0f), clampf(v.y * s, -1.0f, 1.0f)};
}

float ApplyFeelAxis(float v, const Feel& f)
{
    if (f.curve == 1.0f && f.anti_deadzone == 0.0f) return v;
    return clampf(ApplyAntiDeadzone(ApplyCurve(v, f.curve), f.anti_deadzone), -1.0f, 1.0f);
}

float Smooth(float prev, float target, float dt, float tau)
{
    if (std::isnan(target)) target = 0.0f;
    if (std::isnan(prev)) return target;
    float r;
    if (!(tau > 0.0f)) r = target;
    else if (!(dt > 0.0f)) return prev;
    else {
        float k = 1.0f - std::exp(-dt / tau);
        r = prev + (target - prev) * clampf(k, 0.0f, 1.0f);
    }
    if (target == 0.0f && std::fabs(r) < 0.002f) r = 0.0f;
    return r;
}

Gate4 UpdateGate4(float x, float y, const DigitalState& dx, const DigitalState& dy, Gate4 previous, float sticky_ratio)
{
    const bool xa = dx.neg || dx.pos, ya = dy.neg || dy.pos;
    const Gate4 cx = dx.neg ? Gate4::Left : Gate4::Right;
    const Gate4 cy = dy.neg ? Gate4::Up : Gate4::Down;
    if (!xa && !ya) return Gate4::None;
    if (xa && !ya) return cx;
    if (!xa && ya) return cy;
    const float ax = std::isnan(x) ? 0.0f : std::fabs(x);
    const float ay = std::isnan(y) ? 0.0f : std::fabs(y);
    const float large = std::max(ax, ay), small = std::min(ax, ay);
    const bool prev_ok = (previous == cx || previous == cy);
    if (large > 0.0f && small / large >= sticky_ratio && prev_ok) return previous;
    if (ax > ay) return cx;
    if (ay > ax) return cy;
    return prev_ok ? previous : cx;
}

} // namespace stickshape
