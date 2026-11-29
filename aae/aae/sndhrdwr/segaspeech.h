// license:BSD-3-Clause
// copyright-holders:Aaron Giles (MAME segaspeech.cpp), Space Fury port
/* segaspeech.h - the Sega speech board of the early G80 games (Space Fury,
 * Zektor, Star Trek, Eliminator...): an 8035 running its own 2K ROM, reading
 * LPC frames from up to 16K of speech ROM and feeding them to a GI SP0250.
 *
 * The board logic is MAME's src/mame/sega/segaspeech.cpp (Aaron Giles,
 * BSD-3-Clause), fetched from mamedev/mame master on 2026-11-27, non-netlist
 * build (ENABLE_NETLIST_FILTERING 0):
 *
 *   clock        3.12 MHz master (SPEECH_MASTER_CLOCK) for both the 8035
 *                (one machine cycle = 15 clocks) and the SP0250 (one sample
 *                = 312 clocks, 10 kHz)
 *   8035 program 2K at 0000-07FF, mirrored at 0800 (speech_map)
 *   MOVX A,@R    speech data ROM at 100h * (P2 & 3Fh) + R (rom_r)
 *   MOVX @R,A    the SP0250's FIFO (speech_portmap)
 *   P1 in        the command latch & 7Fh (p1_r)
 *   P1 out       bit 7 = 0 clears the T0 flip-flop (p1_w)
 *   P2 out       the data ROM page (p2_w)
 *   T0           the flip-flop a rising edge of latch bit 7 sets (delayed_speech_w)
 *   T1           the SP0250's DRQ (drq_w)
 *   INT          asserted while latch bit 7 is 0 (delayed_speech_w)
 *   control      (main board OUT 3Bh in Space Fury, MAME init_spacfury)
 *                bit 3 = speech output on (CD4053 channel 1); bit 5 = the
 *                off-board input (not used here)
 *
 * The output: the SP0250's 7-bit sample, held for its 100 us, through the
 * board's analogue output stage (speech_filter.h: C9/R18/R19/C10 and the
 * TL081 with R20/R21/C50, from the drawing as MiSTer's SegaG80V core reads
 * it; MAME's non-netlist build has no filter).  The filter runs at 240 kHz
 * (13 master clocks) and render() averages it over each host sample.  The
 * level is MiSTer's and MAME's: 256 per DAC step at gain 1.0.
 *
 * What is ours: one timeline in master clocks for the 8035 and the SP0250
 * (MAME's scheduler), the wiring of AAE's cpu_i8039 core, the resampler.
 * Space Fury's 8035 program keeps interrupts disabled (DIS I at 000h and
 * 00Dh) and polls T0 and T1, so the core's latched INT (cpu/I8039_CHANGES.md)
 * never comes into play; the line is still driven as MAME drives it.
 */
#ifndef SEGASPEECH_BOARD_H
#define SEGASPEECH_BOARD_H

#include <cstddef>
#include <cstdint>

#include "deftypes.h"
#include "sp0250.h"
#include "speech_filter.h"

class cpu_i8039;

namespace segaspeech {

class Board {
public:
    static constexpr double   MASTER_HZ = 3120000.0;   // SPEECH_MASTER_CLOCK
    static constexpr unsigned CLOCKS_PER_MCYCLE = 15;   // MCS-48: 15 oscillator periods per machine cycle
    static constexpr size_t   PROGRAM_SIZE = 0x800;
    static constexpr size_t   DATA_SIZE = 0x4000;      // MAME's "speech:data" region (P2 bits 0-5)
    static constexpr unsigned FILTER_CLOCKS = 13;      // the output filter's step: 240 kHz, 24 per SP0250 sample
    static constexpr double   OUTPUT_SCALE = 256.0;    // 16-bit per DAC step (MiSTer; MAME's 1/128 of full scale)

    Board();
    ~Board();
    Board(const Board &) = delete;
    Board &operator=(const Board &) = delete;

    /* the ROMs: the 8035 program (2K) and the speech data (up to 16K, the
       rest reads 00h as in MAME's region) */
    void load(const uint8_t *program, size_t program_size, const uint8_t *data, size_t data_size);
    void reset();                           // power-on: the 8035 reset, latch 0, SP0250 reset

