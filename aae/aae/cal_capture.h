//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2025-2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
#pragma once

// ----------------------------------------------------------------------
// State machine of the device page's CALIBRATE flow. Pure logic: it reads a
// JOYSTICK_INFO the caller hands it and never touches the joystick backend,
// the clock or the settings store. The menu supplies the frame time, the
// connected / confirm / cancel flags and, on Done, writes the results.
//
// It learns on the BACKEND values: stick[s].axis[a].raw for sticks that have
// has_raw (signed and unsigned alike) and trigger[t] (never trigger_shaped).
// Phases: Rest (1.5 s, the user lets go) -> Sweep (move to every stop, then
// confirm) -> Done. connected=false or cancel=true ends in Cancelled and
// cal_capture_finish then reports nothing.
// Unit tested on its own (tests/test_cal_capture.cpp).
// ----------------------------------------------------------------------

#include "joystick.h"
#include "stick_shape.h"

enum class CalPhase { Idle, Rest, Sweep, Done, Cancelled };

struct CalCapture {
    CalPhase phase = CalPhase::Idle;
    float rest_left = 0.0f;                         // seconds
    int   num_sticks = 0;  int num_axis[MAX_JOYSTICK_STICKS] = {};   // 0 for a stick without has_raw
    stickshape::CalLearner axis[MAX_JOYSTICK_STICKS][MAX_JOYSTICK_AXIS];
    stickshape::CalLearner trigger[2];  int num_triggers = 0;
};

constexpr float CAL_CAPTURE_REST_SECONDS = 1.5f;

inline void cal_capture_begin(CalCapture& c, const JOYSTICK_INFO& dev)
{
    c = CalCapture{};
    c.phase = CalPhase::Rest;
    c.rest_left = CAL_CAPTURE_REST_SECONDS;
    c.num_sticks = dev.num_sticks < 0 ? 0 : (dev.num_sticks > MAX_JOYSTICK_STICKS ? MAX_JOYSTICK_STICKS : dev.num_sticks);
    for (int s = 0; s < c.num_sticks; ++s) {
        int n = 0;
        if (dev.stick[s].has_raw) {
            n = dev.stick[s].num_axis;
            n = n < 0 ? 0 : (n > MAX_JOYSTICK_AXIS ? MAX_JOYSTICK_AXIS : n);
        }
        c.num_axis[s] = n;
        for (int a = 0; a < n; ++a) stickshape::CalBegin(c.axis[s][a]);
    }
    c.num_triggers = dev.num_triggers == 2 ? 2 : 0;
    for (int t = 0; t < 2 && t < c.num_triggers; ++t) stickshape::CalBegin(c.trigger[t]);
}

// One call per frame with the device's current backend values. connected=false or cancel=true -> Cancelled.
// In Rest, feeds rest samples and moves to Sweep when the time is up. In Sweep, feeds sweep samples;
// confirm=true -> Done (confirm is ignored in Rest).
inline void cal_capture_feed(CalCapture& c, const JOYSTICK_INFO& dev, float dt_seconds, bool connected, bool confirm, bool cancel)
{
    if (c.phase != CalPhase::Rest && c.phase != CalPhase::Sweep) return;
    if (!connected || cancel) { c.phase = CalPhase::Cancelled; return; }
    const bool rest = c.phase == CalPhase::Rest;
    for (int s = 0; s < c.num_sticks; ++s)
        for (int a = 0; a < c.num_axis[s]; ++a) {
            const float v = dev.stick[s].axis[a].raw;
            if (rest) stickshape::CalFeedRest(c.axis[s][a], v);
            else      stickshape::CalFeedSweep(c.axis[s][a], v);
        }
    for (int t = 0; t < 2 && t < c.num_triggers; ++t) {
        if (rest) stickshape::CalFeedRest(c.trigger[t], dev.trigger[t]);
        else      stickshape::CalFeedSweep(c.trigger[t], dev.trigger[t]);
    }
    if (rest) {
        const float dt = dt_seconds > 0.0f ? dt_seconds : 0.0f;
        c.rest_left -= dt;
        if (c.rest_left <= 0.0f) { c.rest_left = 0.0f; c.phase = CalPhase::Sweep; }
    } else if (confirm) {
        c.phase = CalPhase::Done;
    }
}

// True once the stick has really been moved: any stick axis swept at least 0.25 away from its rest
// mean in either direction, or any trigger travelled at least 0.25 (rest and sweep samples together,
// the same span CalFinish uses). Nothing counts before the Sweep phase has fed a sample, and sticks
// without raw values are not part of the capture. The menu refuses a finish press while this is false.
constexpr float CAL_CAPTURE_MOVED = 0.25f;

inline bool cal_capture_moved(const CalCapture& c)
{
    for (int s = 0; s < c.num_sticks; ++s)
        for (int a = 0; a < c.num_axis[s]; ++a) {
            const stickshape::CalLearner& l = c.axis[s][a];
            if (!l.swept || l.rest_n <= 0) continue;
            const float mean = (float)(l.rest_sum / (double)l.rest_n);
            if (l.sweep_hi - mean >= CAL_CAPTURE_MOVED || mean - l.sweep_lo >= CAL_CAPTURE_MOVED) return true;
        }
    for (int t = 0; t < 2 && t < c.num_triggers; ++t) {
        const stickshape::CalLearner& l = c.trigger[t];
        if (!l.swept || l.rest_n <= 0) continue;
        const float hi = l.sweep_hi > l.rest_hi ? l.sweep_hi : l.rest_hi;
        const float lo = l.sweep_lo < l.rest_lo ? l.sweep_lo : l.rest_lo;
        if (hi - lo >= CAL_CAPTURE_MOVED) return true;
    }
    return false;
}

struct CalCaptureResult {
    stickshape::CalResult axis[MAX_JOYSTICK_STICKS][MAX_JOYSTICK_AXIS];
    stickshape::CalResult trigger[2];               // ok = the trigger travelled at least 0.25; cal.min / cal.max are its range
    int   axes_ok = 0, axes_failed = 0;             // has_raw stick axes only
    float suggested_deadzone = 0.0f;                // max over ok, centred (not end-resting) stick axes
};

// Nothing is reported unless the phase is Done.
inline CalCaptureResult cal_capture_finish(const CalCapture& c)
{
    CalCaptureResult r;
    if (c.phase != CalPhase::Done) return r;
    for (int s = 0; s < c.num_sticks; ++s)
        for (int a = 0; a < c.num_axis[s]; ++a) {
            r.axis[s][a] = stickshape::CalFinish(c.axis[s][a]);
            if (r.axis[s][a].ok) {
                ++r.axes_ok;
                if (!r.axis[s][a].end_resting && r.axis[s][a].suggested_deadzone > r.suggested_deadzone)
                    r.suggested_deadzone = r.axis[s][a].suggested_deadzone;
            } else {
                ++r.axes_failed;
            }
        }
    for (int t = 0; t < 2 && t < c.num_triggers; ++t) {
        r.trigger[t] = stickshape::CalFinish(c.trigger[t]);
        r.trigger[t].ok = c.trigger[t].rest_n > 0 && (r.trigger[t].cal.max - r.trigger[t].cal.min) >= 0.25f;
    }
    return r;
}
