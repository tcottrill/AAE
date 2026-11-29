// license:BSD-3-Clause
// copyright-holders:Aaron Giles (MAME segausb.cpp / segausb.h), Tac/Scan port
/* segausb.h - the Sega Universal Sound Board (USB) as fitted to Tac/Scan.
 *
 * A port of MAME's src/mame/sega/segausb.cpp (the non-netlist model,
 * ENABLE_SEGAUSB_NETLIST == 0) to a plain C++ class: the 8035 (AAE's
 * clean-room MCS-48 core), 4K program RAM, 4 x 256 bytes work RAM, the
 * input/output latches to the main Z80, the T1 clock counter, the three
 * 8253 + envelope groups, the MM5837 noise source, the filters and the mix.
 * See README.md for every fact and where it comes from.
 *
 * Time is counted in ticks of the board's 2 MHz clock (6 MHz / 3).  The
 * 8035 runs 6 MHz / 15 = 400 000 machine cycles a second, 5 ticks each, and
 * the sound model produces one sample per tick, as MAME's stream does.
 *
 * Z80 side, as Tac/Scan maps it (MAME segag80v.cpp, init_tacscan):
 *   IN  (3Fh)        -> status_r()
 *   OUT (3Fh),A      -> data_w()
 *   read  D000-DFFF  -> ram_r(addr - 0xD000)
 *   write D000-DFFF  -> ram_w(addr - 0xD000)  (after the G80 security
 *                       chip's address scrambling for "LD (nn),A"; the LDIR
 *                       Tac/Scan downloads with is not scrambled)
 *
 * Original copyright notice (MAME):
 *   Copyright (c) Aaron Giles.  Redistribution and use in source and binary
 *   forms, with or without modification, are permitted under the terms of
 *   the BSD 3-Clause License (see README.md for the full text).
 */
#ifndef TACSCAN_SEGAUSB_H
#define TACSCAN_SEGAUSB_H

#include <cstddef>
#include <cstdint>

#include "deftypes.h"

class cpu_i8039;

namespace segausb {

// segausb.cpp lines 26-30
constexpr int MASTER_CLOCK = 6000000;
constexpr int CLOCK_2MHZ   = MASTER_CLOCK / 3;        // 2 MHz: the tick
constexpr int PCS_CLOCK    = CLOCK_2MHZ / 2;          // 1 MHz: 8253 ch0/ch1
constexpr int GOS_CLOCK    = CLOCK_2MHZ / 16 / 4;     // 31.25 kHz: ch2 gate
constexpr int MM5837_CLOCK = 100000;                  // noise shift rate

constexpr int TICKS_PER_MCYCLE = 5;    // 8035: 6 MHz / 15 per machine cycle
constexpr int T1_PERIOD_TICKS  = 256;  // usb_timer: 2 MHz / 256 (line 767)
constexpr int PROGRAM_SIZE     = 0x1000;

class Board {
public:
    Board();
    ~Board();
    Board(const Board&) = delete;
    Board& operator=(const Board&) = delete;

    // Power-on: latches, RAM banks, sound state cleared; the 8035 is held in
    // reset until the Z80 writes port 3Fh with bit 7 clear (device_reset).
    // Program RAM keeps its contents.
    void reset();

    // ---- Z80 side ------------------------------------------------------
    uint8_t status_r();                         // IN (3Fh)
    void    data_w(uint8_t data);               // OUT (3Fh)
    uint8_t ram_r(uint16_t offset) const;       // D000-DFFF read
    void    ram_w(uint16_t offset, uint8_t data);  // only while /LOAD (bit 7)

    // Load an image into program RAM directly (a test convenience; the game
    // itself loads through data_w(0xFF) + ram_w + data_w(0x7F)).
    void load_program(const uint8_t* image, size_t size);

    // ---- time ----------------------------------------------------------
    // Advance the board to absolute tick `target` (CPU and sound).
    void run_until(uint64_t target);
    void run(uint64_t ticks) { run_until(m_time + ticks); }
    uint64_t now() const { return m_time; }

    // Run the board for `samples` output samples at `rate` Hz and resample
    // the 2 MHz output to them (box average over each output period).
    // Float output is MAME's stream scale; the int16 one is clipped.
    void render(float* out, int samples, int rate);
    void render(int16_t* out, int samples, int rate, double gain = 1.0);

    // Weight of one of the three 8253 groups in the final mix. 1.0 for all
    // three is MAME's equal-weight mix (the board as designed); anything
    // else is a listening adjustment, not a hardware fact.
    void set_group_gain(int group, double gain) { if (group >= 0 && group < 3) m_group_gain[group] = gain; }

    // Noise filter: false (default) = the five-pole network of drawing
    // 800-0377 sheet 6, as the MiSTer SegaG80V core models it; true = MAME's
    // three-pole "approximation" + CR + x0.075.  For A/B comparison.
    void set_mame_noise(bool mame) { m_mame_noise = mame; }

