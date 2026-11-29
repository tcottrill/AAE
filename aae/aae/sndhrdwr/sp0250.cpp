// license:BSD-3-Clause
// copyright-holders:Olivier Galibert (MAME sp0250.cpp), Space Fury port
/*
   GI SP0250 digital LPC sound synthesizer

   By O. Galibert.

   Unimplemented:
   - Direct Data test mode (pin 7)

   Ported from MAME src/devices/sound/sp0250.cpp (sp0250.h has what was kept
   and what was left out).  The comments inside the functions are MAME's.
*/
#include "sp0250.h"

namespace segaspeech {

static uint16_t sp0250_ga(uint8_t v)
{
    return (uint16_t)((v & 0x1f) << (v >> 5));
}

static int16_t sp0250_gc(uint8_t v)
{
    // Internal ROM to the chip, cf. manual
    static const uint16_t coefs[128] =
    {
          0,   9,  17,  25,  33,  41,  49,  57,  65,  73,  81,  89,  97, 105, 113, 121,
        129, 137, 145, 153, 161, 169, 177, 185, 193, 201, 209, 217, 225, 233, 241, 249,
        257, 265, 273, 281, 289, 297, 301, 305, 309, 313, 317, 321, 325, 329, 333, 337,
        341, 345, 349, 353, 357, 361, 365, 369, 373, 377, 381, 385, 389, 393, 397, 401,
        405, 409, 413, 417, 421, 425, 427, 429, 431, 433, 435, 437, 439, 441, 443, 445,
        447, 449, 451, 453, 455, 457, 459, 461, 463, 465, 467, 469, 471, 473, 475, 477,
        479, 481, 482, 483, 484, 485, 486, 487, 488, 489, 490, 491, 492, 493, 494, 495,
        496, 497, 498, 499, 500, 501, 502, 503, 504, 505, 506, 507, 508, 509, 510, 511
    };
    int16_t res = (int16_t)coefs[v & 0x7f];

    if (!(v & 0x80))
        res = (int16_t)-res;
    return res;
}

void SP0250::power_on()
{
    // constructor defaults
    m_voiced = false;
    m_amp = 0;
    m_lfsr = 0x7fff;
    m_pitch = m_pcount = m_repeat = m_rcount = 0;
    for (auto &f : m_filter) f = Filter();
    for (auto &b : m_fifo) b = 0;
    m_fifo_pos = 0;
    m_overflows = m_frames = 0;
    m_nop = false;
    m_idle = m_waits = 0;
    // device_reset
    load_values();
}

void SP0250::load_values()
{
    m_filter[0].B = sp0250_gc(m_fifo[ 0]);
    m_filter[0].F = sp0250_gc(m_fifo[ 1]);
    m_amp         = (int16_t)sp0250_ga(m_fifo[ 2]);
    m_filter[1].B = sp0250_gc(m_fifo[ 3]);
    m_filter[1].F = sp0250_gc(m_fifo[ 4]);
    m_pitch       =           m_fifo[ 5];
    m_filter[2].B = sp0250_gc(m_fifo[ 6]);
    m_filter[2].F = sp0250_gc(m_fifo[ 7]);
    m_repeat      =           m_fifo[ 8] & 0x3f;
    m_voiced      =          (m_fifo[ 8] & 0x40) != 0;
    m_filter[3].B = sp0250_gc(m_fifo[ 9]);
    m_filter[3].F = sp0250_gc(m_fifo[10]);
    m_filter[4].B = sp0250_gc(m_fifo[11]);
    m_filter[4].F = sp0250_gc(m_fifo[12]);
    m_filter[5].B = sp0250_gc(m_fifo[13]);
    m_filter[5].F = sp0250_gc(m_fifo[14]);
    m_fifo_pos = 0;
    // (MAME: m_drq(ASSERT_LINE) - drq() reads the FIFO position)
    m_pcount = 0;
    m_rcount = 0;

    for (int f = 0; f < 6; f++)
        m_filter[f].reset();
}

void SP0250::write(uint8_t data)
{
    if (m_fifo_pos != 15)
        m_fifo[m_fifo_pos++] = data;
    else
        m_overflows++;           // MAME: logerror("overflow SP0250 FIFO")
}

int SP0250::next()
{
    if (m_rcount >= m_repeat)
    {
        if (m_fifo_pos == 15)
        {
            m_frames++;
            m_nop = false;
            load_values();
        }
        else
        {
            m_nop = true;        // (ours: an observer only, idle_samples())
            m_waits++;
            // According to http://www.cpcwiki.eu/index.php/SP0256_Measured_Timings
            // the SP0250 executes "NOPs" with a repeat count of 1 and unchanged
            // pitch while waiting for input
            m_repeat = 1;
            m_pcount = 0;
            m_rcount = 0;
        }
    }

    if (m_nop) m_idle++;

    // 15-bit LFSR algorithm verified by dump from actual hardware
    // clocks every cycle regardless of voiced/unvoiced setting
    m_lfsr = (uint16_t)(m_lfsr ^ ((m_lfsr ^ (m_lfsr >> 1)) << 15));
    m_lfsr >>= 1;

    int16_t z0;
    if (m_voiced)
        z0 = (m_pcount == 0) ? m_amp : 0;
    else
        z0 = (m_lfsr & 1) ? m_amp : (int16_t)-m_amp;

    for (int f = 0; f < 6; f++)
        z0 = m_filter[f].apply(z0);

    // maximum amp value is effectively 13 bits
    // reduce to 7 bits; due to filter effects it
    // may occasionally clip
    int dac = z0 >> 6;
    if (dac < -64)
        dac = -64;
    if (dac > 63)
        dac = 63;

    // (MAME computes the PWM pulse widths here; the PWM output is not ported)

    if (m_pcount++ == m_pitch)
    {
        m_pcount = 0;
        m_rcount++;
    }
    return dac;
}

} // namespace segaspeech
