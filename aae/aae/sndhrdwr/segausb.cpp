// license:BSD-3-Clause
// copyright-holders:Aaron Giles (MAME segausb.cpp), Tac/Scan port
/* segausb.cpp - the Sega Universal Sound Board (segausb.h).
 *
 * Everything below the "8035 side" and "sound" banners is MAME's
 * src/mame/sega/segausb.cpp (Aaron Giles, BSD-3-Clause), non-netlist build,
 * ported line for line: the latch/handshake logic, the T1 clock, the 8253
 * subset (modes 1 and 3), the envelope DACs, the MM5837 noise LFSR and its
 * pink-noise filter approximation, the switched RC gate filters and the final
 * CR filter.  Line numbers in the comments refer to segausb.cpp as fetched
 * from mamedev/mame master on 2026-11-27 (see README.md).
 *
 * Not MAME's: the default noise filter is the five-pole network of drawing
 * 800-0377 sheet 6, with the poles and weights of the MiSTer SegaG80V core
 * (rtl/sound/usb_filter.sv, GPL-3.0); set_mame_noise(true) restores MAME's.
 *
 * What is ours: the scheduler (MAME's device scheduler replaced by one 2 MHz
 * timeline that the 8035 and the sound generator both run on), the wiring of
 * AAE's cpu_i8039 core, and the resampler in render().
 */
#include "segausb.h"
#include "cpu_i8039.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace segausb {

/***************************************************************************
    construction / reset
***************************************************************************/

Board::Board()
{
    std::memset(m_program_ram, 0, sizeof m_program_ram);
    std::memset(m_work_ram, 0, sizeof m_work_ram);

    // the 8035's I/O map in AAE's MAME-compatible numbering (cpu_i8039.h):
    // MOVX @Rr = ports 00-FF (MAME usb_portmap, line 725), P1 = 101h,
    // P2 = 102h, T0 = 110h, T1 = 111h.  Unlisted reads return FFh, which is
    // MAME's default for an unconnected P2/BUS (mcs48.cpp lines 221/223).
    m_io_read[0] = { 0x000, 0x0ff, &Board::io_read, this };
    m_io_read[1] = { 0x101, 0x101, &Board::io_read, this };
    m_io_read[2] = { 0x110, 0x111, &Board::io_read, this };
    m_io_read[3] = { 0xffff, 0xffff, nullptr, nullptr };
    m_io_read[4] = { 0xffff, 0xffff, nullptr, nullptr };
    m_io_write[0] = { 0x000, 0x0ff, &Board::io_write, this };
    m_io_write[1] = { 0x101, 0x102, &Board::io_write, this };
    m_io_write[2] = { 0xffff, 0xffff, nullptr, nullptr };
    m_io_write[3] = { 0xffff, 0xffff, nullptr, nullptr };

    m_cpu = new cpu_i8039(m_program_ram, nullptr, nullptr, m_io_read, m_io_write, 0);
    m_cpu->set_mame_compat(true);   // MOVX through the port map, as MAME
    m_cpu->set_ram_size(64);        // 8035: 64 bytes internal RAM

    reset();
}

Board::~Board()
{
    delete m_cpu;
}

void Board::reset()
{
    // constructor defaults (lines 42-49) and device_reset (lines 173-180)
    m_in_latch = 0;
    m_out_latch = 0;
    m_last_p2_value = 0;
    m_work_ram_bank = 0;
    m_t1_clock = 0;
    m_t1_clock_mask = 0x10;
    std::memset(m_work_ram, 0, sizeof m_work_ram);

    m_time = m_cpu_time = m_snd_time = 0;
    m_t1_next = T1_PERIOD_TICKS;
    m_instructions = 0;
    m_acc_sum = 0.0;
    m_acc_n = 0;
    m_out_rate = 0;

    sound_reset();

    // "halt the USB CPU at reset time" (line 176): asserting RESET resets
    // the 8035, whose own reset drives P1 = P2 = FFh (mcs48.cpp 1279-1282)
    m_cpu->reset();
    m_cpu_reset = true;
    cpu_reset_ports();
}

void Board::cpu_reset_ports()
{
    p1_w(0xff);
    p2_w(0xff);
}

uint16_t Board::cpu_pc() const
{
    return m_cpu->reg_PC;
}

