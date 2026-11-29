// license:BSD-3-Clause
// copyright-holders:Olivier Galibert (MAME sp0250.cpp), Space Fury port
/* sp0250.h - the General Instrument SP0250 LPC speech synthesizer.
 *
 * MAME's src/devices/sound/sp0250.cpp (Olivier Galibert, BSD-3-Clause),
 * fetched from mamedev/mame master on 2026-11-27, ported to a plain class:
 * the 15-byte FIFO, the coefficient ROM, the six two-pole filters, the
 * 15-bit noise LFSR, the voiced/unvoiced excitation and the repeat/pitch
 * counters are MAME's, line for line.  MAME's non-PWM output is kept: one
 * 7-bit sample (-64..63) per LPC sample period.  The PWM output and MAME's
 * device/stream plumbing are not ported; the caller clocks the chip.
 *
 * Timing (MAME device_start): the input clock is divided by 2 (ROMCLOCK);
 * one sample takes 4 PWM periods of 39 ROMCLOCKs, i.e. 312 input clocks.
 * On the Sega speech board the input clock is 3.12 MHz (MAME segaspeech.cpp
 * SPEECH_MASTER_CLOCK), so 10 000 samples per second.
 */
#ifndef SEGASPEECH_SP0250_H
#define SEGASPEECH_SP0250_H

#include <cstdint>

namespace segaspeech {

class SP0250 {
public:
    static constexpr int CLOCKS_PER_SAMPLE = 2 * 4 * 39;   // 312 input clocks

    SP0250() { power_on(); }

    void power_on();             // constructor state, then device_reset
    void write(uint8_t data);    // the data bus: one FIFO byte
    bool drq() const { return m_fifo_pos != 15; }   // ASSERT while the FIFO is not full
    int  next();                 // one sample, -64..63
    uint32_t overflows() const { return m_overflows; }
    uint32_t frames() const { return m_frames; }    // FIFO frames loaded into the filters
    uint32_t idle_samples() const { return m_idle; } // samples spent in "NOP" frames, waiting for the FIFO
    uint32_t idle_waits() const { return m_waits; }  // "NOP" frames started

private:
    void load_values();

    struct Filter {
        int16_t F = 0, B = 0, z1 = 0, z2 = 0;
        void reset() { z1 = z2 = 0; }
        int16_t apply(int16_t in)
        {
            int16_t z0 = (int16_t)(in + ((z1 * F) >> 8) + ((z2 * B) >> 9));
            z2 = z1;
            z1 = z0;
            return z0;
        }
    };

    bool     m_voiced = false;
    int16_t  m_amp = 0;
    uint16_t m_lfsr = 0x7fff;
    uint8_t  m_pitch = 0, m_pcount = 0, m_repeat = 0, m_rcount = 0;
    Filter   m_filter[6];
    uint8_t  m_fifo[15] = {};
    uint8_t  m_fifo_pos = 0;
    uint32_t m_overflows = 0, m_frames = 0;
    bool     m_nop = false;
    uint32_t m_idle = 0, m_waits = 0;
};

} // namespace segaspeech

#endif
