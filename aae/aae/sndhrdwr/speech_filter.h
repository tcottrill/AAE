// license:GPL-3.0-or-later
/* speech_filter.h - the Sega speech board's analogue output stage, between
 * the SP0250's output (pin 2) and the CD4053 that switches it to the
 * board's output.  Self-contained (no other file of this emulator), so it
 * can be dropped into AAE as it is.
 *
 * The network (Sega drawing 800-0294; the component values and the
 * topology as MiSTer's Arcade-SegaG80V core rtl/sound/speech_filter.sv,
 * "drawing 800-0294 rev H sheet 5", and MAME src/mame/sega/nl_segaspeech.cpp):
 *
 *     SP0250 --| |--/\/\/--+--------+------> U8 (TL081) +in
 *               C9   R18   |        |
 *             0.1u   22k  R19      C10       U8 out = +in * (1 + Zf/R20)
 *                        270k    0.047u      Zf = R21 || C50
 *                          |        |        R20 4.7k, R21 10k, C50 0.003u
 *                         GND      GND
 *
 * MiSTer treats the two RC sections as separate one-poles (a 5.45 Hz DC
 * block, a 166.5 Hz low pass, a pass-band gain of 0.9247 x 3.128 = 2.892).
 * They load each other: above about 12 Hz C10 shunts R19, so C9 and C10
 * divide the signal.  Solved together, as here, the response peaks at 2.02
 * (30 Hz), is 3 dB down at 3.7 Hz and 242 Hz, and is 1.80 at 128 Hz, 0.46
 * at 1 kHz, 0.14 at 3 kHz (MiSTer's: 2.29, 0.48, 0.16).  The op amp's gain
 * 1 + R21/R20 = 3.128 falls towards 1 above 5.3 kHz (C50; MiSTer leaves it
 * out, MAME's netlist has it).  R19 is 270K as MiSTer reads the drawing; MAME's
 * netlist has 250K.  R20 is 4.7K: the Astro Blaster / Space Fury schematic
 * shows 470R, and MAME's note says a real board had 4.7K.
 *
 * Not modelled: the SP0250 output is really a PWM open collector with a
 * 10K pull-up (R17); here its average, the 7-bit DAC value held for one
 * sample period, is the input, as in MiSTer.  The TL081 runs from +-5 V and
 * would limit large low-frequency swings; neither MiSTer nor this models it.
 *
 * The model: x' = A x + b u with the states v(C9), v(C10) and the C50 part
 * of the feedback; out = v(C10) + (R21/R20) * w.  It is discretised exactly
 * for an input held over each step (zero-order hold, the matrix exponential
 * of the augmented system), so the 10 kHz staircase is filtered as the
 * network sees it, steps and all.
 *
 * Units: in and out are in DAC steps (the SP0250's -64..63).  MiSTer's
 * scale, which is MAME's for the unfiltered output, is 256 per step
 * (1/128 of full scale): multiply by 256 for 16-bit.
 */
#ifndef SEGASPEECH_SPEECH_FILTER_H
#define SEGASPEECH_SPEECH_FILTER_H

namespace segaspeech {

class SpeechFilter {
public:
    /* component values (ohms, farads) */
    static constexpr double R18 = 22e3, R19 = 270e3, R20 = 4.7e3, R21 = 10e3;
    static constexpr double C9 = 0.1e-6, C10 = 0.047e-6, C50 = 0.003e-6;

    SpeechFilter() { set_step(1.0 / 240000.0); }

    /* the step, in seconds: every step() advances the network by it */
    void set_step(double dt)
    {
        // x' = A x + b u, states: s0 = v(C9), s1 = v(C10) (U8 +in), s2 = w
        //   i   = (u - s0 - s1) / R18
        //   s0' = i / C9
        //   s1' = (i - s1 / R19) / C10
        //   s2' = (s1 - s2) / (R21 C50)
        const double g = 1.0 / R18, t3 = 1.0 / (R21 * C50);
        double M[4][4] = {
            { -g / C9,  -g / C9,                   0.0, g / C9 },
            { -g / C10, -(g + 1.0 / R19) / C10,    0.0, g / C10 },
            { 0.0,      t3,                        -t3, 0.0 },
            { 0.0,      0.0,                       0.0, 0.0 },
        };
        // exp(M dt) by scaling and squaring of a Taylor series; its top-left
        // 3x3 is Ad, its last column bd (input held over the step)
        int sq = 0;
        double norm = 0.0;
        for (auto &r : M) for (double v : r) { double a = v < 0 ? -v : v; if (a * dt > norm) norm = a * dt; }
        double h = dt;
        while (norm > 0.05) { norm *= 0.5; h *= 0.5; sq++; }
        double E[4][4] = {}, T[4][4] = {};
        for (int i = 0; i < 4; i++) E[i][i] = T[i][i] = 1.0;
        for (int k = 1; k <= 12; k++) {
            double N[4][4] = {};
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < 4; j++)
                    for (int m = 0; m < 4; m++) N[i][j] += T[i][m] * M[m][j] * h / k;
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < 4; j++) { T[i][j] = N[i][j]; E[i][j] += N[i][j]; }
        }
        for (int s = 0; s < sq; s++) {
            double N[4][4] = {};
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < 4; j++)
                    for (int m = 0; m < 4; m++) N[i][j] += E[i][m] * E[m][j];
            for (int i = 0; i < 4; i++)
                for (int j = 0; j < 4; j++) E[i][j] = N[i][j];
        }
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) m_a[i][j] = E[i][j];
            m_b[i] = E[i][3];
        }
    }

    void reset() { m_x[0] = m_x[1] = m_x[2] = 0.0; }

    /* one step with the input u held over it; returns U8's output */
    double step(double u)
    {
        double x0 = m_a[0][0] * m_x[0] + m_a[0][1] * m_x[1] + m_a[0][2] * m_x[2] + m_b[0] * u;
        double x1 = m_a[1][0] * m_x[0] + m_a[1][1] * m_x[1] + m_a[1][2] * m_x[2] + m_b[1] * u;
        double x2 = m_a[2][0] * m_x[0] + m_a[2][1] * m_x[1] + m_a[2][2] * m_x[2] + m_b[2] * u;
        m_x[0] = x0; m_x[1] = x1; m_x[2] = x2;
        return output();
    }

    double output() const { return m_x[1] + (R21 / R20) * m_x[2]; }

private:
    double m_a[3][3] = {}, m_b[3] = {};
    double m_x[3] = {};
};

} // namespace segaspeech

#endif