void Board::load_program(const uint8_t* image, size_t size)
{
    size = std::min(size, (size_t)PROGRAM_SIZE);
    std::memcpy(m_program_ram, image, size);
}

/***************************************************************************
    timeline
***************************************************************************/

void Board::run_until(uint64_t target)
{
    while (m_cpu_time < target)
    {
        if (m_cpu_reset)
        {
            m_cpu_time = target;
            break;
        }
        // one instruction; exec() returns the overshoot (0 or -1)
        int left = m_cpu->exec(1);
        m_cpu_time += (uint64_t)(1 - left) * TICKS_PER_MCYCLE;
        m_instructions++;
    }
    stream_update(target);
    if (target > m_time)
        m_time = target;
}

/***************************************************************************
    the T1 clock (lines 189-194, 302-307, 765-767)
***************************************************************************/

void Board::update_t1_clock(uint64_t t)
{
    // periodic timer at 2 MHz / 256; "only increment if it is not being
    // forced clear" by P2 bit 7
    while (m_t1_next <= t)
    {
        if (!(m_last_p2_value & 0x80))
            m_t1_clock++;
        m_t1_next += T1_PERIOD_TICKS;
    }
}

int Board::t1_r()
{
    // "the exact pattern is determined by one or more jumpers on the board"
    update_t1_clock(m_cpu_time);
    return (m_t1_clock & m_t1_clock_mask) != 0;
}

/***************************************************************************
    external access (lines 203-253)
***************************************************************************/

uint8_t Board::status_r()
{
    // only bits 0 and 7 are controlled by the I8035; the remaining bits 1-6
    // reflect the current input latch values
    return (m_out_latch & 0x81) | (m_in_latch & 0x7e);
}

void Board::data_w(uint8_t data)
{
    // delayed_usb_data_w (lines 216-228): bit 7 drives the 8035 RESET line
    if (data & 0x80)
    {
        m_cpu->reset();
        m_cpu_reset = true;
        m_cpu_time = std::max(m_cpu_time, m_time);
        cpu_reset_ports();
    }
    else if (m_cpu_reset)
    {
        m_cpu_reset = false;
        m_cpu_time = std::max(m_cpu_time, m_time);
    }

    // if the CLEAR line is set, the low 7 bits of the input are ignored
    if ((m_last_p2_value & 0x40) == 0)
        data &= ~0x7f;

    m_in_latch = data;
}

uint8_t Board::ram_r(uint16_t offset) const
{
    return m_program_ram[offset & (PROGRAM_SIZE - 1)];
}

void Board::ram_w(uint16_t offset, uint8_t data)
{
    // writes reach program RAM only while /LOAD (latch bit 7) is active
    if (m_in_latch & 0x80)
        m_program_ram[offset & (PROGRAM_SIZE - 1)] = data;
}

/***************************************************************************
    8035 ports (lines 263-299)
***************************************************************************/

uint8_t Board::p1_r()
{
    // bits 0-6 are inputs and map to bits 0-6 of the input latch
    return m_in_latch & 0x7f;
}

void Board::p1_w(uint8_t data)
{
    // bit 7 maps to bit 0 on the output latch
    m_out_latch = (m_out_latch & 0xfe) | (data >> 7);
}

void Board::p2_w(uint8_t data)
{
    update_t1_clock(m_cpu_time);

    uint8_t old = m_last_p2_value;
    m_last_p2_value = data;

    // low 2 bits control the bank of work RAM we are addressing
    m_work_ram_bank = data & 3;

    // bit 6 controls the "ready" bit output to the host; it also clears the
    // input latch from the host (active low)
    m_out_latch = ((data & 0x40) << 1) | (m_out_latch & 0x7f);
    if ((data & 0x40) == 0)
        m_in_latch = 0;

    // bit 7 controls the reset on the upper counter at U33
    if ((old & 0x80) && !(data & 0x80))
        m_t1_clock = 0;
}

UINT16 Board::io_read(UINT16 port, z80PortRead* pr)
{
    Board* b = static_cast<Board*>(pr->pUserArea);
    if (port <= 0xff)
        return b->workram_r((uint8_t)port);
    switch (port)
    {
    case cpu_i8039::MPORT_P1: return b->p1_r();
    case cpu_i8039::MPORT_T0: return 0;          // not connected (mcs48.cpp 225)
    case cpu_i8039::MPORT_T1: return (UINT16)b->t1_r();
    }
    return 0xff;
}