    // ---- inspection (tests, tracing) ------------------------------------
    bool     cpu_in_reset() const { return m_cpu_reset; }
    uint16_t cpu_pc() const;
    uint8_t  in_latch() const  { return m_in_latch; }
    uint8_t  out_latch() const { return m_out_latch; }
    uint8_t  p2() const        { return m_last_p2_value; }
    const uint8_t* program_ram() const { return m_program_ram; }
    const uint8_t* work_ram() const    { return m_work_ram; }
    uint64_t instructions() const { return m_instructions; }
    // Called on every work-RAM write that hits a sound register (bank 0,
    // offsets 00-17h): time in ticks, offset, data.  Optional.
    void (*trace_cb)(void* ctx, uint64_t time, uint8_t offset, uint8_t data) = nullptr;
    void* trace_ctx = nullptr;

private:
    // ---- the 8035 side (segausb.cpp lines 189-307) ----------------------
    void    cpu_reset_ports();          // mcs48 device_reset: P1 = P2 = FFh
    void    update_t1_clock(uint64_t t);
    uint8_t p1_r();
    void    p1_w(uint8_t data);
    void    p2_w(uint8_t data);
    int     t1_r();
    uint8_t workram_r(uint8_t offset);
    void    workram_w(uint8_t offset, uint8_t data);

    static UINT16 io_read(UINT16 port, z80PortRead* pr);
    static void   io_write(UINT16 port, UINT8 data, z80PortWrite* pw);

    // ---- sound (segausb.cpp lines 317-593) ------------------------------
    struct Filter {
        void   configure(double r, double c);
        double step_rc(double input) { return capval += (input - capval) * exponent; }
        double step_cr(double input) { double const result = input - capval; capval += result * exponent; return result; }
        double capval = 0.0;
        double exponent = 0.0;
    };

    struct Timer8253 {
        struct Channel {
            void clock();
            uint8_t  holding = 0, latchmode = 0, latchtoggle = 0, clockmode = 0;
            uint8_t  bcdmode = 0, output = 0, lastgate = 0, gate = 0;
            uint16_t count = 0, remain = 0;
            int32_t  subcount = 0;
        };
        Channel chan[3];
        double  env[3] = { 0.0, 0.0, 0.0 };
        Filter  chan_filter[2];
        Filter  gate1, gate2;
        uint8_t config = 0;
    };

    void   sound_reset();
    void   stream_update(uint64_t t);   // generate samples up to tick t
    double sound_sample();              // one 2 MHz sample
    void   timer_w(int which, uint8_t offset, uint8_t data);
    void   env_w(int which, uint8_t offset, uint8_t data);

    // ---- state ----------------------------------------------------------
    cpu_i8039* m_cpu = nullptr;
    z80PortRead  m_io_read[5];
    z80PortWrite m_io_write[4];

    uint8_t  m_program_ram[PROGRAM_SIZE];
    uint8_t  m_work_ram[4 * 256];
    uint8_t  m_in_latch = 0;
    uint8_t  m_out_latch = 0;
    uint8_t  m_last_p2_value = 0;
    uint8_t  m_work_ram_bank = 0;
    uint8_t  m_t1_clock = 0;
    uint8_t  m_t1_clock_mask = 0x10;   // jumper setting, device_reset
    uint64_t m_t1_next = T1_PERIOD_TICKS;
    bool     m_cpu_reset = true;

    uint64_t m_time = 0;       // board time (ticks) the Z80 side sees
    uint64_t m_cpu_time = 0;   // 8035 time: start of the next instruction
    uint64_t m_snd_time = 0;   // sound generated up to here
    uint64_t m_instructions = 0;

    Timer8253 m_timer_group[3];
    uint32_t m_noise_shift = 0x15555;
    uint8_t  m_noise_state = 0;
    int32_t  m_noise_subcount = 0;
    double   m_gate_rc1_exp[2] = { 0, 0 };
    double   m_gate_rc2_exp[2] = { 0, 0 };
    Filter   m_final_filter;
    double   m_group_gain[3] = { 1.0, 1.0, 1.0 };   // set_group_gain()
    Filter   m_noise_filters[5];
    bool     m_mame_noise = false;                  // set_mame_noise()
    Filter   m_noise_poles[5];                      // schematic network (MiSTer usb_filter.sv)

    // resampler accumulator (render)
    double   m_acc_sum = 0.0;
    uint32_t m_acc_n = 0;
    uint64_t m_out_pos = 0;    // output samples produced at m_out_rate
    int      m_out_rate = 0;
    uint64_t m_out_base = 0;   // tick at which m_out_pos counting started
};

} // namespace segausb

#endif
