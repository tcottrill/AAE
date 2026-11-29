// license:BSD-3-Clause
// copyright-holders:Aaron Giles (MAME segaspeech.cpp), Space Fury port
/* segaspeech.cpp - the Sega speech board (segaspeech.h has the model and
 * its sources).  Function names in the comments are MAME segaspeech.cpp's. */
#include "segaspeech.h"
#include "cpu_i8039.h"

#include <algorithm>
#include <cstring>

namespace segaspeech {

Board::Board()
{
    std::memset(m_program, 0, sizeof m_program);
    std::memset(m_data, 0, sizeof m_data);

    // the 8035's I/O map in AAE's MAME-compatible numbering (cpu_i8039.h):
    // MOVX @Rr = ports 00-FF (speech_portmap), P1 = 101h, P2 = 102h,
    // T0 = 110h, T1 = 111h.  P2 and BUS reads are not connected (FFh).
    m_io_read[0] = { 0x000, 0x0ff, &Board::io_read, this };
    m_io_read[1] = { 0x101, 0x101, &Board::io_read, this };
    m_io_read[2] = { 0x110, 0x111, &Board::io_read, this };
    m_io_read[3] = { 0xffff, 0xffff, nullptr, nullptr };
    m_io_write[0] = { 0x000, 0x0ff, &Board::io_write, this };
    m_io_write[1] = { 0x101, 0x102, &Board::io_write, this };
    m_io_write[2] = { 0xffff, 0xffff, nullptr, nullptr };

    m_cpu = new cpu_i8039(m_program, nullptr, nullptr, m_io_read, m_io_write, 0);
    m_cpu->set_mame_compat(true);   // MOVX through the port map, T0/T1 through ports 110h/111h
    m_cpu->set_ram_size(64);        // 8035: 64 bytes of internal RAM

    reset();
}

Board::~Board()
{
    delete m_cpu;
}

void Board::load(const uint8_t *program, size_t program_size, const uint8_t *data, size_t data_size)
{
    std::memset(m_program, 0, sizeof m_program);
    std::memset(m_data, 0, sizeof m_data);
    program_size = std::min(program_size, PROGRAM_SIZE);
    std::memcpy(m_program, program, program_size);
    std::memcpy(m_program + 0x800, program, program_size);     // speech_map: .mirror(0x0800)
    std::memcpy(m_data, data, std::min(data_size, DATA_SIZE));
}

void Board::reset()
{
    m_latch = m_t0 = m_p2 = 0;
    m_speech_on = m_ext_on = true;
    m_sp.power_on();
    m_cpu->reset();
    m_time = 0;
    m_cpu_time = m_hold;                    // the 8035 starts when its reset is released
    m_sp_next = SP0250::CLOCKS_PER_SAMPLE;
    m_dac = 0;
    m_flt.set_step((double)FILTER_CLOCKS / MASTER_HZ);
    m_flt.reset();
    m_flt_time = 0;
    m_acc = m_last = 0.0;
    m_acc_n = 0;
    m_out_peak = 0.0;
    m_out_clipped = 0;
    m_out_count = 0;
    m_out_rate = 0;
    m_instructions = m_sp_writes = m_commands_taken = 0;
    m_cpu->set_int_line(0);
}

uint16_t Board::cpu_pc() const
{
    return m_cpu->reg_PC;
}

/***************************************************************************
    the timeline
***************************************************************************/

void Board::advance_filter(uint64_t clocks)
{
    // the output stage, one 13-clock step at a time, on the DAC level held
    while (m_flt_time + FILTER_CLOCKS <= clocks)
    {
        m_acc += m_filter_on ? m_flt.step((double)m_dac) : (double)m_dac;
        m_acc_n++;
        m_flt_time += FILTER_CLOCKS;
    }
}

void Board::sp_sample()
{
    // the old level holds up to the new sample's time (312 = 24 x 13, so the
    // filter's steps meet the samples exactly)
    advance_filter(m_sp_next);
    m_dac = m_sp.next();
    m_sp_next += SP0250::CLOCKS_PER_SAMPLE;
}

void Board::run_until(uint64_t target)
{
    // the SP0250 runs while the 8035 is still held in reset
    while (m_cpu_time > target && m_sp_next <= target)
        sp_sample();
    while (m_cpu_time < target)
    {
        // one instruction; exec() returns the overshoot (0 or -1)
        int left = m_cpu->exec(1);
        m_cpu_time += (uint64_t)(1 - left) * CLOCKS_PER_MCYCLE;
        m_instructions++;
        // the SP0250 samples that fall within it: T1 (DRQ) as the next
        // instruction reads it
        while (m_sp_next <= m_cpu_time)
            sp_sample();
    }
    if (target > m_time)
        m_time = target;
}

void Board::render_raw(double *out, int n, int rate)
{
    if (rate != m_out_rate)
    {
        // a new rate: continue from the board's present time
        m_out_rate = rate;
        m_out_count = (uint64_t)((double)m_time * (double)rate / MASTER_HZ);
    }
    for (int i = 0; i < n; i++)
    {
        uint64_t t = (uint64_t)((double)(++m_out_count) * MASTER_HZ / (double)rate);
        run_until(t);
        advance_filter(t);
        // the mean of the filter's steps within this host sample (a box
        // filter: the analogue stage has already taken out most of what
        // would alias)
        if (m_acc_n)
        {
            m_last = m_acc / (double)m_acc_n;
            m_acc = 0.0;
            m_acc_n = 0;
        }
        // the CD4053 after the filter: the filter keeps running while off
        out[i] = m_speech_on ? m_last : 0.0;
    }
}

void Board::render(int16_t *out, int n, int rate, double gain)
{
    const double scale = OUTPUT_SCALE * gain;
    double buf[256];
    while (n > 0)
    {
        int k = n < 256 ? n : 256;
        render_raw(buf, k, rate);
        for (int i = 0; i < k; i++)
        {
            double a = buf[i] < 0 ? -buf[i] : buf[i];
            if (a > m_out_peak) m_out_peak = a;
            double s = buf[i] * scale;
            if (s > 32767.0) { s = 32767.0; m_out_clipped++; }
            if (s < -32768.0) { s = -32768.0; m_out_clipped++; }
            out[i] = (int16_t)s;
        }
        out += k;
        n -= k;
    }
}

/***************************************************************************
    the main board's side (delayed_speech_w, control_w)
***************************************************************************/

void Board::data_w(uint8_t data)
{
    uint8_t old = m_latch;

    // all 8 bits are latched
    m_latch = data;

    // the high bit goes directly to the INT line
    m_cpu->set_int_line((data & 0x80) ? 0 : 1);

    // a clock on the high bit clocks a 1 into T0
    if (!(old & 0x80) && (data & 0x80))
        m_t0 = 1;
}

void Board::control_w(uint8_t data)
{
    // bit 3 controls channel #1 of a CD4053 to enable/disable speech output
    m_speech_on = (data & 0x08) != 0;
    // bit 5 controls channel #3, the off-board input (Space Fury: the
    // effects board, MAME segag80v.cpp spacfury(); MiSTer sega_speech.sv)
    m_ext_on = (data & 0x20) != 0;
}

/***************************************************************************
    the 8035's ports (t0_r, t1_r, p1_r, rom_r, p1_w, p2_w, sp0250 write)
***************************************************************************/

UINT16 Board::io_read(UINT16 port, z80PortRead *pr)
{
    Board *b = static_cast<Board *>(pr->pUserArea);
    if (port <= 0xff)
        return b->m_data[(0x100u * (b->m_p2 & 0x3f) + port) & (DATA_SIZE - 1)];
    switch (port)
    {
    case cpu_i8039::MPORT_P1: return (UINT16)(b->m_latch & 0x7f);
    case cpu_i8039::MPORT_T0: return b->m_t0;
    case cpu_i8039::MPORT_T1: return b->m_sp.drq() ? 1 : 0;
    }
    return 0xff;
}

void Board::io_write(UINT16 port, UINT8 data, z80PortWrite *pw)
{
    Board *b = static_cast<Board *>(pw->pUserArea);
    if (port <= 0xff)
    {
        b->m_sp.write(data);
        b->m_sp_writes++;
        if (b->fifo_cb) b->fifo_cb(b->fifo_ctx, b->m_cpu_time, data);
    }
    else if (port == cpu_i8039::MPORT_P1)
    {
        if (!(data & 0x80))
        {
            if (b->m_t0) b->m_commands_taken++;
            b->m_t0 = 0;
        }
    }
    else if (port == cpu_i8039::MPORT_P2)
        b->m_p2 = data;
}

} // namespace segaspeech