void Board::io_write(UINT16 port, UINT8 data, z80PortWrite* pw)
{
    Board* b = static_cast<Board*>(pw->pUserArea);
    if (port <= 0xff)
        b->workram_w((uint8_t)port, data);
    else if (port == cpu_i8039::MPORT_P1)
        b->p1_w(data);
    else if (port == cpu_i8039::MPORT_P2)
        b->p2_w(data);
}

/***************************************************************************
    work RAM (lines 605-710)
***************************************************************************/

uint8_t Board::workram_r(uint8_t offset)
{
    return m_work_ram[offset + 256 * m_work_ram_bank];
}

void Board::workram_w(uint8_t offset8, uint8_t data)
{
    unsigned offset = offset8 + 256u * m_work_ram_bank;
    m_work_ram[offset] = data;

    // writes to the low 32 bytes (of bank 0) go to various controls
    if (offset < 0x18 && trace_cb)
        trace_cb(trace_ctx, m_cpu_time, (uint8_t)offset, data);

    switch (offset & ~3u)
    {
    case 0x00: timer_w(0, offset & 3, data); break;  // CTC0 (8253 U41)
    case 0x04: env_w(0, offset & 3, data);   break;  // ENV0
    case 0x08: timer_w(1, offset & 3, data); break;  // CTC1 (8253 U42)
    case 0x0c: env_w(1, offset & 3, data);   break;  // ENV1
    case 0x10: timer_w(2, offset & 3, data); break;  // CTC2 (8253 U43)
    case 0x14: env_w(2, offset & 3, data);   break;  // ENV2
    }
}

/***************************************************************************
    sound generation (lines 105-131, 317-593)
***************************************************************************/

void Board::Filter::configure(double r, double c)
{
    capval = 0.0;
    exponent = 1.0 - std::exp(-1.0 / (r * c * CLOCK_2MHZ));
}

void Board::sound_reset()
{
    m_noise_shift = 0x15555;
    m_noise_state = 0;
    m_noise_subcount = 0;

    for (Timer8253& group : m_timer_group)
    {
        group = Timer8253();
        group.chan_filter[0].configure(10e3, 1e-6);
        group.chan_filter[1].configure(10e3, 1e-6);
        group.gate1.configure(100e3, 0.01e-6);
        group.gate2.configure(2 * 100e3, 0.01e-6);
    }

    Filter temp;
    temp.configure(100e3, 0.01e-6);
    m_gate_rc1_exp[0] = temp.exponent;
    temp.configure(1e3, 0.01e-6);
    m_gate_rc1_exp[1] = temp.exponent;
    temp.configure(2 * 100e3, 0.01e-6);
    m_gate_rc2_exp[0] = temp.exponent;
    temp.configure(2 * 1e3, 0.01e-6);
    m_gate_rc2_exp[1] = temp.exponent;

    m_noise_filters[0].configure(2.7e3 + 2.7e3, 1.0e-6);
    m_noise_filters[1].configure(2.7e3 + 1e3, 0.30e-6);
    m_noise_filters[2].configure(2.7e3 + 270, 0.15e-6);
    m_noise_filters[3].configure(2.7e3 + 0, 0.082e-6);
    m_noise_filters[4].configure(33e3, 0.1e-6);

    // The noise network of drawing 800-0377 sheet 6 as five parallel poles
    // (MiSTer Arcade-SegaG80V rtl/sound/usb_filter.sv, header lines 25-27:
    // "24.15, 49.13, 203.77, 1293.93, and 13622.48 Hz").  The exponent of a
    // one-pole step at the 2 MHz tick is 1 - exp(-2 pi f / 2 MHz); MiSTer's
    // shift-add coefficients approximate the same values.
    static const double pole_hz[5] = { 24.15, 49.13, 203.77, 1293.93, 13622.48 };
    for (int i = 0; i < 5; i++)
    {
        m_noise_poles[i].capval = 0.0;
        m_noise_poles[i].exponent = 1.0 - std::exp(-2.0 * 3.14159265358979323846 * pole_hz[i] / CLOCK_2MHZ);
    }

    m_final_filter.configure(100e3, 4.7e-6);
}

