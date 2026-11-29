/* g80_level.h - the output stage every Sega G80 game shares: the limiter
 * after the sound board.  Self-contained (no other file of this emulator),
 * for every G80 twin and AAE.
 *
 * The rule (the user's decision, 2026-11-28; docs/SOUND_LEVELS.md):
 *
 *   1. Each game's sound boards render at MAME's level for that game (MAME's
 *      own stream scale and routes; for the speech board, 1/128 of full
 *      scale per SP0250 DAC step), checked against a MAME capture.
 *   2. Times [sound] loudness_db (sound.h set_loudness; default 0 dB).
 *   3. Through G80Limiter, which only rounds off what MAME would clip.
 *
 * Effects played as samples (no MAME level of their own) are set against the
 * game's board by ear: Space Fury's are at 17%, about 8 dB under MAME's
 * netlist, the user's choice.
 */
#ifndef G80_LEVEL_H
#define G80_LEVEL_H

#include <cmath>
#include <cstdint>

/* The output limiter, the same for every G80 game: the Tac/Scan twin's
 * (emu_src/sound_usb.cpp limit() and knee(), 2026-11-28), algorithm and
 * constants unchanged, as a class.  A look-ahead peak limiter: the output is
 * the input delayed by LOOKAHEAD, times a gain that starts falling LOOKAHEAD
 * before a peak arrives (smoothed, so there is no click) to hold it under
 * CEILING, and recovers over RELEASE.  Loud sounds are turned down for as
 * long as they are loud; quiet ones keep the full gain.  A tanh knee above
 * 0.92 catches anything the smoothing lets through; the output never reaches
 * full scale.  Full scale = 1.0 in, 16-bit out.  Goes with [sound]
 * loudness_db (sound.h set_loudness), the gain in front of it. */
class G80Limiter {
public:
    static constexpr double CEILING   = 0.89;      /* -1 dBFS */
    static constexpr double LOOKAHEAD = 0.0015;    /* s */
    static constexpr double RELEASE   = 0.150;     /* s */
    static constexpr double KNEE      = 0.92;

    explicit G80Limiter(int rate = 44100) { set_rate(rate); }

    void set_rate(int rate)
    {
        m_len = (int)(rate * LOOKAHEAD + 0.5);
        if (m_len < 1) m_len = 1;
        if (m_len > MAX) m_len = MAX;
        m_att = 1.0 - std::exp(-4.0 / (double)m_len);      /* ~98% within the lookahead */
        m_rel = 1.0 - std::exp(-1.0 / (RELEASE * rate));
        reset();
    }
    void reset()
    {
        for (int i = 0; i < MAX; i++) m_delay[i] = 0.0;
        m_n = 0;
        m_gain = 1.0;
    }

    static int16_t knee(double v)
    {
        const double ROOM = 1.0 - KNEE;
        double a = std::fabs(v);
        if (a > KNEE) a = KNEE + ROOM * std::tanh((a - KNEE) / ROOM);
        return (int16_t)std::lround((v < 0 ? -a : a) * 32767.0);
    }

    int16_t process(double x)
    {
        /* the maximum of |x| over the last m_len + 1 inputs: the m_len in
           the delay line and this one */
        double peak = std::fabs(x);
        for (int i = 0; i < m_len; i++) {
            double a = std::fabs(m_delay[i]);
            if (a > peak) peak = a;
        }
        double target = peak > CEILING ? CEILING / peak : 1.0;
        m_gain += (target - m_gain) * (target < m_gain ? m_att : m_rel);
        if (m_gain < m_min_gain) m_min_gain = m_gain;
        if (m_gain < 0.999) m_reducing++;
        /* the sample leaving the delay line is the oldest one in the window */
        int slot = (int)(m_n % (uint64_t)m_len);
        double out = m_delay[slot];
        m_delay[slot] = x;
        m_n++;
        double y = out * m_gain;
        if (std::fabs(y) > KNEE) m_kneed++;
        return knee(y);
    }

    /* observers */
    double   min_gain() const { return m_min_gain; }      /* the deepest gain reduction */
    uint64_t reducing() const { return m_reducing; }      /* samples with any reduction */
    uint64_t kneed() const { return m_kneed; }            /* samples the tanh knee rounded */
    uint64_t count() const { return m_n; }

private:
    static constexpr int MAX = 512;
    double   m_delay[MAX];
    int      m_len = 1;
    uint64_t m_n = 0;
    double   m_gain = 1.0, m_att = 1.0, m_rel = 0.0;
    double   m_min_gain = 1.0;
    uint64_t m_reducing = 0, m_kneed = 0;
};

#endif