    /* How long after power-on the 8035 stays in reset, in master clocks
       (applies from the next reset()).  0 = it runs from time 0, as in
       MAME.  While held, the latch and the T0 flip-flop still follow the
       main board's writes (they are outside the 8035); the 8035's own init
       then clears T0 (CALL 043Bh at 0005h in Space Fury's program). */
    void set_power_on_hold(uint64_t clocks) { m_hold = clocks; }

    /* the main board's side: bring the board up to its own time first
       (run_until), then write, as MAME's synchronize() does */
    void data_w(uint8_t data);              // the command latch (Space Fury: OUT 38h)
    void control_w(uint8_t data);           // Space Fury: OUT 3Bh
    uint8_t latch() const { return m_latch; }
    bool speech_on() const { return m_speech_on; }
    bool ext_on() const { return m_ext_on; }     // control bit 5: the off-board input (Space Fury's effects)

    /* the analogue output stage (speech_filter.h); on by default.  Off: the
       DAC level held, at the same scale (MAME's non-netlist output). */
    void set_output_filter(bool on) { m_filter_on = on; }
    bool output_filter() const { return m_filter_on; }

    /* time, in master clocks since reset */
    uint64_t time() const { return m_time; }
    void run_until(uint64_t clocks);

    /* Advance n samples at `rate` and write them (mono, 16-bit): the
       output stage averaged over each sample, times OUTPUT_SCALE * gain,
       saturated to 16 bits (as MiSTer's output). */
    void render(int16_t *out, int n, int rate, double gain);
    /* the same, unclipped and unscaled (DAC steps at the board's output) */
    void render_raw(double *out, int n, int rate);

    /* observers */
    uint16_t cpu_pc() const;
    uint64_t instructions() const { return m_instructions; }
    const SP0250 &chip() const { return m_sp; }
    uint64_t sp_writes() const { return m_sp_writes; }
    uint64_t commands_taken() const { return m_commands_taken; }   // T0 cleared by the 8035 (P1 bit 7 low)
    double   out_peak() const { return m_out_peak; }       // the largest |output| render() saw, DAC steps
    uint64_t out_clipped() const { return m_out_clipped; } // render() samples saturated at 16 bits
    /* called for every byte the 8035 writes to the SP0250 */
    void (*fifo_cb)(void *ctx, uint64_t clocks, uint8_t data) = nullptr;
    void *fifo_ctx = nullptr;

private:
    static UINT16 io_read(UINT16 port, z80PortRead *pr);
    static void   io_write(UINT16 port, UINT8 data, z80PortWrite *pw);
    void sp_sample();                       // the SP0250's next sample, at m_sp_next
    void advance_filter(uint64_t clocks);   // the output stage up to `clocks`

    cpu_i8039   *m_cpu = nullptr;
    z80PortRead  m_io_read[4];
    z80PortWrite m_io_write[3];
    uint8_t      m_program[0x1000];         // the 2K mirrored to fill the core's 4K space
    uint8_t      m_data[DATA_SIZE];
    SP0250       m_sp;

    uint8_t  m_latch = 0, m_t0 = 0, m_p2 = 0;
    bool     m_speech_on = true;            // MAME: input gain 1.0 until control_w
    bool     m_ext_on = true;
    bool     m_filter_on = true;
    SpeechFilter m_flt;

    uint64_t m_hold = 0;                    // power-on reset hold, master clocks
    uint64_t m_time = 0;                    // the board's time
    uint64_t m_cpu_time = 0;                // the 8035: start of its next instruction
    uint64_t m_sp_next = 0;                 // the SP0250's next sample
    int      m_dac = 0;                     // the SP0250's output, held
    uint64_t m_flt_time = 0;                // the output stage's time
    double   m_acc = 0.0, m_last = 0.0;     // render(): the steps since the last host sample
    unsigned m_acc_n = 0;
    double   m_out_peak = 0.0;
    uint64_t m_out_clipped = 0;
    uint64_t m_out_count = 0;               // render(): samples written since reset
    int      m_out_rate = 0;
    uint64_t m_instructions = 0, m_sp_writes = 0, m_commands_taken = 0;
};

} // namespace segaspeech

#endif