void Board::Timer8253::Channel::clock()
{
    uint8_t const old_lastgate = lastgate;

    // update the gate
    lastgate = gate;

    // if we're holding, skip
    if (holding)
        return;

    switch (clockmode)
    {
    // oneshot; waits for trigger to restart
    case 1:
        if (!old_lastgate && gate)
        {
            output = 0;
            remain = count;
        }
        else
        {
            if (--remain == 0)
                output = 1;
        }
        break;

    // square wave: counts down by 2 and toggles output
    case 3:
        remain = (remain - 1) & ~1;
        if (remain == 0)
        {
            output ^= 1;
            remain = count;
        }
        break;
    }
}

void Board::timer_w(int which, uint8_t offset, uint8_t data)
{
    Timer8253& group = m_timer_group[which];

    stream_update(m_cpu_time);

    switch (offset)
    {
    case 0:
    case 1:
    case 2:
    {
        Timer8253::Channel& ch = group.chan[offset];
        bool was_holding = ch.holding != 0;

        switch (ch.latchmode)
        {
        case 1: // low word only
            ch.count = data;
            ch.holding = false;
            break;

        case 2: // high word only
            ch.count = (uint16_t)(data << 8);
            ch.holding = false;
            break;

        case 3: // low word followed by high word
            if (ch.latchtoggle == 0)
            {
                ch.count = (ch.count & 0xff00) | (data & 0x00ff);
                ch.latchtoggle = 1;
            }
            else
            {
                ch.count = (uint16_t)((ch.count & 0x00ff) | (data << 8));
                ch.holding = false;
                ch.latchtoggle = 0;
            }
            break;
        }

        // if we're not holding, load the initial count for some modes
        if (was_holding && !ch.holding)
            ch.remain = 1;
        break;
    }

    case 3:
        if (((data & 0xc0) >> 6) < 3)
        {
            Timer8253::Channel& ch = group.chan[(data & 0xc0) >> 6];
            ch.holding = true;
            ch.latchmode = (data >> 4) & 3;
            ch.clockmode = (data >> 1) & 7;
            ch.bcdmode = (data >> 0) & 1;
            ch.latchtoggle = 0;
            ch.output = (ch.clockmode == 1);
        }
        break;
    }
}

void Board::env_w(int which, uint8_t offset, uint8_t data)
{
    Timer8253& group = m_timer_group[which];

    stream_update(m_cpu_time);

    if (offset < 3)
        group.env[offset] = double(data);
    else
        group.config = data & 1;
}

void Board::stream_update(uint64_t t)
{
    while (m_snd_time < t)
    {
        m_acc_sum += sound_sample();
        m_acc_n++;
        m_snd_time++;
    }
}

double Board::sound_sample()
{
    /*----------------
        Noise Source
      ----------------
                     RC
       MM5837 ---> FILTER ---> CR FILTER ---> 3.2x AMP ---> NOISE
                   LADDER
    */
    if (m_noise_subcount-- == 0)
    {
        m_noise_shift = (m_noise_shift << 1) | (((m_noise_shift >> 13) ^ (m_noise_shift >> 16)) & 1);
        m_noise_state = (m_noise_shift >> 16) & 1;
        m_noise_subcount += CLOCK_2MHZ / MM5837_CLOCK;
    }

    double noiseval;
    if (m_mame_noise)
    {
        // "just an approximation to the pink noise filter being applied on the
        // PCB, but it sounds pretty close" (lines 479-484)
        m_noise_filters[0].capval = 0.99765 * m_noise_filters[0].capval + m_noise_state * 0.0990460;
        m_noise_filters[1].capval = 0.96300 * m_noise_filters[1].capval + m_noise_state * 0.2965164;
        m_noise_filters[2].capval = 0.57000 * m_noise_filters[2].capval + m_noise_state * 1.0526913;
        noiseval = m_noise_filters[0].capval + m_noise_filters[1].capval + m_noise_filters[2].capval + m_noise_state * 0.1848;

        // final output goes through a CR filter; the scaling factor is arbitrary
        noiseval = m_noise_filters[4].step_cr(noiseval);
        noiseval *= 0.075;
    }
    else
    {
        // The sheet 6 network: five low-pass poles fed the 0/1 noise state,
        // summed with their partial-fraction weights.  MiSTer's Q10 weights
        // (usb_filter.sv header lines 26-27, mix_np0..4) include the level
        // match to MAME's chain at 1 kHz, and sum to zero, so the network
        // passes no DC (it replaces MAME's 33k/0.1u CR and x0.075).
        static const double weight[5] = { -11217 / 1024.0, 3549 / 1024.0, 5479 / 1024.0, 1477 / 1024.0, 712 / 1024.0 };
        double const in = m_noise_state ? 1.0 : 0.0;
        noiseval = 0.0;
        for (int i = 0; i < 5; i++)
            noiseval += weight[i] * m_noise_poles[i].step_rc(in);
    }

    // there are 3 identical groups of circuits, each with its own 8253
    double sample = 0;
    for (int groupnum = 0; groupnum < 3; groupnum++)
    {
        Timer8253& group = m_timer_group[groupnum];

        // channel 0: OUT0 -> CR filter -> buffer -> AD7524 VRef -> 100k -> mix
        if (group.chan[0].subcount-- == 0)
        {
            group.chan[0].subcount += CLOCK_2MHZ / PCS_CLOCK;
            group.chan[0].gate = 1;
            group.chan[0].clock();
        }
        double chan0 = group.chan_filter[0].step_cr(group.chan[0].output) * group.env[0] * (1.0 / 100.0);

        // channel 1: same circuit
        if (group.chan[1].subcount-- == 0)
        {
            group.chan[1].subcount += CLOCK_2MHZ / PCS_CLOCK;
            group.chan[1].gate = 1;
            group.chan[1].clock();
        }
        double chan1 = group.chan_filter[1].step_cr(group.chan[1].output) * group.env[1] * (1.0 / 100.0);

        // channel 2 clocks with the 2MHZ clock and triggers with the GOS clock
        if (group.chan[2].subcount-- == 0)
        {
            group.chan[2].subcount += CLOCK_2MHZ / GOS_CLOCK / 2;
            group.chan[2].gate = !group.chan[2].gate;
        }
        group.chan[2].clock();

        // the exponents for the gate filters are determined by channel 2's output
        group.gate1.exponent = m_gate_rc1_exp[group.chan[2].output];
        group.gate2.exponent = m_gate_rc2_exp[group.chan[2].output];

        double chan2, mix;
        if (group.config == 0)
        {
            // NOISE -> switched RC filters -> 1.56x amp -> inverter -> VRef -> 33k -> mix
            chan2 = group.gate2.step_rc(group.gate1.step_rc(noiseval)) * -1.56 * group.env[2] * (1.0 / 33.0);
            mix = chan0 + chan1 + chan2;
        }
        else
        {
            // NOISE -> inverter -> VRef -> 33k -> mix -> inverter -> switched RC -> 1.56x
            chan2 = -noiseval * group.env[2] * (1.0 / 33.0);
            mix = chan0 + chan1 + chan2;
            mix = group.gate2.step_rc(group.gate1.step_rc(-mix)) * 1.56;
        }

        sample += mix * m_group_gain[groupnum];   // 1.0 = MAME's equal mix
    }

    // final mix: equal weight -> 1.2x inverter -> CR filter -> out
    return 0.1 * m_final_filter.step_cr(sample);
}

/***************************************************************************
    output resampling (ours)
***************************************************************************/

void Board::render(float* out, int samples, int rate)
{
    if (rate != m_out_rate || m_out_base + ((m_out_pos * (uint64_t)CLOCK_2MHZ) / (uint64_t)rate) != m_time)
    {
        // (re)start the output clock at the current board time
        m_out_rate = rate;
        m_out_base = m_time;
        m_out_pos = 0;
        m_acc_sum = 0.0;
        m_acc_n = 0;
    }
    for (int i = 0; i < samples; i++)
    {
        uint64_t end = m_out_base + ((m_out_pos + 1) * (uint64_t)CLOCK_2MHZ) / (uint64_t)rate;
        run_until(end);
        out[i] = m_acc_n ? (float)(m_acc_sum / m_acc_n) : 0.0f;
        m_acc_sum = 0.0;
        m_acc_n = 0;
        m_out_pos++;
    }
}

void Board::render(int16_t* out, int samples, int rate, double gain)
{
    const int CHUNK = 1024;
    float buf[CHUNK];
    while (samples > 0)
    {
        int n = std::min(samples, CHUNK);
        render(buf, n, rate);
        for (int i = 0; i < n; i++)
        {
            double v = buf[i] * gain * 32767.0;
            v = std::max(-32768.0, std::min(32767.0, v));
            out[i] = (int16_t)std::lround(v);
        }
        out += n;
        samples -= n;
    }
}

} // namespace segausb
