/* c012294.c - the POKEY core; see c012294.h for the host interface,
 * and for the time model ad_pokey_advance()/ad_pokey_read() share.
 *
 * Translated from the AAE emulator's engine-free POKEY core (Pokey and
 * PokeyHost), minus the AAE adapter (pokey_sh_*, mixer/stream/timer
 * calls, Read_pokey_regs, quad-pokey, MEM callbacks) - that layer is
 * AAE's engine wiring, not chip behaviour.  The timers/IRQ/serial/
 * keyboard/pot pieces are here, driven through ad_pokey_host in place of
 * AAE's virtual PokeyHost.  The audio poly tables and the SKCTL hold on
 * the audio side follow MAME's pokey.cpp (0.286,
 * src/devices/sound/pokey.cpp) - credit to the MAME team for the LFSR
 * arithmetic.  The pot scanner is built stage by stage from the
 * reconstructed schematic's page 4 (see pot_clock()), checked against the
 * Altirra Hardware Reference (Avery Lee), which measured the real chip.
 * The RANDOM shift chain -
 * its registers, what SKCTL's init bits do to it clock by clock, and
 * which timers keep counting while it is held - follows a gate-level
 * transcription of Atari's schematics (Nick Mikstas's atari_pokey,
 * poly_core.v, clock_gen_core.v, freq_control.v) - see c012294.h's
 * ad_rng_chain.
 *
 * VERIFIED ON SILICON.  On 2026-09-20 parts of this file were checked against
 * the two real POKEYs on an Atari Space Duel board, which clocks POKEY 1:1
 * with its 6502, using a replacement boot ROM that reads RANDOM or IRQST on a
 * chosen clock after a write and shows the bytes on the vector monitor.  The
 * same ROM is executed cycle by cycle against this file and the two compared
 * (rig, ROM sources and raw readings: Space Duel Dissasembly\hwtest; write-
 * ups: docs/DECISIONS.md D21 to D23).  Comments below that say "[SILICON]"
 * mark what was measured that way:
 *   - RANDOM across Init: the one-clock Init lag, the one-bit-a-clock ramp
 *     ($FE on clock 8 after SKCTL=0, $FF from clock 9), and that a short
 *     Init hold does not clear the chain                        (chain_clock)
 *   - the 9-bit select's one-clock lag, at five flip phases     (chain_clock)
 *   - the slow clocks' first pulse after Init, 21 / 80          (SLOW64_/
 *                                                        SLOW15_FIRST_DELAY)
 *   - borrow to IRQST = 4 clocks, fast-clock period AUDF + 4
 *                                                   (TIMER_IRQ_STAGE_DELAY)
 *   - an AUDCTL write never reloads a timer: same-value rewrites, 64/15 kHz,
 *     fast/slow both ways, joining and unjoining a pair (both halves), and
 *     all of it again with Init held (2026-09-21, D23)            (W_AUDCTL)
 *   - timers 2 and 4: the first 64 kHz pulse after Init, and STIMER to
 *     IRQST on a joined pair at 1.79 MHz = AUDF + 11, pairs 1+2 and 3+4
 *     (2026-09-21; reported as matching, not read out row by row)
 * All of it is CPU-visible timing on the timers' IRQs and RANDOM, read
 * through a 6502's bus at one POKEY clock per CPU cycle.  NOT checked on
 * silicon: anything analogue (the DAC curve, the high-pass instant, poly
 * phase against the audio pin - a meter on pin 37 of the Space Duel board
 * read the rail at every volume), the keyboard scanner (K0-K5/KR1 are
 * unwired on an arcade board), pots, serial, timer 3 except through the 3+4
 * pair, and a board that runs POKEY at two clocks per CPU cycle.
 *
 * The parts taken from MAME's pokey.cpp - the exact POKEY polynomial
 * formulas - are used under that file's BSD-3-Clause terms, copyright
 * the MAME team and the copyright holders it names (Brad Oliver, Eric
 * Smith, Juergen Buchmueller, and others):
 * redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that redistributions of source
 * code retain this notice, that redistributions in binary form
 * reproduce it in the documentation, and that the names of the
 * copyright holders are not used to endorse derived products without
 * permission; the software is provided "as is" without warranty.  The
 * rest of this file is under the project's licence (see LICENSE).
 *
 * Original code: Ron Fries, PokeySound V2.3 (August 8, 1997).
 *
 * MAME pokey.cpp (0.286, src/devices/sound/pokey.cpp):
 *
 * license:BSD-3-Clause
 * copyright-holders:Brad Oliver, Eric Smith, Juergen Buchmueller
 *
 * POKEY chip emulator 4.9
 *
 * Based on original info found in Ron Fries' Pokey emulator,
 * with additions by Brad Oliver, Eric Smith and Juergen Buchmueller,
 * paddle (a/d conversion) details from the Atari 400/800 Hardware Manual.
 * Polynomial algorithms according to info supplied by Perry McFarlane.
 * Additional improvements from Mike Saarna's A7800 MAME fork.
 *
 * Altirra Hardware Reference Manual, 2026-01-02 Edition:
 *
 * Created by Avery Lee
 * Copyright (c) 2009-2024 Avery Lee, All Rights Reserved.
 *
 * Reconstructed POKEY schematics (PokeyReSchem-13.pdf):
 *
 * by Jorge Cwik vapi.fxatari.com
 * Version 1.3
 * The logic of these schematics was reverse engineered from the actual
 * chip die layout.
 *
 * Nick Mikstas's atari_pokey, HDL/Verilog/Pokey_Cores (poly_core.v,
 * clock_gen_core.v, freq_control.v).
 */
#include <string.h>
#include <math.h>

#include "c012294.h"

/* Paths that run on few clocks: kept out of line so that they do not cost
 * advance_clock() its inlining budget. */
#if defined(_MSC_VER)
#define AD_COLD __declspec(noinline)
#define AD_NOINLINE __declspec(noinline)
#define AD_FORCEINLINE __forceinline
#elif defined(__GNUC__)
#define AD_COLD __attribute__((noinline, cold))
#define AD_NOINLINE __attribute__((noinline))
#define AD_FORCEINLINE inline __attribute__((always_inline))
#else
#define AD_COLD
#define AD_NOINLINE
#define AD_FORCEINLINE inline
#endif

static void notify_pins(ad_pokey *p);
static inline void notify_irq_pin(ad_pokey *p);
static void notify_clocks(ad_pokey *p, bool force);
static void pot_clock(ad_pokey *p);
static void cycle_audio_step(ad_pokey *p, const uint32_t *borrows);
static void cycle_audio_sample(ad_pokey *p);
static int32_t cycle_audio_level(const ad_pokey *p);
static void audio_level_refresh(ad_pokey *p);
static void cycle_audio_integrate(ad_pokey *p, int32_t level, uint32_t halves);
static void audio_queue_clear(ad_pokey *p);
static void audio_playback_config(ad_pokey *p, double dc_hz, double gain);
static void cycle_audio_noise_clock(ad_pokey *p);

/* ------------------------------------------------------------------ */
/* Poly/RNG tables - built once, on first use                          */
/* ------------------------------------------------------------------ */
/* The real chip's LFSRs, all maximal-length (2^n-1 states; probe_pokey.c
 * check (1) proves it).  poly4/5 are a Fibonacci LFSR with XNOR
 * feedback on bits 2 and size-1, seeded from 0.  poly9/17 feed bit0 XOR
 * bit5 back into bit8 (9-bit), seeded from all ones; the 17-bit case is
 * that 9-bit LFSR extended by an 8-bit shift register, folding bit8 XOR
 * bit13 back into bit7 of the low byte.  The render indexes g_polyN for
 * the audio toggle bit (`& 1`).  RANDOM does not use a table: it reads
 * the shift chain itself (the "RANDOM shift chain" section below) - the
 * g_randN slices (`& 0xff` for 9-bit, `>> 8 & 0xff` for 17-bit) are
 * built only for the probe, which checks the chain against them.
 *
 * Shared tables are initialized on first use; the audio needs under
 * 1 KiB of them (poly4/poly5 and the DAC curve), the 9/17-bit tables
 * are AD_PROBE only. Initialize chips serially before starting worker
 * threads; table initialization is not synchronized. */

#ifdef AD_PROBE
/* Probe only: the audio never indexes a poly table - it reads the
 * shift registers themselves (p4, p5, rng) - so these exist solely for
 * probe_pokey.c's checks that the registers walk the maximal-length
 * sequences. */
static uint8_t g_poly4[15];
static uint8_t g_poly5[31];
static uint8_t g_poly9[511];
static uint8_t g_poly17[131071];
static uint8_t g_rand9[511];
static uint8_t g_rand17[131071];
#endif
static bool    g_tables_built = false;
/* The DAC transfer curve, indexed by the summed channel weights (0..412,
 * units of 0.02 V), PCM units, negative-going: the chip pulls its output
 * DOWN from the pull-up as volume rises.  Built once with the polys. */
static int16_t g_dac_curve[413];

/* Fibonacci LFSR: each step folds bits 2 and (size-1) of the running
 * state through XNOR into a new bit shifted in at position 0; only the
 * table entry is masked down to `size` bits; the running `lfsr` is left
 * to grow (it never affects the tap bits, which stay at fixed low
 * offsets from the shifted-in end). */
#ifdef AD_PROBE
static void poly_init_4_5(uint8_t *poly, int size)
{
    uint32_t mask = (1u << size) - 1;
    uint32_t lfsr = 0;
    int xorbit = size - 1;
    for (uint32_t i = 0; i < mask; ++i) {
        uint32_t newbit = (~((lfsr >> 2) ^ (lfsr >> xorbit))) & 1u;
        lfsr = (lfsr << 1) | newbit;
        poly[i] = (uint8_t)((lfsr & mask) & 1u);
    }
}
#endif /* AD_PROBE */

/* Writes both slices of each state in the same pass (see the table
 * comment above): g_polyN gets the toggle bit, g_randN (probe builds
 * only; NULL otherwise) gets the RANDOM byte.  Seeded from lfsr = mask
 * (all ones): in this register's polarity that is the complement of the
 * chip's all-zero 9-bit register, so the tables line up with the chain
 * (see chain_to_vec()). */
#ifdef AD_PROBE
static void poly_init_9_17(uint8_t *poly, uint8_t *rnd, int size)
{
    uint32_t mask = (size == 17) ? 0x1FFFFu : 0x1FFu;
    uint32_t lfsr = mask;
    for (uint32_t i = 0; i < mask; ++i) {
        uint8_t byte;
        if (size == 17) {
            uint32_t in8 = ((lfsr >> 8) & 1u) ^ ((lfsr >> 13) & 1u);
            uint32_t in  = lfsr & 1u;
            lfsr >>= 1;
            lfsr = (lfsr & 0xFF7Fu) | (in8 << 7);
            lfsr = (in << 16) | lfsr;
            byte = (uint8_t)((lfsr >> 8) & 0xFFu);
        } else {
            uint32_t in = (lfsr & 1u) ^ ((lfsr >> 5) & 1u);
            lfsr >>= 1;
            lfsr = (in << 8) | lfsr;
            byte = (uint8_t)(lfsr & 0xFFu);
        }
        if (rnd)
            rnd[i] = byte;
        poly[i] = (uint8_t)(lfsr & 1u);
    }
}
#endif /* AD_PROBE */

/* ------------------------------------------------------------------ */
/* RANDOM shift chain                                                  */
/* ------------------------------------------------------------------ */
/* The chip's 9/17-bit polynomial, register for register from
 * poly_core.v (see ad_rng_chain in c012294.h for the register names).
 * Hardware polarity: the 9-bit register's bits are the complement of
 * the RANDOM byte, the XNOR of its bits 5 and 0 feeds the 17-bit
 * extension, and the head of the 9-bit register takes the NOR of the
 * three registered switch outputs - or a zero while the SKCTL init
 * bits are clear (Init).  With the 17-bit poly selected the switch
 * routes bit 0 of the extension round to the head (17 stages counting
 * the switch's own flop); with the 9-bit poly it routes the XNOR
 * straight round (9 stages), and the extension keeps shifting unseen.
 * The clock never stops: Init and the select only change the feeds.
 *
 * Holding Init shifts a zero into the head every clock.  After eight
 * the 9-bit register is clear (RANDOM 0xFF), from the ninth the XNOR of
 * two zeros feeds ones into the extension, and after seventeen the
 * whole chain is at rest: it stays there for as long as the hold lasts,
 * and a release inside those seventeen clocks resumes from whatever mix
 * of old and new bits the chain holds at that moment.  The one-clock
 * blank when the select flips (nors[1]) and the clock's delay on the
 * select (swDelay) are in here too, so flipping AUDCTL's poly bit
 * mid-run does what the chip does. */

/* One clock of the chain: the negedge always block of poly_core.v. */
static inline void chain_step(ad_rng_chain *c, bool init, bool sel9)
{
    uint32_t fb917 = (((c->l9 >> 5) ^ c->l9) & 1u) ^ 1u;        /* ~(l9[5] ^ l9[0]) */
    uint32_t nors0 = ((c->l17 & 1u) | (uint32_t)sel9) ^ 1u;     /* ~(l17[0] | sel9) */
    uint32_t nors1 = ((uint32_t)c->swdelay | (uint32_t)!sel9) ^ 1u; /* ~(swDelay | ~sel9) */
    uint32_t nors2 = ((uint32_t)!sel9 | fb917) ^ 1u;            /* ~(~sel9 | fb917) */
    uint32_t swout = ((uint32_t)init | (uint32_t)(c->nd != 0)) ^ 1u; /* ~(Init | nD[0..2]) */
    c->l9      = (uint8_t)((c->l9 >> 1) | (swout << 7));
    c->l17     = (uint8_t)((c->l17 >> 1) | (fb917 << 7));
    c->swdelay = (uint8_t)sel9;
    c->nd      = (uint8_t)(nors0 | (nors1 << 1) | (nors2 << 2));
}

/* One clock of the 4- and 5-bit polys (poly_core.v's 4/5-bit structures,
 * register for register; see p4/p5 in c012294.h).  Feedback is the XOR of
 * stages 0 and 1 (4-bit) or 0 and 2 (5-bit), registered; the head takes
 * NOR(Init, feedback).  Held (Init), zeros walk in and the register is
 * all-zero after 4/5 clocks. */
static inline void poly45_step(ad_pokey *p, bool init)
{
    const uint8_t l4 = p->p4 & 7u, fb4 = (p->p4 >> 3) & 1u;
    const uint8_t l5 = p->p5 & 15u, fb5 = (p->p5 >> 4) & 1u;
    const uint8_t in4 = (uint8_t)((fb4 | (uint8_t)init) ^ 1u);
    const uint8_t in5 = (uint8_t)((fb5 | (uint8_t)init) ^ 1u);
    const uint8_t nfb4 = (uint8_t)((l4 ^ (l4 >> 1)) & 1u);
    const uint8_t nfb5 = (uint8_t)((l5 ^ (l5 >> 2)) & 1u);
    p->p4 = (uint8_t)((l4 >> 1) | (in4 << 2) | (nfb4 << 3));
    p->p5 = (uint8_t)((l5 >> 1) | (in5 << 3) | (nfb5 << 4));
}

/* The chain as ad_pokey_reset() leaves it: at rest under a long hold
 * with the 17-bit poly selected (AUDCTL = 0), the state a chip that has
 * seen SKCTL = 0 for seventeen clocks is in. */
static void chain_reset(ad_rng_chain *c)
{
    c->l9 = 0; c->l17 = 0xFF; c->swdelay = 0; c->nd = 0;
}

/* Avery Lee, Altirra Hardware Reference Appendix E.2:
 * measured bit drops .12/.26/.56/1.12V. The exponential is a
 * hand-fitted combined-channel approximation, not resistor values.
 * https://www.virtualdub.org/downloads/Altirra%20Hardware%20Reference%20Manual.pdf
 * 4*(.12+.26+.56+1.12) = 8.24V, or 412 units of .02V. */
static void dac_curve_init(void)
{
    for (int i = 0; i <= 412; ++i) {
        double x = (double)i / 412.0;
        double y = 2.171 * (x <= 0.14 ? x :
            0.14 + (1.0 - exp(-2.85 * (x - 0.14))) / 2.85);
        if (y > 1.0) y = 1.0; /* rounded fit overshoots by ~0.000026 */
        g_dac_curve[i] = (int16_t)-(int32_t)(32767.0 * y + 0.5);
    }
}

static void build_tables(void)
{
    if (g_tables_built)
        return;
    dac_curve_init();
#ifdef AD_PROBE
    poly_init_4_5(g_poly4, 4);
    poly_init_4_5(g_poly5, 5);
    poly_init_9_17(g_poly9, g_rand9, 9);
    poly_init_9_17(g_poly17, g_rand17, 17);
#endif
    g_tables_built = true;
}

#ifdef AD_PROBE
const uint8_t *ad_pokey_dbg_poly4(void)  { build_tables(); return g_poly4;  }
const uint8_t *ad_pokey_dbg_poly5(void)  { build_tables(); return g_poly5;  }
const uint8_t *ad_pokey_dbg_poly9(void)  { build_tables(); return g_poly9;  }
const uint8_t *ad_pokey_dbg_poly17(void) { build_tables(); return g_poly17; }
const uint8_t *ad_pokey_dbg_rand9(void)  { build_tables(); return g_rand9;  }
const uint8_t *ad_pokey_dbg_rand17(void) { build_tables(); return g_rand17; }
#endif

/* ------------------------------------------------------------------ */
/* Channel period, exactly as documented in aae_pokey.cpp               */
/* ------------------------------------------------------------------ */
/* Returns the TRUE half-period in base-clock ticks. */
static uint32_t channel_period(const uint8_t *AUDF, uint8_t AUDCTL, uint32_t base_mult, int ch)
{
    bool hi1 = (AUDCTL & CTL_CH1_HICLK) != 0;
    bool hi3 = (AUDCTL & CTL_CH3_HICLK) != 0;
    uint32_t d;
    switch (ch) {
    case 0: d = hi1 ? (uint32_t)(AUDF[0] + 4) : (uint32_t)((AUDF[0] + 1) * base_mult); break;
    case 1:
        if (AUDCTL & CTL_CH12_JOIN)
            d = hi1 ? (uint32_t)(AUDF[1] * 256 + AUDF[0] + 7)
                    : (uint32_t)((AUDF[1] * 256 + AUDF[0] + 1) * base_mult);
        else
            d = (uint32_t)((AUDF[1] + 1) * base_mult);
        break;
    case 2: d = hi3 ? (uint32_t)(AUDF[2] + 4) : (uint32_t)((AUDF[2] + 1) * base_mult); break;
    case 3:
        if (AUDCTL & CTL_CH34_JOIN)
            d = hi3 ? (uint32_t)(AUDF[3] * 256 + AUDF[2] + 7)
                    : (uint32_t)((AUDF[3] * 256 + AUDF[2] + 1) * base_mult);
        else
            d = (uint32_t)((AUDF[3] + 1) * base_mult);
        break;
    default: return 1;
    }
    return d ? d : 1;
}

static void recompute_channel(ad_pokey *p, int ch)
{
    if (ch < 0 || ch >= 4)
        return;
    p->divisor[ch] = channel_period(p->AUDF, p->AUDCTL, p->base_mult, ch);
}

static void recompute_all(ad_pokey *p)
{
    for (int i = 0; i < 4; ++i)
        recompute_channel(p, i);
}

/* Hardware timer index (0,1,2 = TIMR1/TIMR2/TIMR4) -> the AUDF channel
 * that drives its period, and its IRQEN/IRQST bit.  As AAE's
 * timer_channel()/timer_irq_bit(); the IRQ_TIMR1/2/4 bits are 1<<w by
 * definition. */
static int timer_channel(int which)
{
    return which == 2 ? 3 : which == 3 ? 2 : which;
}

static uint8_t timer_irq_bit(int which)
{
    return (uint8_t)(1u << which); /* bit 3 is internal only, never an IRQ */
}

/* Shared slow-clock phase -------------------------------------------------
 *
 * The 64KHz and 15KHz clocks are common POKEY clock sources, not private
 * divide-by-N delays that restart with each timer write.  Altirra HRM 5.4:
 * their phase is set by leaving initialization mode and remains locked until
 * init is re-entered.  HRM 5.2 gives the directly observable anchor for a
 * fully reset clock with AUDF=0: IRQST asserts 24 cycles after leaving init on
 * the 64KHz clock and 83 cycles after on the 15KHz clock.  The timer IRQ
 * pipeline in this core is independently measured at four cycles. The current
 * source anchors below are 21/80, giving IRQST at 25/84 in this API. Acid800
 * 1.2 brackets reads at 83/84 (15K) and 80/81 (64K, AUDF=2). Altirra 4.40
 * independently schedules IRQST at 25/84 (22/81 source tick + 3 borrow).
 * HRM's 24/83 sentence disagrees with these observable boundaries. Preserve
 * the tested timing; see docs/POKEY-SLOW-CLOCK-EVIDENCE.md. This comparison
 * establishes API deadlines, not the physical chip's internal latch phases.
 * Subsequent pulses are exactly 28 / 114 cycles apart.
 *
 * [SILICON] 2026-09-20, D21: IRQST read on each clock after the SKCTL write
 * that leaves Init, timer 1's IRQ enabled.  64 kHz clock, AUDF1 = 2: high at
 * 80, low at 81.  15 kHz clock, AUDF1 = 0: high at 83, low at 84.  That is
 * the 21/80 anchors below (third 64 kHz pulse at 21 + 56 = 77, first 15 kHz
 * pulse at 80, each + 4 to IRQST) and the acid800 brackets quoted above, on a
 * real chip; HRM 5.2's 24/83 sentence is not what the chip does.
 *
 * Keep the timer countdown itself in machine-cycle distance (tcnt[]) because
 * the rest of this core and the serial/two-tone paths already consume it that
 * way.  The only requirement for a slow timer is that tcnt always land on a
 * shared source-clock pulse.  Rearms therefore align to slow_clock_delay(),
 * and an init hold saves the number of remaining source pulses before
 * resetting/rephasing the clocks. */
#define SLOW64_FIRST_DELAY 21u
#define SLOW15_FIRST_DELAY 80u

static bool timer_fast_clock(const ad_pokey *p, int which)
{
    switch (which) {
    case 0:  return (p->AUDCTL & CTL_CH1_HICLK) != 0;
    case 1:  return (p->AUDCTL & (CTL_CH12_JOIN | CTL_CH1_HICLK)) ==
                    (CTL_CH12_JOIN | CTL_CH1_HICLK);
    case 3: return (p->AUDCTL & CTL_CH3_HICLK) != 0;
    default: return (p->AUDCTL & (CTL_CH34_JOIN | CTL_CH3_HICLK)) ==
                    (CTL_CH34_JOIN | CTL_CH3_HICLK);
    }
}

/* Is the 15/64 kHz source still running?  While the chip runs, and for the
 * one or two clocks of an Init entry's tail (D33, see W_SKCTL): Init written
 * at x with the selected pulse due at x+1 or x+2 still delivers that pulse.
 * On the die nothing on its path has an Init input - the divider row ->
 * "2" -> 64KHZ/HSYNC "1" -> mux -> "2" -> audClock "1" (die/clocks.c 144-145,
 * 155-156), nor the counter gate NOR(enFastClk, Ld, audClock) - so the
 * stages already holding it finish.  The slow timers count through the
 * tail with tcnt still on the source phase. */
static bool slow_clock_live(const ad_pokey *p)
{
    return p->rng_enabled || p->slow_init_tail;
}

static uint32_t slow_clock_period(const ad_pokey *p)
{
    return (p->AUDCTL & CTL_CLK15) ? DIV_15 : DIV_64;
}

static uint64_t slow_clock_next_abs(const ad_pokey *p)
{
    return (p->AUDCTL & CTL_CLK15) ? p->slow_next_15 : p->slow_next_64;
}

/* Cycles from the current machine time to the NEXT selected slow-clock
 * pulse.  slow_next_* is normally already in the future.  The normalization
 * also makes this safe inside an aggregate advance() before the stored phase
 * has been rolled forward to the end of the slice. */
static uint32_t slow_clock_delay(const ad_pokey *p)
{
    const uint32_t period = slow_clock_period(p);
    uint64_t next = slow_clock_next_abs(p);

    if (!next)
        return (p->AUDCTL & CTL_CLK15) ? SLOW15_FIRST_DELAY : SLOW64_FIRST_DELAY;
    if (next > p->cycles)
        return (uint32_t)(next - p->cycles);

    uint32_t mod = (uint32_t)((p->cycles - next) % period);
    return mod ? (period - mod) : period;
}

/* D38: clocks from now to the k-th (k >= 1) next pulse of the selected slow
 * clock.  Normally the first pulse, then one period apart; but right after
 * a one-clock Init hold the second can come later (D36: the stray first
 * pulse at release + 1, the restarted chain's own 127 clocks on).  Every
 * countdown that is set while that second pulse is pending (STIMER, AUDCTL,
 * a reload or wrap) uses it. */
static uint32_t slow_pulse_at(const ad_pokey *p, uint32_t k)
{
    const uint32_t period = slow_clock_period(p);
    const uint64_t second = (p->AUDCTL & CTL_CLK15) ? p->slow_second_15 : p->slow_second_64;
    /* D38: on the stray pulse's own clock (a reload retiring in
     * advance_clock() before slow_clocks_advance_phase() rolls the marker
     * on) that pulse is now, so the next one is the second.  Die: STIMER
     * 203, Init 204, release 205, 15 kHz pulses 206 and 333: no event at 324. */
    if (second && slow_clock_live(p) && slow_clock_next_abs(p) &&
        slow_clock_next_abs(p) <= p->cycles)
        return (uint32_t)(second - p->cycles) + (k ? k - 1u : 0u) * period;
    if (k <= 1 || !second || !slow_clock_live(p))
        return slow_clock_delay(p) + (k ? k - 1u : 0u) * period;
    return (uint32_t)(second - p->cycles) + (k - 2u) * period;
}

/* D32: the high half of a joined pair counts the low half's Timer pulse,
 * which trails the low half's borrow by three clocks on ANY clock - the
 * channel 2/4 clock mux is two static pass gates (Timer1/Timer3 and
 * audClock) into NOR(M, Ld) with no clock-dependent element between the
 * two borrows (PokeyReSchem p.5, crop p5 3050 440 3310 740; die/timers.c).
 * On the 1.79 MHz clock channel_period()'s +7 already holds those three.
 * On the 15/64 kHz clocks tcnt is aligned to the source pulse the low half
 * borrows on, so the high half's tcnt carries the three as a skew past the
 * pulse; this returns it (0 for every other timer).  Die: AUDCTL $10,
 * AUDF1 1, AUDF2 0, release at 20: 64 kHz pulse 69, c1.u 71, Timer1 72,
 * c2.u 74, Timer2 75 - IRQST bit 0 at 73, bit 1 at 76. */
#define JOIN_CARRY_DELAY 3u

static uint32_t join_carry_skew(const ad_pokey *p, int w)
{
    if (w == 1)
        return (p->AUDCTL & (CTL_CH12_JOIN | CTL_CH1_HICLK)) == CTL_CH12_JOIN ?
               JOIN_CARRY_DELAY : 0u;
    if (w == 2)
        return (p->AUDCTL & (CTL_CH34_JOIN | CTL_CH3_HICLK)) == CTL_CH34_JOIN ?
               JOIN_CARRY_DELAY : 0u;
    return 0u;
}

static uint32_t slow_divisor_ticks(const ad_pokey *p, int w)
{
    const uint32_t period = slow_clock_period(p);
    const uint32_t div = p->divisor[timer_channel(w)];
    uint32_t ticks = (div + period - 1) / period;
    return ticks ? ticks : 1;
}

/* D35: what a timer still in its three-clock reload pipeline loads when that
 * reload retires, under the CURRENT AUDCTL bits: a joined low half whose high
 * half is not resetting the pair on the same clock wraps (256), anything else
 * takes its divisor.  On the die the reload is Ld = NOR "1"(reload, w), w being
 * the channel's own borrow or, for channels 1 and 3 in 16-bit mode, the high
 * half's (die/timers.c, the w mux) - sampled when it retires, not when the
 * borrow formed. */
static bool reload_wraps(const ad_pokey *p, int w)
{
    if (w == 0)
        return (p->AUDCTL & CTL_CH12_JOIN) &&
               p->timer_reload_delay[1] != p->timer_reload_delay[0];
    if (w == 3)
        return (p->AUDCTL & CTL_CH34_JOIN) &&
               p->timer_reload_delay[2] != p->timer_reload_delay[3];
    return false;
}

/* Source pulses owed after a pending reload retires (slow clocks). */
static uint32_t staged_reload_ticks(const ad_pokey *p, int w)
{
    return reload_wraps(p, w) ? 256u - p->pipe_counts[w] : slow_divisor_ticks(p, w);
}

/* Convert an aligned machine-cycle countdown back into the number of shared
 * source pulses still required.  This is what init must preserve: HRM 5.2
 * explicitly says the 15/64K clocks reset but the timer counters do not. */
static uint32_t slow_remaining_ticks(const ad_pokey *p, int w)
{
    /* D35 (and the D32 review): in the reload pipeline tcnt holds the raw
     * divisor staged at the borrow, not a pulse-aligned count; what the
     * timer owes is what the reload will load. */
    if (p->timer_reload_delay[w])
        return staged_reload_ticks(p, w);
    const uint32_t period = slow_clock_period(p);
    const uint32_t delay = slow_clock_delay(p);
    /* a slow-joined high half's tcnt runs JOIN_CARRY_DELAY past the pulse
     * (D32); the pulses are counted from the pulse itself */
    const uint32_t skew = join_carry_skew(p, w);
    const uint32_t count = p->tcnt[w] > skew ? p->tcnt[w] - skew : 0u;
    if (count <= delay)
        return 1;
    const uint32_t d2 = slow_pulse_at(p, 2);     /* D38: a late second pulse */
    if (count <= d2)
        return 2;
    return 2 + (count - d2 + period - 1) / period;
}

/* Recover the high counter in LOW-UNDERFLOW units, not source pulses.
 * The raw countdown alone includes the low counter and the carry pipeline;
 * ceil(tcnt/256) overcounts when a fast low counter is near $FF. */
static uint32_t joined_remaining_ticks(const ad_pokey *p, int hi)
{
    const int lo = hi == 1 ? 0 : 3;
    if (!timer_fast_clock(p, lo)) {
        if (p->timer_reload_delay[lo] && !p->timer_reload_delay[hi]) {
            /* D32: as on the fast clock, the low half's carry is in flight
             * until its borrow + 3 and the high half still owes it; tcnt
             * less the stages left is whole 256-pulse laps (also under
             * Init, where timers_running() lets that carry land). */
            /* D35: tcnt runs to the low half's next underflow, then whole
             * laps, then the three; that next underflow can come before a
             * full lap (a lap begun on another clock), so round up. */
            const uint32_t lap = 256u * slow_clock_period(p);
            return p->tcnt[hi] > JOIN_CARRY_DELAY
                 ? 1u + (p->tcnt[hi] - JOIN_CARRY_DELAY + lap - 1u) / lap : 1u;
        }
        const uint32_t ticks = slow_clock_live(p) ? slow_remaining_ticks(p, hi)
                                                  : p->slow_hold_ticks[hi];
        return ticks ? (ticks + 255u) / 256u : 1u;
    }
    if (p->timer_reload_delay[hi]) {
        /* STIMER/high underflow has staged a full joined period. Both
         * counters sample AUDF at retirement; use that staged count here,
         * not a possibly newer AUDF write. */
        return p->tcnt[hi] >= 7 ? 1u + (p->tcnt[hi] - 7u) / 256u : 1u;
    }
    if (p->timer_reload_delay[lo]) {
        /* D23: the high counter still owes the carry until low borrow+3.
         * A gap formula here would subtract it three clocks too soon. */
        return p->tcnt[hi] > JOIN_CARRY_DELAY
             ? 1u + (p->tcnt[hi] - JOIN_CARRY_DELAY + 255u) / 256u : 1u;   /* as above, D35 */
    }
    const int64_t gap = (int64_t)p->tcnt[hi] - p->tcnt[lo] - 3;
    return gap >= 0 ? 1u + (uint32_t)gap / 256u : 1u;
}

/* D35: clocks from now to a low half's next borrow, counting a reload still
 * in its pipeline as it will retire (advance_clock()): r clocks on, under
 * the current bits, wrapping or reloading (reload_wraps()).  Fast: the
 * period then runs from the borrow, as advance_clock()'s - 3 says.  Slow:
 * the first pulse counted is the first one after the reload clock - a pulse
 * on the reload clock itself is masked by Ld (die/timers.c: /CR = NOR(...,
 * Ld, ...)), and rearm_timer() at the reload sees it as already past. */
static uint32_t low_next_borrow(const ad_pokey *p, int lo)
{
    const uint32_t r = p->timer_reload_delay[lo];
    if (!r)
        return p->tcnt[lo];
    const bool wraps = reload_wraps(p, lo);
    /* a wrap is no load: the counter goes on counting through the
     * pipeline, 256 counts from its borrow (advance_clock()'s pipe_counts) */
    const uint32_t left = 256u - p->pipe_counts[lo];
    if (timer_fast_clock(p, lo))
        return wraps ? left : r + p->divisor[timer_channel(lo)] - 3u;
    const uint32_t period = slow_clock_period(p);
    if (!slow_clock_live(p))   /* held: re-anchored on release; at most one lap,
                                * as joined_remaining_ticks() reads it back */
        return (wraps ? left : staged_reload_ticks(p, lo)) * period;
    if (wraps)
        return slow_pulse_at(p, left);
    /* a load masks a pulse up to and on its reload clock */
    const uint32_t idx = slow_pulse_at(p, 1) <= r ? 2u : 1u;
    return slow_pulse_at(p, idx + staged_reload_ticks(p, lo) - 1u);
}

/* D36: the two divider chains, node for node (die/clocks.c), stepped only
 * across Init.  Init enters just their head gates - n0 = NOR(p, Init) and
 * m0 = NOR(row64, xo64, Init) - and the rest of each chain moves on one stage
 * per clock (15 kHz: n0..n6, "2"/"1" each; 64 kHz: m0..m9, one per half), so
 * a hold shorter than the chain only partly resets it, and the first pulse
 * after the release depends on what was left.  A hold that flushes both gives
 * the rest state, from which the first pulses fall at 21 and 80 (D21).  Die
 * vs this model, the audClock pulse train after every entry phase and holds
 * 1-10: identical at 64 and 15 kHz (scratch emutest.c). */
static void clk_rest(ad_clk_chains *c)
{
    for (int k = 0; k < 7; ++k) { c->n[k] = 0; c->a[k] = 1; }
    c->p = 0; c->pm = 1; c->h1 = 1; c->hs = 0;
    for (int k = 0; k < 10; ++k) c->m[k] = (uint8_t)(k & 1);
    c->rm = 1; c->xm = 1; c->k1 = 1; c->k64 = 0;
}

#ifdef AD_PROBE
/* Test hook: chain steps walked, so a test can bound one write (D50). */
uint64_t ad_pokey_probe_clk_steps = 0;
#endif

/* One clock, phase 1 then phase 2; init = the Init line this clock (SKCTL's
 * register, and so Init, changes in phase 1 of the clock after the write). */
static void clk_clock(ad_clk_chains *c, bool init)
{
#ifdef AD_PROBE
    ++ad_pokey_probe_clk_steps;
#endif
    /* phase 1 */
    c->pm = (uint8_t)!c->p;
    c->n[0] = (uint8_t)!(!c->pm || init);                 /* NOR(p coupled, Init) */
    for (int k = 1; k < 7; ++k) c->n[k] = (uint8_t)!c->a[k];
    c->hs = (uint8_t)!c->h1;                              /* HSYNC */
    c->m[0] = (uint8_t)!(!c->rm || !c->xm || init);       /* NOR(row64, xo64, Init) */
    for (int k = 1; k < 10; k += 2) c->m[k] = (uint8_t)!c->m[k - 1];
    c->k64 = (uint8_t)!c->k1;                             /* 64KHZ */
    /* phase 2: the wired-NOR rows and the XNOR feedback */
    const uint8_t row15 = (uint8_t)!(!c->n[0] || c->n[1] || c->n[2] || !c->n[3] ||
                                     c->n[4] || c->n[5] || !c->n[6]);
    const uint8_t xn15 = (uint8_t)(c->n[5] == c->n[6]);
    const uint8_t row64 = (uint8_t)!(c->m[1] || !c->m[3] || c->m[5] || c->m[7] || c->m[9]);
    const uint8_t xo64 = (uint8_t)(c->m[5] != c->m[9]);
    c->p = (uint8_t)!(row15 || xn15);
    for (int k = 1; k < 7; ++k) c->a[k] = (uint8_t)!c->n[k - 1];
    c->h1 = (uint8_t)!row15;
    c->rm = (uint8_t)!row64;
    c->xm = (uint8_t)!xo64;
    c->m[0] = (uint8_t)!(!c->rm || !c->xm || init);
    for (int k = 2; k < 10; k += 2) c->m[k] = (uint8_t)!c->m[k - 1];
    c->k1 = (uint8_t)!row64;
}

/* The chains after the current clock, the chip running.  Within 256 clocks
 * of the last release, step them on from the state saved there (a short hold
 * can leave them off their periodic orbit for up to 13 clocks); later, they
 * are on the orbit, which the rest state starts on, so the clocks to the next
 * pulse (slow_next_*) say where. */
static void clk_now(const ad_pokey *p, ad_clk_chains *out)
{
    const uint64_t since = p->cycles - p->clk_rel_cycle;
    if (since < 256) {
        *out = p->clk_rel;
        for (uint64_t i = 0; i < since; ++i) clk_clock(out, false);
        return;
    }
    const uint32_t d64 = (uint32_t)(p->slow_next_64 - p->cycles);
    const uint32_t d15 = (uint32_t)(p->slow_next_15 - p->cycles);
    const uint32_t t64 = d64 <= SLOW64_FIRST_DELAY ? SLOW64_FIRST_DELAY - d64
                                                   : SLOW64_FIRST_DELAY + DIV_64 - d64;
    const uint32_t t15 = d15 <= SLOW15_FIRST_DELAY ? SLOW15_FIRST_DELAY - d15
                                                   : SLOW15_FIRST_DELAY + DIV_15 - d15;
    ad_clk_chains c15;
    clk_rest(out);
    for (uint32_t i = 0; i < t64; ++i) clk_clock(out, false);
    clk_rest(&c15);
    for (uint32_t i = 0; i < t15; ++i) clk_clock(&c15, false);
    out->p = c15.p; out->pm = c15.pm; out->h1 = c15.h1; out->hs = c15.hs;
    memcpy(out->n, c15.n, sizeof out->n);
    memcpy(out->a, c15.a, sizeof out->a);
}

/* D38: clocks from now to the borrow of a joined high half that owes
 * `owed` (>= 1) more low-half underflows: the low half's next one, then
 * whole laps, then JOIN_CARRY_DELAY.  On a slow clock the lap after that
 * next underflow starts at the first source pulse after it, which is not one
 * period on when the underflow came off the current pulse grid (D34: on the
 * old clock's pulse just after a select change).  Die: $10 -> $11 at 60, one
 * clock before the 64 kHz pulse the low half (AUDF 1/1) underflows on:
 * timer 2 at 29169, not 29252. */
static uint32_t joined_hi_deadline(const ad_pokey *p, int lo, uint32_t owed)
{
    const uint32_t lo_next = low_next_borrow(p, lo);
    if (owed <= 1)
        return lo_next + JOIN_CARRY_DELAY;
    if (timer_fast_clock(p, lo))
        return lo_next + (owed - 1u) * 256u + JOIN_CARRY_DELAY;
    const uint32_t period = slow_clock_period(p);
    if (!slow_clock_live(p))
        return lo_next + (owed - 1u) * 256u * period + JOIN_CARRY_DELAY;
    uint32_t k = 1;                                 /* first pulse after lo_next */
    if (slow_pulse_at(p, 1) <= lo_next) {
        const uint32_t d2 = slow_pulse_at(p, 2);
        k = d2 > lo_next ? 2u : 3u + (lo_next - d2) / period;
    }
    return slow_pulse_at(p, k + 255u + (owed - 2u) * 256u) + JOIN_CARRY_DELAY;
}

static void slow_clocks_enter_init(ad_pokey *p)
{
    for (int w = 0; w < 4; ++w)
        if (!timer_fast_clock(p, w))
            p->slow_hold_ticks[w] = slow_remaining_ticks(p, w);

    /* Both polynomial source clocks are held in their reset states in init. */
    p->slow_next_64 = 0;
    p->slow_next_15 = 0;
    p->slow_second_64 = p->slow_second_15 = 0;
}

static void slow_clocks_leave_init(ad_pokey *p)
{
    /* D36: run the chains through the hold - Init high on the clocks after
     * the entry write up to and including this one; 64 clocks of Init leave
     * both at rest - and then on until each gives its first pulse: audClock
     * carries 64KHZ / HSYNC one clock after they rise.  From rest that is
     * 21 and 80 (D21); a short hold (under 5 clocks at 64 kHz, under 7 at
     * 15 kHz) gives earlier or later ones (die: hold 1, 64 kHz 1..31). */
    {
        ad_clk_chains c = p->clk_entry;
        uint64_t held = p->cycles - p->clk_entry_cycle;
        if (held > 64) held = 64;
        for (uint64_t i = 0; i < held; ++i) clk_clock(&c, true);
        p->clk_rel = c;
        p->clk_rel_cycle = p->cycles;
        /* the first two pulses of each: a one-clock hold can let a pulse
         * already in the output stages out first and restart the chain
         * behind it (15 kHz: R+1, then R+128 - not R+115) */
        uint32_t f64[2] = { 0, 0 }, f15[2] = { 0, 0 };
        for (uint32_t j = 1; (!f64[1] || !f15[1]) && j <= 3u * DIV_15 + 8u; ++j) {
            if (!f64[1] && c.k64) f64[f64[0] ? 1 : 0] = j;
            if (!f15[1] && c.hs)  f15[f15[0] ? 1 : 0] = j;
            clk_clock(&c, false);
        }
        /* Both chains pulse within their first two periods from any state
         * the hold can leave, so f64[0] / f15[0] are always set; the 21 / 80
         * fallbacks only keep a corrupted state from parking the clocks. */
        p->slow_next_64 = p->cycles + (f64[0] ? f64[0] : SLOW64_FIRST_DELAY);
        p->slow_next_15 = p->cycles + (f15[0] ? f15[0] : SLOW15_FIRST_DELAY);
        p->slow_second_64 = (f64[1] && f64[1] != f64[0] + DIV_64) ? p->cycles + f64[1] : 0;
        p->slow_second_15 = (f15[1] && f15[1] != f15[0] + DIV_15) ? p->cycles + f15[1] : 0;
    }

    const uint32_t period = slow_clock_period(p);
    const uint32_t first = (uint32_t)(slow_clock_next_abs(p) - p->cycles);
    const uint64_t second = (p->AUDCTL & CTL_CLK15) ? p->slow_second_15 : p->slow_second_64;

    /* D38: a slow-joined high half whose low half's carry is still in its
     * three clocks (a short hold released right after the low borrow; the
     * carry lands under Init or after, timers_running()) is not re-anchored
     * from the hold, which counted that carry as taken: it borrows on the
     * carry if that is its last, else K laps after the low half's next
     * underflow.  Die: AUDCTL $10, AUDF 1/0, Init at 228, release at 229:
     * timer 2 at 236, then timer 1 / 2 at 289 / 292 every 56. */
    uint32_t carry_owed[4] = { 0, 0, 0, 0 };
    bool carry_in[4] = { false, false, false, false };
    for (int hi = 1; hi <= 2; ++hi) {
        const int lo = hi == 1 ? 0 : 3;
        if (join_carry_skew(p, hi) && p->timer_reload_delay[lo] && !p->timer_reload_delay[hi]) {
            carry_in[hi] = true;
            carry_owed[hi] = joined_remaining_ticks(p, hi) - 1u;
        }
    }

    for (int w = 0; w < 4; ++w) {
        if (timer_fast_clock(p, w) || carry_in[w])
            continue;
        uint32_t ticks = p->slow_hold_ticks[w];
        if (!ticks)
            ticks = slow_divisor_ticks(p, w);
        const uint32_t due = (ticks == 1 || !second) ? first + (ticks - 1) * period
                           : (uint32_t)(second - p->cycles) + (ticks - 2) * period;
        p->tcnt[w] = due + join_carry_skew(p, w);
    }
    for (int hi = 1; hi <= 2; ++hi) {
        if (!carry_in[hi] || !carry_owed[hi])
            continue;               /* its last: tcnt already runs to the carry */
        const int lo = hi == 1 ? 0 : 3;
        p->tcnt[hi] = joined_hi_deadline(p, lo, carry_owed[hi]);
        p->slow_hold_ticks[hi] = staged_reload_ticks(p, lo) + (carry_owed[hi] - 1u) * 256u;
    }
}

static AD_FORCEINLINE void slow_clocks_advance_phase(ad_pokey *p)
{
    if (!slow_clock_live(p))
        return;

    if (p->slow_next_64 && p->slow_next_64 <= p->cycles) {
        /* D36: a stray first pulse after a one-clock hold; the period
         * starts from the second */
        if (p->slow_second_64) {
            p->slow_next_64 = p->slow_second_64;
            p->slow_second_64 = 0;
        }
        if (p->slow_next_64 <= p->cycles) {
            uint64_t n = (p->cycles - p->slow_next_64) / DIV_64 + 1;
            p->slow_next_64 += n * DIV_64;
        }
    }
    if (p->slow_next_15 && p->slow_next_15 <= p->cycles) {
        if (p->slow_second_15) {
            p->slow_next_15 = p->slow_second_15;
            p->slow_second_15 = 0;
        }
        if (p->slow_next_15 <= p->cycles) {
            uint64_t n = (p->cycles - p->slow_next_15) / DIV_15 + 1;
            p->slow_next_15 += n * DIV_15;
        }
    }
}

/* D50: the write path's call.  Out of line so that advance_clock() keeps its
 * own inlined copy: measured on the RP2350, losing it costs about 22 cycles
 * on every POKEY clock. */
static AD_COLD void slow_clocks_catch_up(ad_pokey *p)
{
    slow_clocks_advance_phase(p);
}

/* Does timer w count this slice?  Always while the chip runs.  Held
 * (SKCTL init bits clear), the 15 kHz and 64 kHz clocks stop but the
 * 1.79 MHz one does not (clock_gen_core.v holds its two clock LFSRs on
 * Init; freq_control.v's carry for channels 1 and 3 is the fast-clock
 * enable OR the slow clock), so a channel on the fast clock - and the
 * joined partner it clocks - keeps counting. */
/* Which timers count this clock, bit w = timer w (0,1,2 = TIMR1/2/4, 3 =
 * the audio-only channel 3 slot).  Evaluated once per clock.
 *
 * Running (SKCTL init bits set): all four - except while the asynchronous
 * receive hold (D41, ss.rl2 = the die's reload34) keeps timers 3+4 (tcnt[2],
 * tcnt[3]) in reset, independent of AUDCTL's clock/join bits.  Altirra HRM
 * 5.6, "Asynchronous receive mode": "timers 3 and 4 are held in reset state
 * while POKEY is waiting for a start bit, allowing the timers to run only
 * once a start bit is detected."  The hold is entered on a receiver sample
 * and released by the line's falling edge or SKCTL bit 4 (serial_stages()).
 *
 * Held (init bits clear): the 15 kHz and 64 kHz clocks stop but the
 * 1.79 MHz one does not (clock_gen_core.v holds its two clock LFSRs on
 * Init; freq_control.v's carry for channels 1 and 3 is the fast-clock
 * enable OR the slow clock), so a channel on the fast clock - and the
 * joined partner it clocks - keeps counting. */
static uint8_t timers_running(const ad_pokey *p)
{
    /* D41: the hold is the die's reload34 (resyncSerClk through its "1" and
     * "2" stages, die/timers.c reload_build), not "async and not busy".  It
     * has no Init input, so it also holds a fast timer 4 under Init (F-B15). */
    if (slow_clock_live(p)) {           /* running, or Init's tail (D33) */
        if (p->ss.rl2)
            return 0x3;                 /* timers 3+4 held */
        return 0xF;
    }
    uint8_t m = 0;
    if (p->AUDCTL & CTL_CH1_HICLK) {
        m |= 0x1;
        if (p->AUDCTL & CTL_CH12_JOIN) m |= 0x2;
    }
    if (p->AUDCTL & CTL_CH3_HICLK) {
        m |= 0x8;
        if (p->AUDCTL & CTL_CH34_JOIN) m |= 0x4;
    }
    /* D32: a slow low half that borrowed before Init sends its Timer pulse
     * to the joined high half three clocks later all the same - the pass
     * gates and the counter gate have no Init input (die/timers.c) - so the
     * high half counts out that carry: Init at the low borrow + 0..3, die
     * IRQST bit 1 at borrow + 7 as when running. */
    if (join_carry_skew(p, 1) && p->timer_reload_delay[0] && !p->timer_reload_delay[1])
        m |= 0x2;
    if (join_carry_skew(p, 2) && p->timer_reload_delay[3] && !p->timer_reload_delay[2])
        m |= 0x4;
    if (p->ss.rl2)                      /* D41, F-B15: the hold outlives Init */
        m &= 0x3;
    return m;
}


/* Latch a fired IRQ into IRQST and tell the host, if either is wired up
 * to hear about it.  IRQST only ever gets bits ORed in here; a write to
 * IRQEN or SKREST is what clears them (see ad_pokey_write()). */
/* Cycles between a timer's borrow and its interrupt appearing in IRQST - the
 * underflow logic's pipeline stages.  See timer_irq_pending in c012294.h.
 *
 * [SILICON] 2026-09-20, D21: timer 1 on the 1.79 MHz clock, IRQST read on each
 * clock after STIMER.  AUDF1 = $80: high at 135, low at 136.  AUDF1 = $86:
 * high at 141, low at 142.  So STIMER to IRQST is AUDF + 8 - the AUDF + 4
 * fast period plus these four.  The measurement fixes the sum, not the split
 * between period and pipeline; the split is acid800's and Altirra's.  D22's
 * 64 kHz -> 1.79 MHz result (96 pulses owed -> IRQST at write + 100) is a
 * second reading of the same four. */
#define TIMER_IRQ_STAGE_DELAY 4

static void fire_irq(ad_pokey *p, uint8_t mask)
{
    /* A disabled interrupt's status bit is HELD reset - it is not merely
     * cleared once by the IRQEN write.  Altirra HRM 5.7: "With the exception
     * of bit 3, the status bit for a disabled interrupt is always locked to a
     * 1.  There is no interrupt queuing for a disabled interrupt - any
     * interrupts that would have triggered while an interrupt is disabled are
     * lost."  (IRQST reads active-low, so "locked to a 1" is this latch held
     * at 0.)  The IRQST register reference says the same: "Most bits in IRQST
     * are reset and stay low when the corresponding interrupt is cleared via
     * IRQEN."  atari800 7.1.2 pokey.c:631/642/653 gates each timer the same
     * way, testing POKEY_IRQEN at the moment the bit is asserted.
     *
     * This matters because a timer's borrow reaches IRQST four cycles later
     * (TIMER_IRQ_STAGE_DELAY).  Gating only at the borrow lets an in-flight
     * interrupt land in IRQST after IRQEN has already disabled it, so IRQST
     * comes back set a few cycles after the write that cleared it.  That is
     * exactly what acid800 pokey_addrmirror measures, and whether it hit
     * depended on where the write happened to fall in the timer period.
     * Bit 3 (SEROC) is the documented exception, but it is never latched here
     * at all - ad_pokey_read() derives it live from sdo_idle(). */
    /* Do not apply the CPU interrupt-entry latency to the IRQST latch.
     * HRM 5.7's enable-delay example says "the IRQ handler would trigger";
     * acid800 distinguishes IRQST timing from the CPU's later IRQ entry.
     * pokey_timertiming enables at STIMER+42 and requires the +44 latch to
     * survive (AUDF1=8, two-tone, late AUDF write at +31). A four-cycle gate
     * here loses that event even though the AUDF reload correctly missed the
     * write. CPU recognition latency belongs to the host's sync_irq_line(). */
    mask &= (uint8_t)(p->IRQEN | IRQ_SEROC);
    if (!mask)
        return;

    p->IRQST |= mask;
    if (p->host && p->host->raise_irq)
        p->host->raise_irq(p->host->ctx, mask);
    notify_irq_pin(p);
}

/* D39: clocks after any serial event until every die stage is at rest
 * (the longest chain, sample clock to IRQ latch, is under 16). */
#define SER_SETTLE 16
/* The serial port and SKSTAT, defined in their own section below. */
static bool    sdo_idle(const ad_pokey *p);
static bool    sdo_line(const ad_pokey *p);
static uint8_t skstat_read(const ad_pokey *p);
static void    serial_step(ad_pokey *p, const uint32_t *borrows, uint8_t timer_completed);
static void    ser_stages_reset(ad_pokey *p);

/* Reload timer w.  Fast timers restart a machine-cycle countdown.  Slow
 * timers reload their counter too, but the shared 64/15KHz clock phase is
 * independent of this write (Altirra HRM 5.3, STIMER): align the resulting
 * underflow to the next source-clock pulse instead of starting DIV_64/DIV_15
 * from the write cycle. */
static void rearm_timer(ad_pokey *p, int w)
{
    p->timer_reload_delay[w] = 3;
    p->pipe_counts[w] = 0;
    if (timer_fast_clock(p, w)) {
        p->tcnt[w] = p->divisor[timer_channel(w)];
        return;
    }

    const uint32_t ticks = slow_divisor_ticks(p, w);
    p->slow_hold_ticks[w] = ticks;

    if (!slow_clock_live(p)) {
        /* The source clock is frozen in init.  Keep a conventional raw value
         * for diagnostics; slow_clocks_leave_init() will re-anchor it. */
        p->tcnt[w] = p->divisor[timer_channel(w)];
        return;
    }

    p->tcnt[w] = slow_pulse_at(p, ticks) + join_carry_skew(p, w);   /* D38 */
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

void ad_pokey_reset(ad_pokey *p)
{
    for (int i = 0; i < 4; ++i) {
        p->AUDF[i] = p->AUDC[i] = 0;
        p->out[i] = 0;
    }
    p->AUDCTL = 0;
    p->base_mult = DIV_64;
    /* The divisors follow the cleared registers: AUDF 0 on the 64 kHz clock
     * is a one-pulse period (28 clocks), which is what the counters start
     * from below.  Seeding them with the whole base clock instead only
     * worked while an AUDCTL write re-armed every timer. */
    recompute_all(p);
    p->p4 = p->p5 = 0;
    p->SKCTL = 0;
    /* Pots: the dump latch is left set, so ALLPOT reads $00 and the dump
     * transistors are on until the first POTGO (D25); the counter and the
     * registers start from 0.  pot_pins_src and pot_lines are host wiring. */
    p->pot_counter = p->pot_counter_prev = 0;
    p->pot_stepped = false;
    p->pot_preset_line = 0;
    p->pot_strobe = p->pot_go_latch = p->pot_tick_prev = p->pot_hsync_tail = false;
    p->pot_dump_latch = true;
    p->pot_pins = 0;
    p->pot_load = 0;
    memset(p->POT, 0, sizeof p->POT);
    p->pot_tick_due = false;
    if (!p->pot_dump_level) {       /* latch set, fast scan off: dump on */
        p->pot_dump_level = 1;
        if (p->io && p->io->pot_dump) p->io->pot_dump(p->io->ctx, 1, p->cycles);
    }
    p->rng_enabled = 0;
    p->rng_init_prev = 1;   /* reset leaves the chip held, so Init is asserted */
    p->rng_sel9_prev = 0;   /* AUDCTL is 0 after reset */
    chain_reset(&p->rng);
    /* Each timer starts a full period away - one source pulse, from the
     * cleared registers above - and the held chip remembers that count
     * for the release. */
    p->slow_next_64 = 0;
    p->slow_next_15 = 0;
    p->slow_init_tail = 0;
    p->audctl_sel_old = 0;
    p->audctl_wr_cycle = p->cycles;
    clk_rest(&p->clk_entry);          /* D36: held since power-up: at rest */
    clk_rest(&p->clk_rel);
    p->clk_entry_cycle = p->clk_rel_cycle = p->cycles;
    p->slow_second_64 = p->slow_second_15 = 0;
    for (int i = 0; i < 4; ++i) {
        p->timer_reload_delay[i] = 0;
        p->pipe_counts[i] = 0;
        p->tcnt[i] = p->divisor[timer_channel(i)];
        p->slow_hold_ticks[i] = (p->tcnt[i] + DIV_64 - 1) / DIV_64;
        if (!p->slow_hold_ticks[i]) p->slow_hold_ticks[i] = 1;
    }
    p->IRQEN = p->IRQST = 0;
    p->timer_irq_pending = 0;
    memset(p->timer_irq_delay, 0, sizeof p->timer_irq_delay);
    p->tt_pulse[0] = p->tt_pulse[1] = p->tt_held[0] = p->tt_held[1] = 0;
    p->tt_busy = 0;
    p->irq_raise_due = 0;
    p->kbd_scan_due = 0;
    p->sdo_idle_level = true;
    p->KBCODE = 0;
    p->kb_down = p->kb_shift = false;
    p->kbd_code = p->kbd_state = p->kbd_latch = 0;
    p->kbd_ctrl = p->kbd_break = false;
    /* key_kr1/key_kr2/key_lines are host wiring, untouched by reset */
    p->SERIN = p->SEROUT = 0;
    p->sdo_pending = p->sdo_busy = false;
    p->sdo_byte = 0; p->sdo_left = 0;
    p->sdi_busy = false;
    p->sdi_left = 0;
    /* The SID and BCLK pads belong to whoever drives them: a host that took
     * the line (sdi_host_line) or BCLK (ss.ext_driven, external_clock) goes on
     * driving it through a chip reset.  Only the byte source is the chip
     * model's, and it is abandoned. */
    if (!p->sdi_host_line) p->sdi_line_in = 1;   /* the line idles at mark */
    p->sdi_src_busy = false;
    p->sdi_src_byte = 0; p->sdi_src_left = 0;
    p->st_latch = 0;
    p->serial_output_delay = 0;
    ser_stages_reset(p);        /* D39-D41 */
    p->clock_out_phase = (uint8_t)!p->ss.selr;  /* the stages' rest value */
    p->cassette_level = 0;      /* D42, F-B10: node n2, forced to 0 while bit 3 is clear */
    audio_queue_clear(p);
    p->highpass_latch[0] = p->highpass_latch[1] = 1;
    memset(p->highpass_delay, 0, sizeof p->highpass_delay);
    p->audio_pipe = 0;
    p->audio_reset_delay = 0;
    p->stimer_last = 0;
    p->stimer_seen = false;
    p->noise4_history = p->noise5_history = p->noise917_history = 0;
    build_tables();
    audio_level_refresh(p);
    p->sod_m = (uint8_t)sdo_line(p);
    notify_pins(p);
    notify_clocks(p, false);
    /* p->cycles, p->pot_pins_src/pot_lines, p->host and the driven SID / BCLK
     * levels are this port's stand-ins for host-owned state (the machine clock,
     * the pins, the callback wiring) - a chip reset doesn't touch any of them, same as
     * Pokey::reset() never touches its host. */
}

void ad_pokey_init(ad_pokey *p, uint32_t clock_hz, uint32_t sample_rate)
{
    memset(p, 0, sizeof *p);
    p->base_clock = clock_hz ? clock_hz : 1;
    p->sys_freq = sample_rate ? sample_rate : 1;
    p->quiet_skip = true;
    p->pot_pins_src = 0xFF;   /* no mask set: every line still counting */
    build_tables();
    p->dac_table = g_dac_curve;
    /* The measured DAC is the chip; 20 Hz DC removal at unity gain is the
     * default playback stage (ad_pokey_set_measured_audio() changes it). */
    audio_playback_config(p, 20.0, 1.0);
    ad_pokey_reset(p);
}

void ad_pokey_set_quiet_skip(ad_pokey *p, bool enabled)
{
    p->quiet_skip = enabled;
}

/* ------------------------------------------------------------------ */
/* Pot scanner                                                         */
/* ------------------------------------------------------------------ */
/* The chip's own pot block, stage for stage from PokeyReSchem p.4 (cells
 * on p.7), with Nick Mikstas's POT_core.v as a guide to the logic; the
 * schematic wins where they differ.  tests/test_pot_oracle.c transcribes
 * the page phase by phase and holds this function to it clock for clock;
 * the crops are rendered by tools/render_schematic.py into obj/schem.  A
 * "1" stage passes on phase 1, a "2" stage on phase 2; a "2"/"1" pair is
 * one clock (D3).
 *
 * POTGO (p4_1250_1040_200dpi.png, p4_1000_700_100dpi.png): the write
 * strobe AddrBw, high in phase 1 of the clock after the write (D28), sets a
 * static RS pair and wins over its reset while high; one "1" inverter gives
 * potPreset, which presets the counter; potPreset then runs through two
 * "2"/"1" pairs (up the right column, down the left) to delay2, which resets
 * the RS pair and clears the dump latch.  So delay2 on a clock is potPreset
 * two clocks ago: a lone write presets on w+1 and w+2, and delay2 is up on
 * w+3 and w+4. */
#define POT_TERMINAL_COUNT 228   /* count complete: Cell 23 Q = $1B */

void ad_pokey_set_allpot(ad_pokey *p, uint8_t v)
{
    p->pot_pins_src = v;
}

void ad_pokey_set_pot_lines(ad_pokey *p, uint8_t (*fn)(void *ctx, uint64_t cycle), void *ctx)
{
    p->pot_lines = fn;
    p->pot_lines_ctx = ctx;
    p->pot_lines_stable = false;    /* a promise about the previous reader */
}

void ad_pokey_set_pot_lines_stable(ad_pokey *p, bool stable)
{
    p->pot_lines_stable = stable;
}

bool ad_pokey_pot_dump_on(const ad_pokey *p)
{
    return p->pot_dump_level != 0;
}

uint8_t ad_pokey_pot_count(const ad_pokey *p)
{
    return p->pot_counter;
}

bool ad_pokey_pot_scan_active(const ad_pokey *p)
{
    return !p->pot_dump_latch;
}

/* One clock of the pot block, in the timing half (advance_clock()).  The
 * values a stage reads are the ones the previous clock left, as on the
 * die; the comments name the stage.
 *
 *   Load lines: Ld = NOR "1"(Cell 26 /Q, dump latch) (p4_1000_700_100dpi
 *     .png).  Cell 26 (p7_2150_700_200dpi.png) takes the pad on phase 2,
 *     so this clock's lines are last clock's pins and last clock's latch.
 *     ALLPOT reads them (Cell 8's RdK path, p4_250_320_200dpi.png).
 *   Dump output: NOR "2"(Skctls_2, "1"-inverted latch) (p4_260_1320
 *     _150dpi.png): last clock's latch, this clock's SKCTL bit.
 *   Counter: eight Cell 23 stages (p4_1070_310_200dpi.png, p7_2150_640
 *     _150dpi.png).  potPreset enters each stage's NOR "2" through an X:
 *     directly, asynchronously (D52).  Under preset the count is 0.  When it
 *     falls in phase 1, the NOR takes the sample its coupler still holds, so
 *     a carry that was up on the last preset clock makes the count 1 at once;
 *     that clock's own step follows in phase 2.  The count steps if bit 0's
 *     carry is up, which is nPotClk = NOR "2"(~keybClk, Skctls_2) registered
 *     last clock (p4_1380_220_200dpi.png): every clock in fast mode, in slow
 *     mode the clock after HSYNC, which is the clock of the audClock pulse
 *     the timers count (audClock is HSYNC through one more "2"/"1" pair).
 *   Dump latch: NOR "1"(count complete, latch) into NOR "2"(delay2, NOR
 *     "1"): set by the count as phase 1 left it (228) unless delay2 clears it.
 *   Registers: Cell 1 latches are transparent while Ld, D = the count, so
 *     a loading POTn ends the clock holding this clock's count.
 *   Pins: Cell 26 latches the pad for the next clock's load lines; only
 *     needed while the latch is clear, so the reader is only called then
 *     (the result could not reach a load line otherwise). */
static void pot_clock(ad_pokey *p)
{
    const bool fast = (p->SKCTL & SK_FASTPOT) != 0;
    const bool delay2 = (p->pot_preset_line & 2u) != 0;
    const bool was_preset = (p->pot_preset_line & 1u) != 0;
    /* Phase 1: AddrBw wins over delay2.  Phase 2: AddrBw is low, delay2 resets. */
    if (p->pot_strobe) p->pot_go_latch = true;
    else if (delay2) p->pot_go_latch = false;
    p->pot_strobe = false;
    const bool preset = p->pot_go_latch;
    if (delay2) p->pot_go_latch = false;
    p->pot_preset_line = (uint8_t)(((p->pot_preset_line << 1) | (preset ? 1u : 0u)) & 3u);

    const uint8_t load = p->pot_dump_latch ? 0 : p->pot_pins;
    const uint8_t dump = (uint8_t)(p->pot_dump_latch && !fast);
    const bool tick = p->pot_tick_due;

    /* The count as phase 1 leaves it (P through the X), then phase 2's step. */
    uint8_t count = p->pot_counter;
    if (preset) count = 0;
    else if (was_preset) count = p->pot_tick_prev ? 1u : 0u;
    const bool complete = count == POT_TERMINAL_COUNT;

    p->pot_counter_prev = count;
    p->pot_stepped = tick && !preset;
    p->pot_counter = (uint8_t)(count + (p->pot_stepped ? 1u : 0u));
    p->pot_tick_prev = tick;

    p->pot_dump_latch = !delay2 && (complete || p->pot_dump_latch);

    for (int i = 0; i < 8; ++i)
        if (load & (1u << i)) p->POT[i] = p->pot_counter;
    p->pot_load = load;

    /* nPotClk samples keybClk = NOT HSYNC, high on the clock before the
     * audClock pulse in slow_next_15. */
    p->pot_tick_due = fast || p->pot_hsync_tail ||
                      (p->rng_enabled && p->slow_next_15 == p->cycles + 1u);
    p->pot_hsync_tail = false;

    if (!p->pot_dump_latch)
        p->pot_pins = p->pot_lines ? p->pot_lines(p->pot_lines_ctx, p->cycles) : p->pot_pins_src;

    if (dump != p->pot_dump_level) {
        p->pot_dump_level = dump;
        if (p->io && p->io->pot_dump) p->io->pot_dump(p->io->ctx, dump, p->cycles);
    }
}

void ad_pokey_set_host(ad_pokey *p, const ad_pokey_host *h)
{
    p->host = h;
}

void ad_pokey_set_key_matrix(ad_pokey *p, uint64_t kr1, uint64_t kr2)
{
    p->key_kr1 = kr1;
    p->key_kr2 = kr2;
}

void ad_pokey_set_key_lines(ad_pokey *p, int (*fn)(void *ctx, uint8_t code), void *ctx)
{
    p->key_lines = fn;
    p->key_lines_ctx = ctx;
}

/* One 15 kHz keyboard scan tick (KEY_core.v; Altirra pokey.cpp's
 * kATPokeyEventKeyboardScan, whose comment documents the state machine:
 *   0 waiting for key:     down -> 1, load compare latch
 *   1 waiting for bounce:  down & same -> 2 (take the code); down & other
 *                          -> 0; up & same -> 0
 *   2 waiting for release: up & same -> 3
 *   3 release debounce:    down & same -> 2; up & same -> 0
 * "same" is always true with debounce (SKCTL bit 0) off.  Key-down in
 * SKSTAT reads active in states 2 and 3.  CTRL and SHIFT are latched
 * from KR2 when the counter passes $00 and $10; BREAK raises its IRQ on
 * KR2 going active at $30.)  With SKCTL bit 1 clear the counter and the
 * state machine are held reset (KEY_core.v's ~SKCTLS[1] resets). */
/* KEY_core.v cell2p/cell3/cell6 reset from SKCTL bit 1 on the
 * master clock, independently of the (possibly stopped) scan clock, so
 * the clear happens the moment bit 1 is written low (ad_pokey_write's
 * W_SKCTL case), not on the next 15 kHz pulse.  KBCODE and pending IRQs
 * are separate latches and survive this reset.  AltirraSDL
 * src/ATAudio/source/pokey.cpp, SKCTL keyboard-disable branch, also
 * clears key-down and the scanner while preserving Shift status. */
static void keyboard_scan_disable(ad_pokey *p)
{
    p->kbd_code = 0;
    p->kbd_state = 0;
    p->kb_down = false;
}

static void keyboard_scan_step(ad_pokey *p)
{
    if (!(p->SKCTL & SK_KEYSCAN)) {
        p->kbd_code = 0;
        p->kbd_state = 0;
        return;
    }
    const uint8_t kc = p->kbd_code;
    p->kbd_code = (uint8_t)((kc + 1) & 0x3F);

    int lines;
    if (p->key_lines) lines = p->key_lines(p->key_lines_ctx, kc);
    else lines = (int)((p->key_kr1 >> kc) & 1u) | (int)((p->key_kr2 >> kc) & 1u) << 1;
    const bool kr1 = (lines & 1) != 0, kr2 = (lines & 2) != 0;

    switch (kc) {
    case 0x00: p->kbd_ctrl = kr2; break;
    case 0x10: p->kb_shift = kr2; break;
    case 0x30:
        if (kr2 && !p->kbd_break) fire_irq(p, IRQ_BREAK);
        p->kbd_break = kr2;
        break;
    default: break;
    }

    const bool same = kc == p->kbd_latch || !(p->SKCTL & SK_DEBOUNCE);
    switch (p->kbd_state) {
    case 0:
        if (kr1) { p->kbd_latch = kc; p->kbd_state = 1; }
        break;
    case 1:
        if (kr1) {
            if (same) {
                p->kbd_state = 2;
                if (p->IRQST & IRQ_KEYBD) p->st_latch |= ST_KBERR;
                /* D54: the keycode latch loads from the compare latch (schematic
                 * p3, Cell 4 Q to Cell 1 D; datasheet sheets 11 and 14).  With
                 * debounce off that is the first sighting, not this scan's code. */
                p->KBCODE = (uint8_t)(p->kbd_latch | (p->kb_shift ? 0x40 : 0) | (p->kbd_ctrl ? 0x80 : 0));
                p->kb_down = true;
                fire_irq(p, IRQ_KEYBD);
            } else {
                p->kbd_state = 0;
            }
        } else if (same) {
            p->kbd_state = 0;
        }
        break;
    case 2:
        if (same && !kr1) p->kbd_state = 3;
        break;
    default:
        if (same) {
            if (kr1) p->kbd_state = 2;
            else { p->kb_down = false; p->kbd_state = 0; }
        }
        break;
    }
}

/* D43: what the IRQ line wants now, from the registers.  The pad follows it
 * one stage later (die/irq.c: nIrqst "1", the line, inverter "2" onto the
 * open-drain gate): an IRQEN write latched in phase 2 of cycle W reaches the
 * pad in phase 2 of W + 1.  Real-chip anchor: inttest capture, IRQEN $00 in
 * cycle 195, pin rises in 196 (tests/test_die_inttest_capture.c). */
static inline uint8_t irq_line_wanted(const ad_pokey *p)
{
    uint8_t pending = p->IRQST & (uint8_t)~IRQ_SEROC;
    if (!p->sdo_busy) pending |= IRQ_SEROC;
    return (pending & p->IRQEN) != 0;
}

/* The pad, as of the last clock.  IRQST reads do not go through this. */
bool ad_pokey_irq_asserted(const ad_pokey *p)
{
    return p->irq_level != 0;
}

/* D42: node Z, the SOD pad's source (die/serial.c, CROP_SODZ): the two-tone
 * node w = NOT n2 with SKCTL bit 3 set (F-B10: the tone starts at mark), else
 * the data level m.  The pad is "1"(Z), so it shows Z one clock later (F-B13). */
static inline uint8_t sod_z(const ad_pokey *p)
{
    return (p->SKCTL & SK_TWOTONE) ? (uint8_t)!p->cassette_level : p->sod_m;
}

/* The compare runs every clock, the change rarely: the change stays out of line. */
static AD_COLD void irq_pin_moved(ad_pokey *p, uint8_t irq)
{
    p->irq_level = irq;
    if (p->io && p->io->irq_line) p->io->irq_line(p->io->ctx, irq, p->cycles);
}

static AD_COLD void sod_pin_moved(ad_pokey *p, uint8_t level)
{
    p->serial_level = level;
    if (p->io && p->io->serial_output) p->io->serial_output(p->io->ctx, level, p->cycles);
}

static inline void notify_irq_pin(ad_pokey *p)
{
    const uint8_t irq = irq_line_wanted(p);
    if (irq != p->irq_level)
        irq_pin_moved(p, irq);
}

static inline void notify_sod_pin(ad_pokey *p, uint8_t level)
{
    if (level != p->serial_level)
        sod_pin_moved(p, level);
}

/* Both pads at once: only for a chip reset (no clock passes). */
static void notify_pins(ad_pokey *p)
{
    notify_irq_pin(p);
    notify_sod_pin(p, sod_z(p));
}

void ad_pokey_set_io(ad_pokey *p, const ad_pokey_io *io)
{
    p->io = io;
    if (io && io->irq_line) io->irq_line(io->ctx, p->irq_level, p->cycles);
    if (io && io->serial_output) io->serial_output(io->ctx, p->serial_level, p->cycles);
    if (io && io->pot_dump) io->pot_dump(io->ctx, p->pot_dump_level, p->cycles);
}

/* The BCLK pin as the input chain sees it: the host's level once it has driven
 * the pin, before that the pull-up (die/serial.c rest_preset: BCLK high). */
static inline uint8_t bclk_pad(const ad_pokey *p)
{
    return p->ss.ext_driven ? p->external_clock : 1;
}

static void notify_clocks(ad_pokey *p, bool force)
{
    const uint8_t driven = (p->SKCTL & 0x30) == 0x20;
    /* The pads as the die has them.  OCLK is pulled down by r in every select,
     * so it follows even an external BCLK through the mux and its stages.  BCLK
     * is a wired AND of the host's level and the chip's pull-down. */
    const uint8_t out = p->clock_out_phase;
    const uint8_t bi = (uint8_t)(bclk_pad(p) & !p->ss.bg);
    if (force || out != p->clock_out_level) {
        p->clock_out_level = out;
        if (p->clocks && p->clocks->output)
            p->clocks->output(p->clocks->ctx, out, p->cycles);
    }
    if (force || bi != p->clock_bi_level || driven != p->clock_bi_driven) {
        p->clock_bi_level = bi;
        p->clock_bi_driven = driven;
        if (p->clocks && p->clocks->bidirectional)
            p->clocks->bidirectional(p->clocks->ctx, bi, driven, p->cycles);
    }
}

void ad_pokey_set_clocks(ad_pokey *p, const ad_pokey_clocks *clocks)
{
    p->clocks = clocks;
    notify_clocks(p, true);
}

/* The audio integrator's two half clocks of one machine clock.  The level
 * only moves when a high-pass delay retires between the halves, so with
 * none pending both halves integrate in one call (same spans, same sample
 * boundaries, same sums as two calls of one half each). */
static inline void audio_clock_integrate(ad_pokey *p)
{
    if (p->highpass_delay[0] | p->highpass_delay[1]) {
        cycle_audio_sample(p);
        cycle_audio_sample(p);
    } else {
        cycle_audio_integrate(p, p->audio_level, 2);
    }
}

/* One clock of the RANDOM chain.  The chain sees Init one clock late:
 * SKCTL's register and the chain both move on the same edge, so the edge
 * on which a write lands still uses the pre-write Init; only the following
 * clock sees the new value.  See rng_init_prev in c012294.h for the
 * measured datapoint this is pinned to ($1F four clocks after leaving
 * init).
 *
 * [SILICON] 2026-09-20, D21.  Both lags, and the chain's behaviour under
 * Init, were read off real chips clock by clock:
 *   - Init: after SKCTL=7 / 18 clocks / SKCTL=0 / 10 clocks / SKCTL=7, thirty-
 *     two RANDOM reads 25 clocks apart on two chips equal this model byte for
 *     byte, repeatably across power cycles.  The same model started from a
 *     FULL Init hold does not match, so ten clocks of Init do not clear the
 *     chain - zeros walk in one a clock, as chain_step() has it.
 *   - the ramp: SKCTL=0 written to a running chip, RANDOM read on each clock
 *     4..19 after it, two prior states, both chips: $FE on clock 8 and $FF
 *     from clock 9, as here.  An Init-hold sweep of 4..19 clocks matches too.
 *     (Warlords' POKEY PROTECT reads at clock 8 and needs $FF; the chip does
 *     not give it, so that game's pass comes from its board, not from here.)
 *   - the 9-bit select: AUDCTL bit 7 flipped on a running chip, RANDOM read
 *     on each clock 4..19 after the write beside a no-flip control, at five
 *     flip phases.  The chip matches the select applied ONE CLOCK LATE and
 *     does not match the same model with the select applied immediately; the
 *     new source appears one bit per clock, not as a jump to the other
 *     sequence.  rng_sel9_prev was inferred before this (D15); it is now
 *     measured. */
static inline void chain_clock(ad_pokey *p)
{
    chain_step(&p->rng, p->rng_init_prev != 0, p->rng_sel9_prev != 0);
    poly45_step(p, p->rng_init_prev != 0);
    p->rng_init_prev = (uint8_t)!p->rng_enabled;
    p->rng_sel9_prev = (uint8_t)((p->AUDCTL & CTL_POLY9) != 0);
}

#ifdef AD_PROBE
/* Test hook: every clock the full core steps, with that clock's borrow
 * mask (bit w = timer w), or a quiet span of n clocks with no borrows.
 * tests/test_split_audio.c records these from one instance and replays
 * them into ad_pokey_audio_clock()/ad_pokey_audio_quiet() on another. */
void (*ad_pokey_probe_trace)(void *ctx, uint8_t borrows, uint32_t nclocks) = NULL;
void *ad_pokey_probe_trace_ctx = NULL;
#define TRACE(mask, n) do { if (ad_pokey_probe_trace) ad_pokey_probe_trace(ad_pokey_probe_trace_ctx, (mask), (n)); } while (0)
#else
#define TRACE(mask, n) do { } while (0)
#endif

/* D35: a timer in its borrow pipeline still has a live counter: it keeps
 * counting until a load comes - which a joined low half that wraps never
 * gets - on whatever clock is selected this clock; on the clock after an
 * AUDCTL write that is still the old 15/64 kHz select (D34).  Only a low
 * half can wrap.  A slow one whose pair is unjoined, with no AUDCTL write in
 * the last four clocks, will load: and on a select that stable no pulse can
 * fall in its three clocks, so its count (0) needs no clock-by-clock tally. */
static inline void pipe_count(ad_pokey *p, uint8_t in_pipe)
{
    const bool recent = p->cycles <= p->audctl_wr_cycle + 4;
    for (int i = 0; i < 2; ++i) {
        const int w = i ? 3 : 0;
        if (!(in_pipe & (1u << w)))
            continue;
        if (p->AUDCTL & (i ? CTL_CH3_HICLK : CTL_CH1_HICLK)) {
            ++p->pipe_counts[w];
            continue;
        }
        if (!recent && !(p->AUDCTL & (i ? CTL_CH34_JOIN : CTL_CH12_JOIN)))
            continue;
        const uint8_t sel = (p->cycles == p->audctl_wr_cycle + 1)
                          ? p->audctl_sel_old : (uint8_t)(p->AUDCTL & CTL_CLK15);
        if (slow_clock_live(p) && (sel ? p->slow_next_15 : p->slow_next_64) == p->cycles)
            ++p->pipe_counts[w];
    }
}

/* D42, F-B2: the two-tone decision.  The die's gate (die/serial.c, CROP_TTCLK)
 * is ck = NOR "2"(AND(Timer1, m), Timer2) with resyncTwoTones = NOR(ck, NOT
 * Skctls_3); that output is sampled by the reload chain's "1" in phase 1 after
 * the Timer pulse (borrow B + 3, phase 2).  So SKCTL bit 3 and the data level
 * count as they stand at the end of B + 3, a write on B + 3 included (the die's
 * answer at that cycle, marked a race in D42).  This runs at the start of the
 * clock after, B + 4.
 *
 * A resync's reload12 reaches the borrow NOR in phase 2 of B + 4, which is the
 * u of a core borrow at B + 2, so timers 1 and 2 make no pulse from B + 2 on:
 * a borrow already taken at B + 2 or B + 3 is withdrawn here (its IRQ and
 * audio are still in their pipelines).  The load lands at B + 5, as Ld takes
 * reload12 one phase later. */
static AD_COLD void twotone_decide(ad_pokey *p)
{
    const uint8_t t1 = p->tt_pulse[0] & 8u, t2 = p->tt_pulse[1] & 8u;
    if (!(t1 | t2) || !(p->SKCTL & SK_TWOTONE) || !(t2 || p->sod_m))
        return;
    p->cassette_level ^= 1;       /* F-B11: F, f1 "1", n2 "2", w at B + 4 */
    for (int w = 0; w < 2; ++w) {
        const uint8_t bit = timer_irq_bit(w);
        for (int age = 0; age < 2; ++age) {
            if (!(p->tt_pulse[w] & (1u << age)))
                continue;
            p->tt_pulse[w] &= (uint8_t)~(1u << age);
            if ((p->timer_irq_pending & bit) && p->timer_irq_delay[w] == TIMER_IRQ_STAGE_DELAY - age) {
                p->timer_irq_pending &= (uint8_t)~bit;
                p->timer_irq_delay[w] = 0;
            }
            p->audio_pipe &= ~((uint32_t)(1u << w) << (4 * age));
            p->timer_reload_delay[w] = 0;
        }
        /* A STIMER reload already further off is kept (W = B + 3: W + 3). */
        const uint8_t d = p->timer_reload_delay[w];
        rearm_timer(p, w);
        p->timer_reload_delay[w] = d > 2 ? d : 2;
        p->tt_held[w] = 0;
    }
}

/* D42: SKCTL bit 3 changed.  The gate only looks at a pulse when it reaches
 * the Timer node, B + 3, so a chip out of two-tone need not keep the pulse line
 * on every clock: the line is the timer 1/2 IRQ pipeline (one borrow in flight
 * per timer, the minimum period is four clocks, every withdrawal clears both;
 * delay 4 at the borrow's own clock = age 0, delay 1 = age 3). */
static AD_COLD void twotone_rebuild(ad_pokey *p)
{
    p->tt_busy = 0;
    for (int w = 0; w < 2; ++w) {
        p->tt_pulse[w] = 0;
        if ((p->SKCTL & SK_TWOTONE) && (p->timer_irq_pending & timer_irq_bit(w))) {
            p->tt_pulse[w] = (uint8_t)(1u << (TIMER_IRQ_STAGE_DELAY - p->timer_irq_delay[w]));
            p->tt_busy = 1;
        }
    }
}

/* D42: a resync is expected for a pulse at B + 2 or B + 3 of its way to the
 * decision: hold timers 1 and 2 (they would be withdrawn) on what is known
 * now.  A write or a data edge can still change the answer. */
static inline bool twotone_hold(const ad_pokey *p)
{
    if (!(p->SKCTL & SK_TWOTONE)) return false;
    return (p->tt_pulse[1] & 6u) || ((p->tt_pulse[0] & 6u) && p->sod_m);
}

/* D42: the expected resync did not come (SKCTL bit 3 cleared, or the data
 * went to space, on B + 2 or B + 3).  The held clocks are counted now; a
 * borrow that falls in them takes its pipelines at the age it would have. */
static AD_COLD void twotone_release(ad_pokey *p)
{
    for (int w = 0; w < 2; ++w) {
        for (int a = p->tt_held[w] - 1; a >= 0; --a) {
            if (p->tcnt[w] > 1) {
                --p->tcnt[w];
                continue;
            }
            const int age = a > 2 ? 2 : a;
            p->tcnt[w] = p->divisor[timer_channel(w)];
            p->timer_reload_delay[w] = (uint8_t)(3 - age);
            p->pipe_counts[w] = (uint8_t)((w == 0 && timer_fast_clock(p, 0)) ? age : 0);
            p->timer_irq_pending |= timer_irq_bit(w);
            p->timer_irq_delay[w] = (uint8_t)(TIMER_IRQ_STAGE_DELAY - age);
            p->tt_pulse[w] |= (uint8_t)(1u << age);
            p->audio_pipe |= (uint32_t)(1u << w) << (4 * age);
            break;
        }
        p->tt_held[w] = 0;
    }
}

/* D42 (D35's parked item): a low half's borrow withdrawn by a pair reset never
 * forms its Timer pulse on the die, so it clocks neither the channel flip-flop
 * (ch1 / ch3, and through ch3 the ch1 high-pass) nor the two-tone gate.  All
 * of those are still in their pipelines: audio_pipe, highpass_delay and
 * tt_pulse hold it at age 2 - delay (-1 = made on this clock). */
static AD_COLD void withdraw_low_borrow(ad_pokey *p, int w, uint32_t *borrows)
{
    const int age = 2 - (int)p->timer_reload_delay[w];
    if (age < 0) {
        borrows[w] = 0;
        return;
    }
    const uint32_t bit = (uint32_t)(1u << w) << (4 * age);
    if (w == 3 && (p->audio_pipe & bit))
        p->highpass_delay[0] = 0;
    p->audio_pipe &= ~bit;
    if (w == 0)
        p->tt_pulse[0] &= (uint8_t)~(1u << age);
}

/* One machine clock. The RANDOM chain clocks every
 * cycle, held or not (what it takes in differs); the four hardware
 * timers count while the chip runs, and while held only on the fast
 * clock (timers_running()).  See c012294.h's time-model note for who calls
 * this and with what. */
static uint8_t advance_clock(ad_pokey *p, bool with_audio)
{
    const uint32_t cycles = 1;
    /* D42: the SOD pad is "1"(Z): this clock it shows Z as the last one left
     * it, that clock's write included (F-B13, H1). */
    /* D42, F-B13: Cell 16 -> dn "1" -> m "2": this clock's m is Cell 16 and
     * Skctls_7 as the last clock left them, so the pad is Cell 16 + 2.
     * With no serial clock selected, no two-tone and every serial stage at
     * rest (ss.settle runs out long after the last SKCTL / SEROUT / pin
     * event), m and the pad have caught up and cannot move: skip them. */
    const bool sod_live = p->ss.settle || (p->SKCTL & (SK_TWOTONE | 0x70));
    const uint8_t sod_pad = sod_live ? sod_z(p) : 0;
    const uint8_t sod_m_next = sod_live ? (uint8_t)sdo_line(p) : 0;
    if (with_audio) audio_clock_integrate(p);
    p->cycles += cycles;
    chain_clock(p);

    /* D42: before the IRQ pipeline steps, so ages count from the last clock.
     * All three are no-ops with no pulse on its way; tt_busy is 0 whenever
     * SKCTL bit 3 is clear. */
    bool tt_hold = false;
    if (p->tt_busy) {
        twotone_decide(p);
        tt_hold = twotone_hold(p);
        if (!tt_hold && (p->tt_held[0] | p->tt_held[1]))
            twotone_release(p);
    }

    /* Retire each timer's IRQ before admitting this clock's new borrows.
     * A later timer event cannot postpone an earlier timer's deadline. */
    uint8_t due = 0;
    for (int w = 0; w < 3; ++w) {
        const uint8_t bit = timer_irq_bit(w);
        if ((p->timer_irq_pending & bit) && --p->timer_irq_delay[w] == 0) {
            p->timer_irq_pending &= (uint8_t)~bit;
            due |= bit;
        }
    }
    if (due) fire_irq(p, due);

    uint32_t borrows[4] = { 0, 0, 0, 0 };
    uint8_t reload_due = 0, in_pipe = 0;
    const uint8_t running = timers_running(p);
    for (int w = 0; w < 4; ++w) {
        if (p->timer_reload_delay[w] && --p->timer_reload_delay[w] == 0)
            reload_due |= timer_irq_bit(w);
        if (!(running & (1u << w))) {
            /* Held for async receive (see timers_running()): pin tcnt[2] at a
             * full period every clock it is held, rather than merely
             * freezing wherever it happened to be, so the release (D41,
             * reload34 falling in serial_stages()) always begins a fresh
             * period.  Confirmed against
             * acid800 pokey_asyncrecv's timer 3+4 skip-cycles check: a
             * ~two-line async hold started right after one expiry pushes
             * the next one out by a full extra period (four lines), not
             * by the two lines actually held, which only "held in reset
             * state" (not "paused at its current count") explains. */
            if ((w == 2 || w == 3) && p->ss.rl2)   /* D41: the die's reload34 */
                rearm_timer(p, w);
            continue;
        }
        /* A reset reload can straddle a slow source pulse. Do not let
         * the pre-reload counter borrow and overwrite its reload deadline.
         * Normal borrow reloads also wait here; their next period cannot
         * expire within three clocks (the minimum fast period is four). */
        if (p->timer_reload_delay[w] || (reload_due & timer_irq_bit(w))) {
            in_pipe |= (uint8_t)((1u << w) & 0x9u);   /* D35: low halves, pipe_count() */
            continue;
        }
        /* HRM 5.6: the other timer can fire "up to one cycle later".
         * A resync on its way wins over a new borrow from B + 2 on (D42:
         * twotone_decide(), twotone_release()). */
        if (w < 2 && tt_hold) {
            ++p->tt_held[w];
            continue;
        }
        if (p->tcnt[w] > 1) {
            --p->tcnt[w];
        } else {
            p->tcnt[w] = p->divisor[timer_channel(w)];
            borrows[w] = 1;
            p->timer_reload_delay[w] = 3;
            p->pipe_counts[w] = 0;     /* D35: the borrow itself is the wrap */
            /* Every borrow enters the pipeline; IRQEN gates it when it
             * reaches the latch four cycles later. See fire_irq() and the
             * late-enable regressions in test_twotone_resync.c. */
            if (w < 3) {
                p->timer_irq_pending |= timer_irq_bit(w);
                p->timer_irq_delay[w] = TIMER_IRQ_STAGE_DELAY;
            }
        }
    }

    /* Sample AUDF on the actual reload edge, not at its register write or
     * at the earlier borrow stage. For fast timers three clocks of the
     * next period have already elapsed. Slow timers stay on the shared
     * source phase, including when a reload takes place during init. */
    /* Linking changes what a reload MEANS for the low timer of the pair.
     * Altirra HRM 5.3, "16-bit timers": "The automatic reload on underflow is
     * suppressed on the low timer ... When the high timer underflows, both the
     * low and high timer counters are reloaded together."  And "Linked timer
     * fire timing": the low timer "first counts down and underflows from its
     * initial period and then continues to count down and underflow every 256
     * ticks after that until the high timer also underflows and resets both
     * timers ... the low timer in a linked pair will fire AUDF2+1 or AUDF4+1
     * times for each time the high timer fires."
     *
     * Treating timer 1 as an independent countdown of its own period made it
     * fire every 20 cycles for AUDF1=$10 instead of once per 23-cycle linked
     * period, which acid800 pokey_timertiming reads as "1.79MHz 16-bit lo
     * timer triggered too early (loop #2)".  Only the 1+2 pair needs this:
     * timer 3 has no IRQ but uses slot 3 for cycle audio. Slot 2 is TIMR4,
     * the high timer of the 3+4 pair; both pairs use coordinated reloads. */
    if (in_pipe)
        pipe_count(p, in_pipe);
    const bool pair12_reset = (reload_due & timer_irq_bit(1)) != 0 &&
                              (p->AUDCTL & CTL_CH12_JOIN) != 0;
    const bool pair34_reset = (reload_due & timer_irq_bit(2)) != 0 &&
                              (p->AUDCTL & CTL_CH34_JOIN) != 0;
    /* D35: a pair reset retiring on the clock of the low half's own borrow
     * (delay 3 here) or one or two clocks after it loads the low counter
     * before that borrow reaches its Timer node - on the die the borrow u
     * of a core borrow at B forms in phase 2 of B+2, and Ld forces BOR
     * low - so the low half's pulse never happens: no IRQ.  Only an AUDCTL
     * write that joins the pair inside the high half's pipeline makes this
     * (in a running pair the high half reloads six clocks after the low
     * borrow; STIMER reloads both together).  Die: $40 -> $10, timer 2
     * borrowing at 227, timer 1 at 228, the join at 228 or 229: no timer 1
     * IRQ at 232, at 230 the IRQ; $01 -> $51 with timer 1 borrowing on the
     * reset clock (random comparison, seed 12 at 41749): no IRQ.  D42: nor
     * its audio flip-flop or two-tone toggle (withdraw_low_borrow()), on
     * pair 3+4 as well (timer 3 has no IRQ, the same pulse is not formed). */
    if (pair12_reset && p->timer_reload_delay[0] >= 1 && p->timer_reload_delay[0] <= 3 &&
        (p->timer_irq_pending & timer_irq_bit(0))) {
        p->timer_irq_pending &= (uint8_t)~timer_irq_bit(0);
        p->timer_irq_delay[0] = 0;
        withdraw_low_borrow(p, 0, borrows);
    }
    if (pair34_reset && p->timer_reload_delay[3] >= 1 && p->timer_reload_delay[3] <= 3)
        withdraw_low_borrow(p, 3, borrows);
    for (int w = 0; w < 4; ++w) {
        bool reload = (reload_due & timer_irq_bit(w)) != 0;
        if ((w == 0 && pair12_reset) || (w == 3 && pair34_reset)) reload = true;
        if (!reload) continue;
        if (w < 2) p->tt_held[w] = 0;     /* D42: the load replaces the count it owed */

        if ((w == 0 && (p->AUDCTL & CTL_CH12_JOIN) && !pair12_reset) ||
            (w == 3 && (p->AUDCTL & CTL_CH34_JOIN) && !pair34_reset)) {
            /* Linked low timer with no high-timer underflow: it wraps rather
             * than reloading, so the next underflow is a whole 256 ticks away
             * (the -3 is the borrow-to-reload stage the fast path also pays). */
            /* D35: the lap is 256 counts from the borrow, less those taken in
             * the pipeline (pipe_counts: 3 fast clocks, or the slow pulses),
             * on whatever clock each was selected - an AUDCTL write in the
             * window moves the rest of the lap to the new clock.  Die:
             * $50 -> $10 at the low borrow B, B+1, B+2, B+3: timer 1 at
             * 7297, 7269, 7241, 7213 (256, 255, 254, 253 pulses). */
            const uint32_t left = 256u - p->pipe_counts[w];
            if (timer_fast_clock(p, w)) {
                p->tcnt[w] = left;
            } else {
                /* 256 SOURCE pulses after underflow, not another
                 * 256*period clocks after pipeline retirement. */
                p->slow_hold_ticks[w] = left;
                p->tcnt[w] = slow_clock_live(p) ? slow_pulse_at(p, left)
                                                 : left * p->base_mult;
            }
            p->timer_reload_delay[w] = 0;
            continue;
        }

        rearm_timer(p, w);
        if (timer_fast_clock(p, w)) p->tcnt[w] -= 3;
        p->timer_reload_delay[w] = 0;
    }

    /* D33: Init's tail ends on the clock of the pulse it still delivered;
     * the timers have counted it above.  Now the source clocks stop. */
    if (p->slow_init_tail && --p->slow_init_tail == 0)
        slow_clocks_enter_init(p);

    /* Roll the two shared slow-clock phase markers past this slice before
     * any post-timer logic (two-tone/serial) can rearm a timer at the
     * current machine time. */
    pot_clock(p);
    /* The keyboard scan runs 81 + 114 N clocks after the Init release (D24),
     * the clock after the 15 kHz pulse the timers count; the die's keyboard
     * block is not built yet.  A pot count stepped on the pulse clock (D52)
     * first reads stable on that same 81 + 114 N. */
    if (p->kbd_scan_due) {
        p->kbd_scan_due = 0;
        if (p->rng_enabled) keyboard_scan_step(p);
    }
    if (p->rng_enabled && p->slow_next_15 == p->cycles) p->kbd_scan_due = 1;
    slow_clocks_advance_phase(p);

    /* Two-tone mode (SKCTL bit 3): the serial output's FSK tone shares
     * timers 1 and 2 with ordinary audio/IRQ duty, switching between them
     * per output data bit (timer 1 = mark/1, timer 2 = space/0), and
     * resyncs both whenever either contributes a pulse to the tone.
     * Altirra HRM 5.6, "Two-tone resync": "whenever the serial output
     * toggles due to one of the timers, both timers are reset ... Timer 1
     * pulses are only used by the serial output for a 1 bit, but timer 2
     * pulses are always used, causing a resync ... regardless of the
     * current data bit."  So timer 2's borrow always resyncs both; timer
     * 1's borrow resyncs both only while the output line is at mark.
     * This is why acid800 pokey_twotone measures far fewer timer 2 IRQs
     * during a continuous mark than during a continuous space: with
     * AUDF1 << AUDF2 (1 hblank vs. 2), timer 1's frequent resyncs starve
     * timer 2 of a full period almost every time, so its IRQ - the same
     * IRQ_TIMR2/tcnt[1] the ordinary audio hardware uses - fires far less
     * often than its free-running rate would give. Resync sends no audio
     * clock pulses: cycle audio retains its flip-flops. The legacy renderer
     * keeps its historical divider/output reset approximation.
     *
     * The reset is TWO CYCLES LATE.  HRM 5.6, "Two-tone resync timing":
     * "The timer 1+2 reset in two-tone mode occurs two cycles after the
     * timer that triggered the resync reloads ... if timer 1 at 1.79MHz
     * drives the resync, it will have a period of two cycles longer than
     * usual, due to being re-reloaded two cycles after the normal reload.
     * Note that this only affects the second and subsequent periods after
     * an STIMER reset, as there is no timer 1+2 resync at the start."
     * Resyncing on the borrow itself made every period after the first come
     * out two cycles short, which acid800 pokey_timertiming brackets
     * exactly: with AUDF1=8 (a 12-cycle period) the first IRQ is at 16 and
     * the second at 30, not 28.
     *
     * D42: every timer 1/2 borrow enters the pulse line whatever SKCTL says;
     * twotone_decide() takes the decision when it reaches the Timer node. */
    if (p->SKCTL & SK_TWOTONE) {
        /* With bit 3 clear the line is not kept: an SKCTL write that sets it
         * rebuilds it from the IRQ pipeline (W_SKCTL, twotone_rebuild()). */
        p->tt_pulse[0] = (uint8_t)(((p->tt_pulse[0] << 1) | (borrows[0] & 1u)) & 0xFu);
        p->tt_pulse[1] = (uint8_t)(((p->tt_pulse[1] << 1) | (borrows[1] & 1u)) & 0xFu);
        p->tt_busy = (p->tt_pulse[0] | p->tt_pulse[1] | p->tt_held[0] | p->tt_held[1]) != 0;
    }

    serial_step(p, borrows, due);
    const uint8_t mask = (uint8_t)(borrows[0] | borrows[1] << 1 | borrows[2] << 2 | borrows[3] << 3);
    TRACE(mask, 1);
    if (with_audio) cycle_audio_step(p, borrows);
    /* D43: the raise for an IRQEN write that enabled bit 3 on an idle output
     * goes with the pin, on the clock after the write. */
    if (p->irq_raise_due) {
        p->irq_raise_due = 0;
        if ((p->IRQEN & IRQ_SEROC) && sdo_idle(p) && p->host && p->host->raise_irq)
            p->host->raise_irq(p->host->ctx, IRQ_SEROC);
    }
    notify_irq_pin(p);
    if (sod_live) {
        p->sod_m = sod_m_next;
        notify_sod_pin(p, sod_pad);
    }
    return mask;
}

/* Quiet clocks ---------------------------------------------------------
 *
 * Most clocks change nothing but the RANDOM chain, the poly counters, the
 * timer countdowns and the audio integrator: no timer reaches its borrow,
 * nothing is in the reload or IRQ pipelines, no two-tone resync or
 * high-pass latch is pending, no pot scan is running and the serial port
 * is unclocked (it polls the host and watches the input line every clock
 * once a receive clock is selected).  quiet_span() says how many such
 * clocks lie ahead, at most `limit`, and advance_quiet() takes them in one
 * step with the same arithmetic advance_clock() would have applied clock
 * by clock - the chain and the noise histories still shift once per
 * clock, the countdowns lose exactly k, the slow-clock markers roll past
 * the same point, and the audio integrator adds the same area at the same
 * sample boundaries, since the level cannot change without a borrow or a
 * latch update.  Everything else stays on the one-clock path, so callback
 * timestamps and register state are unchanged (tests/probe_c012294_golden.c
 * hashes both paths against the one-clock core). */
static uint32_t quiet_span(const ad_pokey *p, uint32_t limit)
{
    if (!p->quiet_skip)
        return 0;
    if (p->timer_irq_pending ||
        p->slow_init_tail ||
        p->kbd_scan_due || p->ss.settle ||
        p->highpass_delay[0] || p->highpass_delay[1] ||
        p->audio_pipe || p->audio_reset_delay)
        return 0;
    /* With a filter bit clear, the one-clock path forces that latch to 1
     * at the end of every clock; a latch still 0 from a filtered stretch
     * makes the next clock an event. */
    if ((!(p->AUDCTL & CTL_CH1_FILTER) && !p->highpass_latch[0]) ||
        (!(p->AUDCTL & CTL_CH2_FILTER) && !p->highpass_latch[1]))
        return 0;
    if (p->timer_reload_delay[0] | p->timer_reload_delay[1] |
        p->timer_reload_delay[2] | p->timer_reload_delay[3])
        return 0;
    /* Pots: POTGO in flight, the dump output or the counter's clock about to
     * follow an SKCTL write, or a slow step due: all events.  Left over are
     * the idle block between scans, where only the free-running counter
     * moves - every clock in fast mode, which advance_quiet() adds up - and
     * the clocks between two counts of a slow scan.  There the load lines
     * and POTn already hold what the next clock would give them, as long as
     * the pins cannot move: a static mask that has not changed, or a reader
     * the host has declared stable (ad_pokey_set_pot_lines_stable(); its
     * answer is re-read at the start of each advance).  A fast scan counts
     * every clock and stays on the one-clock path. */
    {
        const bool fast = (p->SKCTL & SK_FASTPOT) != 0;
        if (p->pot_preset_line || p->pot_strobe || p->pot_go_latch || p->pot_hsync_tail)
            return 0;
        if (p->pot_dump_latch) {
            if (p->pot_load || p->pot_dump_level != (uint8_t)!fast || p->pot_tick_due != fast)
                return 0;
        } else {
            if (fast || p->pot_tick_due || p->pot_dump_level ||
                p->pot_counter == POT_TERMINAL_COUNT || p->pot_load != p->pot_pins)
                return 0;
            if (p->pot_lines ? !p->pot_lines_stable : p->pot_pins != p->pot_pins_src)
                return 0;
        }
    }
    if (p->SKCTL & 0x30)            /* receive clock selected, or async hold */
        return 0;
    /* D42 / D43: a pulse on its way to the two-tone gate, or a pad that has
     * not caught up with the last write, needs its clock.  Last of the
     * declines: most one-clock paths have already left on a cheaper test. */
    if (p->tt_busy | p->irq_raise_due)
        return 0;
    if (irq_line_wanted(p) != p->irq_level || sod_z(p) != p->serial_level ||
        (uint8_t)sdo_line(p) != p->sod_m)
        return 0;
    uint32_t k = limit;
    /* The slow pot clock registers HSYNC on the clock before each 15 kHz
     * pulse and the keyboard scan runs on the clock after it: stop the span
     * two clocks before the pulse, so those three run on the one-clock path. */
    if (((p->SKCTL & SK_KEYSCAN) || !(p->SKCTL & SK_FASTPOT)) &&
        p->rng_enabled && p->slow_next_15 > p->cycles) {
        uint64_t to_pulse = p->slow_next_15 - p->cycles;
        if (to_pulse <= 2) return 0;
        if (to_pulse - 2 < k) k = (uint32_t)(to_pulse - 2);
    }
    const uint8_t running = timers_running(p);
    for (int w = 0; w < 4; ++w) {
        if (!(running & (1u << w)))
            continue;
        if (p->tcnt[w] <= 1)        /* borrows on this clock */
            return 0;
        if (p->tcnt[w] - 1 < k)
            k = p->tcnt[w] - 1;     /* the clock it reaches 1 is still quiet */
    }
    return k;
}

/* Poly jump --------------------------------------------------------------
 *
 * Out of Init and with a settled 9/17 select, each poly's output bit x[n]
 * obeys a two-tap recurrence of order R:
 *
 *     x[n + R] = NOT(x[n + tap] XOR x[n])
 *
 *     poly4: R = 4, tap = 1     window: l4[0..2], NOT feedback4
 *     poly5: R = 5, tap = 2     window: l5[0..3], NOT feedback5
 *     9-bit: R = 9, tap = 5     window: l9[0..7], NOT nd
 *     17-bit: R = 17, tap = 5   window: l9[0..7], NOT nd, l17[0..7]
 *
 * so R consecutive bits are the whole state, and R - tap new bits can be
 * made at once with word operations.  poly_run() takes such a window k >= 8
 * clocks ahead and also returns the last eight outputs as the noise history
 * (bit j = the output j clocks ago).  The result is the state chain_step()
 * and poly45_step() would have reached; test_poly_jump.c checks that against
 * them from every state of each poly. */
static AD_FORCEINLINE uint64_t poly_run(uint64_t w, unsigned R, unsigned tap,
                                        uint32_t period, uint32_t k, uint8_t *history)
{
    static const uint8_t rev4[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };
    const unsigned gain = R - tap, room = 64u - R;
    const uint64_t window = (1ull << R) - 1u, fresh = (1ull << gain) - 1u;
    k = 8u + (k - 8u) % period;
    for (;;) {
        /* The last block is at least 8 long, so it holds the whole history. */
        const uint32_t b = k <= room ? k : (k - room >= 8u ? room : k - 8u);
        for (unsigned known = R; known < R + b; known += gain)
            w |= ((~((w >> tap) ^ w) >> (known - R)) & fresh) << known;
        if (b == k) {
            const uint8_t v = (uint8_t)(w >> (b - 7u));
            *history = (uint8_t)(rev4[v & 15u] << 4 | rev4[v >> 4]);
            return (w >> b) & window;
        }
        w = (w >> b) & window;
        k -= b;
    }
}

/* k >= 8 clocks of the chain, the 4- and 5-bit polys and the noise histories,
 * once chain_settled() holds. */
static void polys_jump(ad_pokey *p, uint32_t k)
{
    ad_rng_chain *c = &p->rng;
    const bool sel9 = p->rng_sel9_prev != 0;
    const uint64_t head = (uint64_t)c->l9 | (uint64_t)(c->nd == 0) << 8;
    if (sel9) {
        const uint64_t w = poly_run(head, 9, 5, 0x1FFu, k, &p->noise917_history);
        c->l9 = (uint8_t)w;
        c->nd = (uint8_t)((((w >> 8) & 1u) ^ 1u) << 2);
        c->l17 = (uint8_t)(w >> 1);     /* the feedback of the last eight clocks */
    } else {
        const uint64_t w = poly_run(head | (uint64_t)c->l17 << 9, 17, 5, 0x1FFFFu, k,
                                    &p->noise917_history);
        c->l9 = (uint8_t)w;
        c->nd = (uint8_t)(((w >> 8) & 1u) ^ 1u);
        c->l17 = (uint8_t)(w >> 9);
    }
    const uint64_t w4 = poly_run((p->p4 & 7u) | (uint64_t)((~p->p4 >> 3) & 1u) << 3,
                                 4, 1, 15u, k, &p->noise4_history);
    const uint64_t w5 = poly_run((p->p5 & 15u) | (uint64_t)((~p->p5 >> 4) & 1u) << 4,
                                 5, 2, 31u, k, &p->noise5_history);
    p->p4 = (uint8_t)((w4 & 7u) | ((~w4 >> 3) & 1u) << 3);
    p->p5 = (uint8_t)((w5 & 15u) | ((~w5 >> 4) & 1u) << 4);
}

/* True when the recurrences above describe the next clocks: the chip is out
 * of Init as the chain sees it, and the select has been stable long enough
 * that only its own path's bit is set in nd. */
static inline bool chain_settled(const ad_pokey *p)
{
    const bool sel9 = (p->AUDCTL & CTL_POLY9) != 0;
    return p->rng_enabled && !p->rng_init_prev &&
           (p->rng_sel9_prev != 0) == sel9 && (p->rng.swdelay != 0) == sel9 &&
           !(p->rng.nd & (sel9 ? 3u : 6u));
}

/* The audio side of a quiet span: k clocks of integration at the held
 * level, and k steps of the chain and the noise histories. */
static void audio_quiet(ad_pokey *p, uint32_t k)
{
    cycle_audio_integrate(p, p->audio_level, 2u * k);
    while (k) {
        if (k >= 8u && chain_settled(p)) {
            polys_jump(p, k);
            return;
        }
        chain_step(&p->rng, p->rng_init_prev != 0, p->rng_sel9_prev != 0);
        poly45_step(p, p->rng_init_prev != 0);
        p->rng_init_prev = (uint8_t)!p->rng_enabled;
        p->rng_sel9_prev = (uint8_t)((p->AUDCTL & CTL_POLY9) != 0);
        cycle_audio_noise_clock(p);
        --k;
    }
}

static void advance_quiet(ad_pokey *p, uint32_t k)
{
    TRACE(0, k);
    audio_quiet(p, k);
    p->cycles += k;

    const uint8_t run_mask = timers_running(p);
    for (int w = 0; w < 4; ++w)
        if (run_mask & (1u << w))
            p->tcnt[w] -= k;

    /* The pot counter (quiet_span()): k steps in fast mode, which is only
     * ever idle here, so passing 228 changes nothing; none in slow, idle or
     * between two counts of a scan. */
    p->pot_tick_prev = p->pot_tick_due;
    if (p->pot_tick_due) {
        p->pot_counter = (uint8_t)(p->pot_counter + k);
        p->pot_counter_prev = (uint8_t)(p->pot_counter - 1u);
        p->pot_stepped = true;
    } else {
        p->pot_counter_prev = p->pot_counter;
        p->pot_stepped = false;
    }

    slow_clocks_advance_phase(p);
}

/* Split-core API: the audio half of a clock on its own.  A host that runs
 * the timing engine elsewhere (the hardware replacement's bus core) feeds
 * this instance the same register writes and, per clock, the borrow mask
 * that engine produced; this instance never runs its timers.  Same order
 * of operations as advance_clock(): integrate, chain, then the borrows
 * drive the channel outputs.  tests/test_split_audio.c proves the PCM
 * is byte-identical to the monolithic core.  Its slow-clock markers are
 * not rolled here: ad_pokey_write() rolls them when it needs them (D50). */
void ad_pokey_audio_clock(ad_pokey *p, uint8_t borrow_mask)
{
    audio_clock_integrate(p);
    p->cycles += 1;
    chain_clock(p);
    uint32_t borrows[4] = { borrow_mask & 1u, (borrow_mask >> 1) & 1u,
                            (borrow_mask >> 2) & 1u, (borrow_mask >> 3) & 1u };
    cycle_audio_step(p, borrows);
}

void ad_pokey_audio_quiet(ad_pokey *p, uint32_t k)
{
    audio_quiet(p, k);
    p->cycles += k;
}

uint8_t ad_pokey_timing_clock(ad_pokey *p)
{
    return advance_clock(p, false);
}

void ad_pokey_advance(ad_pokey *p, uint32_t cycles)
{
    /* Walk events in machine-clock order, including IRQ
     * pipeline retirement, serial edges and two-tone timer resyncs. This
     * makes callback timestamps and register state independent of batching.
     * A zero-length advance has no side effects. */
    /* A stable pot reader can still change its answer between advances (the
     * host's inputs moved): look once before the first span of a scan, and
     * if it differs let the one-clock path sample it on this clock. */
    bool pins_unchecked = p->pot_lines && p->pot_lines_stable && !p->pot_dump_latch;
    while (cycles) {
        uint32_t k = quiet_span(p, cycles);
        if (k && pins_unchecked && !p->pot_dump_latch) {
            pins_unchecked = false;
            if (p->pot_lines(p->pot_lines_ctx, p->cycles) != p->pot_pins)
                k = 0;
        }
        if (k) {
            advance_quiet(p, k);
            cycles -= k;
        } else {
            advance_clock(p, true);
            pins_unchecked = false;     /* that clock read the pins itself */
            cycles--;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Writes                                                              */
/* ------------------------------------------------------------------ */

void ad_pokey_write(ad_pokey *p, uint8_t reg, uint8_t v)
{
    const uint8_t a = reg & 0x0F;
    /* D50: these three writes read the slow-clock markers.  An audio-only
     * instance does not roll them per clock, so roll them here: closed form,
     * and a no-op on an instance whose timers run (already past p->cycles). */
    if (a == W_AUDCTL || a == W_STIMER || a == W_SKCTL)
        slow_clocks_catch_up(p);
    switch (a) {
    /* AUDF writes update the reload value, not the running counter (HRM 5.3):
     * AUDF1 -> TIMR1 (+TIMR2 when ch1+2 joined), AUDF2 -> TIMR2, AUDF3 ->
     * TIMR4 only when ch3+4 joined, AUDF4 -> TIMR4.  AUDC writes never
     * touch a divisor, so they must not reset a timer's phase. */
    case W_AUDF1:
        p->AUDF[0] = v;
        recompute_channel(p, 0);
        if (p->AUDCTL & CTL_CH12_JOIN) recompute_channel(p, 1);
        break;
    case W_AUDF2:
        p->AUDF[1] = v; recompute_channel(p, 1);
        break;
    case W_AUDF3:
        p->AUDF[2] = v;
        recompute_channel(p, 2);
        if (p->AUDCTL & CTL_CH34_JOIN) recompute_channel(p, 3);
        break;
    case W_AUDF4:
        p->AUDF[3] = v; recompute_channel(p, 3);
        break;

    case W_AUDC1: p->AUDC[0] = v; recompute_channel(p, 0); audio_level_refresh(p); break;
    case W_AUDC2: p->AUDC[1] = v; recompute_channel(p, 1); audio_level_refresh(p); break;
    case W_AUDC3: p->AUDC[2] = v; recompute_channel(p, 2); audio_level_refresh(p); break;
    case W_AUDC4: p->AUDC[3] = v; recompute_channel(p, 3); audio_level_refresh(p); break;

    case W_AUDCTL: {
        /* D42: the conversions below read the counters: give a timer held
         * for a two-tone decision its clocks first (a resync that does come
         * withdraws any borrow this makes, twotone_decide()). */
        if (p->tt_held[0] | p->tt_held[1]) twotone_release(p);
        /* [SILICON] D21: AUDCTL $00 rewritten as $00 in the middle of timer
         * 1's period leaves IRQST on exactly the clock that a write to an
         * unrelated register does.
         *
         * A rewrite of the current value is a no-op (MAME pokey.cpp returns
         * early on it), and a timer whose clocking the write leaves alone
         * keeps counting: AUDCTL never reloads a counter on the chip, only
         * STIMER and a borrow do (Altirra HRM 5.3, "Reload timing").  Major
         * Havoc rewrites $78 twice a frame and Battlezone $00 every frame;
         * re-arming every timer on each write restarted every tone once the
         * audio came from the hardware counters.
         *
         * [SILICON] 2026-09-20, D21 and D22.  A timer's counter holds the
         * pulses still owed before its next underflow, and an AUDCTL write
         * changes only which clock those pulses are counted on; nothing is
         * reloaded.  Measured on a real chip, timer 1, each as the clock on
         * which IRQST fell after a mid-period write:
         *   64 -> 15 kHz   (D21) three pulses owed, taken at 15 kHz: 246;
         *                  a reload gives 474.
         *   64 kHz -> 1.79 MHz  (D22) 96 pulses owed, taken as clocks: 100;
         *                  a reload gives 104.
         *   1.79 MHz -> 64 kHz  (D22) 9 clocks from underflow, taken as nine
         *                  64 kHz pulses; a reload owes 29.
         *   channels 1+2 joined (D22) timer 1's period undisturbed: 110, as
         *                  the control; a reload gives 138.
         * tcnt is machine cycles to the underflow, aligned to the selected
         * clock, so a carry onto a slow clock goes through pulses: the new
         * clock's own next pulse, then one period for each pulse after it.
         *
         * [SILICON] 2026-09-21, D23 (third ROM; timer 2's IRQ, and a loop one
         * 15 kHz pulse long that counts the pulses a timer still owed):
         *   JOIN $40 -> $50  AUDF1 $60, AUDF2 2 with one of three 64 kHz
         *                  pulses spent.  The HIGH half carries the two it
         *                  owes, now paid by the low half's underflows - its
         *                  next one, then one every 256 - and borrows three
         *                  clocks after the low half, as in every joined
         *                  period: IRQST at write + 339 (336 without the
         *                  three; 619 for a reload).
         *   UNJOIN $51 -> $41  AUDF2 3.  The high half carries the low-half
         *                  underflows it still owed, as 15 kHz pulses: 4 for a
         *                  write up to STIMER + 92, 3 from STIMER + 93 (the low
         *                  half borrows at + 90; the high half counts it three
         *                  clocks on).  A reload owes 4 every time.  The low
         *                  half, caught in its 256-clock free run, runs on to
         *                  its next underflow (write + 230); it is not
         *                  reloaded either.
         *   UNDER INIT     the same rule holds with Init asserted.  A
         *                  1.79 MHz timer runs under Init (STIMER + AUDF + 8,
         *                  as when running).  64 kHz -> 1.79 MHz: the 97
         *                  pulses owed, as clocks, IRQST at write + 101 (a
         *                  reload: 104).  1.79 MHz -> 15 kHz, then released:
         *                  the pulse count matched the running chip's on all
         *                  sixteen write clocks (a reload owes 113).
         *   THE RELOAD INSTANT  1.79 MHz -> 15 kHz on each of 32 clocks around
         *                  timer 1's first underflow: reported as matching
         *                  this code, including the four clocks that owe a
         *                  full AUDF + 1 (tcnt less the three-clock delay).
         * (The unjoined low half and the reload instant were reported as
         * "matched the prediction", not read out row by row.)
         * Nothing here re-arms any more.  Not measured: a join or unjoin on a
         * slow clock's high half, and a join or unjoin made under Init. */
        if (v == p->AUDCTL)
            break;
        const uint8_t old = p->AUDCTL;
        if (p->audctl_wr_cycle != p->cycles) {     /* D35: the first write this clock */
            p->audctl_sel_old = (uint8_t)(old & CTL_CLK15);
            p->audctl_wr_cycle = p->cycles;
        }
        bool fast_before[4];
        bool carry_in_flight[4] = { false, false, false, false };
        uint32_t pulses_before[4];
        for (int w = 0; w < 4; ++w) {
            const bool high_half = (w == 1 || w == 2);   /* channels 2 and 4 */
            const uint8_t join_bit = (w < 2) ? CTL_CH12_JOIN : CTL_CH34_JOIN;
            fast_before[w] = timer_fast_clock(p, w);
            if (high_half) {
                /* The low half's Timer pulse is still to come (its borrow
                 * is in the three pipeline clocks) and this high half is
                 * not reloading itself: whichever way the pair is joined
                 * when that pulse arrives decides who counts it (D23 on
                 * the fast clock, D32 slow, D35 for a join made here). */
                const int lo = (w == 1) ? 0 : 3;
                carry_in_flight[w] = p->timer_reload_delay[lo] &&
                                     !p->timer_reload_delay[w];
            }
            if (p->timer_reload_delay[w]) {
                /* D35: not converted below; the reload retires under the
                 * new bits (advance_clock()). */
                pulses_before[w] = 0;
            } else if (high_half && (old & join_bit)) {
                /* A joined high half owes low-half underflows, not clocks.
                 * tcnt is the clocks to its own borrow, and it takes each
                 * low-half underflow as that lap ends, so the underflows
                 * still to come are the 256-pulse laps tcnt spans.  The
                 * count includes a low-half carry still in flight: an
                 * unjoin loses that carry (D23: the high half owes it on
                 * its own clock); a pair that stays joined takes it. */
                pulses_before[w] = joined_remaining_ticks(p, w);
            } else if (!fast_before[w]) {
                /* Held in Init the slow clocks are stopped and tcnt is not
                 * kept up; the pulses owed are what the hold remembered. */
                if (slow_clock_live(p))
                    pulses_before[w] = slow_remaining_ticks(p, w);
                else
                    pulses_before[w] = p->slow_hold_ticks[w] ? p->slow_hold_ticks[w]
                                                             : slow_divisor_ticks(p, w);
            } else
                pulses_before[w] = p->tcnt[w] ? p->tcnt[w] : 1;
        }
        /* D34: clocks to the OLD select's next pulse, while the slow
         * clocks run; sel_moved = the 15/64 kHz select changes. */
        const uint32_t old_sel_delay = slow_clock_live(p) ? slow_clock_delay(p) : 0u;
        const bool sel_moved = slow_clock_live(p) && ((old ^ v) & CTL_CLK15) != 0;
        p->AUDCTL = v;
        p->base_mult = (v & CTL_CLK15) ? DIV_15 : DIV_64;
        recompute_all(p);
        const uint8_t changed = (uint8_t)(old ^ v);
        static const int order[4] = { 0, 3, 1, 2 };   /* low halves first */
        for (int i = 0; i < 4; ++i) {
            const int w = order[i];
            const uint8_t join_bit = (w < 2) ? CTL_CH12_JOIN : CTL_CH34_JOIN;
            const bool link_changed = (changed & join_bit) != 0;
            const bool high_half = (w == 1 || w == 2);   /* channels 2 and 4 */
            const bool fast_now = timer_fast_clock(p, w);
            const bool clock_changed = fast_now != fast_before[w] ||
                                       (!fast_now && (changed & CTL_CLK15));
            if (p->timer_reload_delay[w]) {
                /* D35: a timer in its three-clock reload pipeline is left
                 * there.  Its reload retires in advance_clock() under the
                 * new bits - a newly joined low half wraps, a newly joined
                 * high half's reload resets the pair (Ld on both halves
                 * through the w mux), and the period after it runs on the
                 * new clock, a slow pulse on the reload clock masked by Ld.
                 * Die (verify-report.md cause 4): $00 -> $12 one clock after
                 * the high half's borrow keeps a 28-clock period; $00 -> $40
                 * in the window keeps the IRQ in flight and then counts
                 * fast; $40 -> $12 wraps the low half (timer 1 at 7371).
                 * The write on the reload clock itself (B+3) already finds
                 * the reload done: a same-phase race in the die model (the
                 * select rises in the phase 1 Timer falls), whose answer -
                 * "not counted" - this follows. */
                continue;
            }
            if ((link_changed || clock_changed) && high_half && (v & join_bit)) {
                /* joined: the pulses owed now come from the low half - its
                 * next underflow, then one every 256 of its pulses - and the
                 * high half borrows three clocks after the low half does, as
                 * it does in every joined period, on the 1.79 MHz clock and
                 * (D32, the die) on the 15/64 kHz clocks alike */
                const int lo = (w == 1) ? 0 : 3;
                /* A low-half carry in flight lands as one of the pulses owed,
                 * whatever the new source - also for a pair joined by this
                 * write (D35, 4a: the die's high half counts the Timer pulse
                 * the mux now passes it).  When it is the last, the high half
                 * borrows as it lands, on the low half's reload clock. */
                const bool keep_carry = carry_in_flight[w];
                const uint32_t owed = pulses_before[w] - (keep_carry ? 1u : 0u);
                const bool lo_fast = timer_fast_clock(p, lo);
                if (owed == 0) {
                    p->tcnt[w] = p->timer_reload_delay[lo];
                    if (!lo_fast)
                        p->slow_hold_ticks[w] = 1;
                    continue;
                }
                p->tcnt[w] = joined_hi_deadline(p, lo, owed);   /* D38 */
                if (!lo_fast) {
                    /* slow_hold_ticks is always in SOURCE-pulse units,
                     * even for a high half whose input is low underflows. */
                    /* (D35: a low half still in its pipeline owes what it
                     * will load or wrap into, under Init too) */
                    const uint32_t low_ticks =
                        slow_clock_live(p) || p->timer_reload_delay[lo] ? slow_remaining_ticks(p, lo)
                                                                        : p->slow_hold_ticks[lo];
                    p->slow_hold_ticks[w] = low_ticks + (owed - 1) * 256u;
                }
            } else if (!clock_changed && !(link_changed && high_half)) {
                /* same clock, and at most the low half of a re-linked pair:
                 * the period in progress is left alone */
            } else if (fast_now) {
                p->tcnt[w] = pulses_before[w];
                p->timer_reload_delay[w] = 0;
            } else {
                uint32_t owed = pulses_before[w];
                uint32_t skip = 0;                   /* pulses not counted */
                if (sel_moved) {
                    /* D34: the 15/64 kHz select reaches audClock one clock
                     * late - the mux is sampled by a "2" stage before
                     * audClock's "1" (PokeyReSchem p.4, crop p4 2420 1120
                     * 2860 1330).  So the clock after the write still
                     * carries the OLD clock's pulse, and the new clock is
                     * counted from the clock after that. */
                    if (old_sel_delay == 1) {
                        if (owed == 1) {        /* borrows on that old pulse */
                            p->slow_hold_ticks[w] = 1;
                            p->tcnt[w] = 1;
                            p->timer_reload_delay[w] = 0;
                            continue;
                        }
                        --owed;
                    }
                    if (slow_clock_delay(p) == 1)   /* the new clock's, not seen */
                        skip = 1;
                }
                p->slow_hold_ticks[w] = owed;
                p->tcnt[w] = slow_pulse_at(p, owed + skip);   /* D38: a late second pulse too */
                p->timer_reload_delay[w] = 0;
            }
        }
        break;
    }

    case W_STIMER:
        /* D29: the strobe sets a static RS latch that its own "2"/"1"/"2"
         * loop clears in phase 2 of the second cycle after the write
         * (PokeyReSchem p.5, die/timers.c).  A write on the very next
         * cycle strobes while the latch is still set and changes nothing:
         * the reload, the output reset and the preemption all come from
         * the first write.  From two cycles on it acts as a new STIMER.
         * A 6502 does this with a read-modify-write on STIMER (two writes
         * on consecutive cycles).  Follows the die model; unmeasured. */
        if (p->stimer_seen && p->cycles == p->stimer_last + 1)
            break;
        p->stimer_last = p->cycles;
        p->stimer_seen = true;
        /* All four output flip-flops go to 1 (Altirra HRM 5.3, STIMER:
         * "sets the output flip-flops to 1. When high-pass filters are
         * disabled, this turns off the output of channels 1 and 2 and
         * turns on the output of channels 3 and 4").  Channels 1 and 2
         * read through the XOR with their high-pass latch, which is held
         * at 1 while the filter is off, hence off; 3 and 4 are on.
         * Verified on the schematic (PokeyReSchem p.5): each channel's
         * output is a NOR/inverter dynamic latch; rstAudPhase is an async
         * input to that NOR, forcing its node to 1.  Channels 3/4 feed
         * that node straight into the Cell 11 DAC's IN (on); channels 1/2
         * go through an inverter and an XNOR with the high-pass latch,
         * whose preset is the filter-disable bit (off).  MAME sets
         * m_output = 0 with filter_sample 1/1/0/0, which is the inverse. */
        p->audio_reset_delay = 2;   /* applied at the end of the second clock after the write; see c012294.h */
        /* HRM 5.3: T4 is the last STIMER strobe that preempts the T8
         * IRQ for fast AUDF=0. Only the just-entered borrow stage is
         * cancelable; preserve interrupts further down the pipeline. */
        {
            uint8_t preempted = 0;
            for (int w = 0; w < 3; ++w) {
                if ((p->timer_irq_pending & timer_irq_bit(w)) &&
                    p->timer_irq_delay[w] == TIMER_IRQ_STAGE_DELAY) {
                    p->timer_irq_pending &= (uint8_t)~timer_irq_bit(w);
                    p->timer_irq_delay[w] = 0;
                    preempted |= timer_irq_bit(w);
                }
            }
            /* D31: a preempted timer 1/2 pulse is gone, not just its IRQ.
             * Altirra drops the whole pulse.  On the die the IRQ latch
             * takes the Timer1/Timer2 nodes (die/irq.c), which STIMER's
             * reload12 holds off at the borrow NOR (die/timers.c), and
             * the two-tone gate takes the same two nets (die/serial.c).
             * D42: so it leaves the pulse line before any decision; the
             * tone never toggles.  Otherwise the resync would land after
             * this STIMER's restart and make the first IRQ two clocks
             * late (W + AUDF1 + 10). */
            for (int w = 0; w < 2; ++w)
                if (preempted & timer_irq_bit(w))
                    p->tt_pulse[w] &= (uint8_t)~1u;
        }
        /* D42: the reload replaces whatever a held timer still owed. */
        p->tt_held[0] = p->tt_held[1] = 0;
        rearm_timer(p, 0); rearm_timer(p, 1); rearm_timer(p, 2); rearm_timer(p, 3);
        break;

    case W_SKCTL:
        /* A rewrite of the current value is a no-op.  The init bits
         * change what RANDOM takes from the next clock on, and reset the
         * shared 15/64KHz source-clock phase.  Crucially, init does NOT
         * reset the timer counters themselves (Altirra HRM 5.2): entering
         * init saves how many source pulses each slow timer still needs,
         * and leaving init re-anchors that count to the freshly reset clock
         * phase. The polynomial registers instead shift zeros in gradually;
         * they are not reseeded by this write. */
        if (v == p->SKCTL)
            break;
        if (p->tt_held[0] | p->tt_held[1]) twotone_release(p);     /* D42, as AUDCTL */
        {
            const bool was_running = p->rng_enabled != 0;
            const bool now_running = (v & SK_INIT) != 0;

            if (was_running && !now_running) {
                /* D36: the chains as Init finds them (Init rises in phase 1
                 * of the next clock).  Cost, only here and at the release:
                 * clk_now() up to 255 chain steps within 256 clocks of a
                 * release; slow_clocks_leave_init() up to 64 held + about
                 * 195 to the second 15 kHz pulse - about 500 at most. */
                clk_now(p, &p->clk_entry);
                p->clk_entry_cycle = p->cycles;
                /* D52: HSYNC due on the clock after this write still reaches
                 * nPotClk, whichever slow clock AUDCTL selects. */
                p->pot_hsync_tail = p->slow_next_15 == p->cycles + 2u;
                /* D33: a selected slow pulse due on the next clock or the
                 * one after is still delivered (see slow_clock_live());
                 * advance_clock() stops the clocks on that pulse's clock.
                 * Die: 64 kHz, AUDF1 1, pulse due 115, Init at 113 or 114,
                 * release at 150 - IRQ at 119 (under Init) and 203; Init at
                 * 112 or 115 is unchanged. */
                const uint32_t d = slow_clock_delay(p);
                if (d <= 2)
                    p->slow_init_tail = (uint8_t)d;
                else
                    slow_clocks_enter_init(p);
            }
            /* A release inside the tail (a one- or two-clock hold, D36's
             * short holds): stop the clocks there, then re-anchor. */
            if (!was_running && now_running && p->slow_init_tail) {
                p->slow_init_tail = 0;
                slow_clocks_enter_init(p);
            }

            {
                const bool tt_changed = ((p->SKCTL ^ v) & SK_TWOTONE) != 0;
                p->SKCTL = v;
                if (tt_changed) twotone_rebuild(p);     /* D42 */
            }
            p->ss.settle = SER_SETTLE;      /* D39: the stages see it next clock */
            if (!(v & SK_KEYSCAN))
                keyboard_scan_disable(p);
            /* HRM 5.6: the two-tone divide-by-two "is reset to 0 when
             * two-tone mode is disabled".  D42, F-B10: on the die that is
             * n2 = NOR "2"(NOT Skctls_3, f1) forced to 0, so the output
             * node w = 1: the tone starts from mark. */
            if (!(v & SK_TWOTONE)) p->cassette_level = 0;
            p->rng_enabled = now_running ? 1 : 0;

            if (!was_running && now_running)
                slow_clocks_leave_init(p);
        }
        if (!p->rng_enabled) {
            /* The 4/5-bit polys are not zeroed here: Init walks zeros into
             * them over the next 4/5 clocks (poly45_step()).
             * D39: Init presets both state machines (P of the sdoQ1 / sdiQ1
             * Cell 2) and clears the data-loaded latch in serial_stages(), from
             * phase 1 of the next clock.  The output shift register has no
             * Init input: DATA OUT stays at the last bit shifted out (Altirra
             * HRM 5.6, "Serial port reset").
             * The byte-only source has no independent external clock.
             * Abandon its partial frame rather than replay it on release.
             * A host-driven physical line is never changed here. */
            p->sdi_src_busy = false;
            p->sdi_src_left = 0;
            if (!p->sdi_host_line) p->sdi_line_in = 1;
        }
        break;

    case W_POTGO:
        /* AddrBw: pot_clock() takes it in phase 1 of the next clock, as
         * every write here lands (STIMER's, D21). */
        p->pot_strobe = true;
        break;

    case W_SEROUT:
        /* Into the output data register; the shifter takes it at its
         * next bit clock (serial_step()).  A write over a byte the
         * shifter has not taken yet replaces it, as on the chip. */
        p->SEROUT = v;
        /* Init holds the valid flip-flop reset, not the data register.
         * D39: AddrDw reaches the data-loaded latch in phase 1 of the next
         * clock (die/bus.c Cell 22, die/serial.c dlatch_build). */
        p->sdo_pending = p->rng_enabled != 0;
        p->ss.dw = 1;
        p->ss.settle = SER_SETTLE;
        break;

    case W_IRQEN: {
        /* Clear any pending IRQST bits being disabled, then set the
         * mask.  No timer scheduling here - the countdowns in
         * ad_pokey_advance() run unconditionally; IRQEN only gates
         * whether a borrow reaches fire_irq().  Bit 3 is a level, not a
         * latch: enabling it while the transmitter is idle asserts the
         * IRQ at once. */
        const uint8_t was = p->IRQEN;
        if (p->IRQST & (uint8_t)~v)
            p->IRQST &= v;
        p->IRQEN = v;
        /* D43: the raise goes out with the pin, on the next clock. */
        if ((v & ~was & IRQ_SEROC) && sdo_idle(p))
            p->irq_raise_due = 1;
        break;
    }

    case W_SKREST:
        p->st_latch = 0;
        /* D40: SKRES (die/serial.c skstat_build) is high from phase 1 of the
         * next clock until phase 1 of the one after that: a set landing in
         * those two clocks is lost. */
        p->ss.skres = 2;
        p->ss.settle = SER_SETTLE;
        break;

    default:
        break;
    }
    /* D42 / D43: no pin moves on the write's own cycle: IRQ, SOD and the two
     * clock pads all follow from the next clock (advance_clock(), serial_step()). */
}

/* ------------------------------------------------------------------ */
/* Reads                                                               */
/* ------------------------------------------------------------------ */

/* RANDOM: the complement of the chain's 9-bit register (poly_core.v's
 * rndNum = ~lfsr9bit), which machine clock advancement moves (see
 * c012294.h's time-model note).  The read charges nothing, so a caller
 * that knows the 6502 cycle distance to its previous read advances by
 * exactly that first, and back-to-back reads with no machine time
 * between them return the same byte.  Whichever poly AUDCTL selects,
 * the byte comes from the same eight flops; the select only changes
 * what feeds them.  A chip held in reset reads 0xFF once eight clocks
 * of zeros have shifted in, and before that the tail of what it was
 * doing. */
static uint8_t read_random(const ad_pokey *p)
{
    return (uint8_t)~p->rng.l9;
}

/* ALLPOT is the eight load lines (Cell 8's RdK path, PokeyReSchem p.4):
 * a line still below threshold while the dump latch is clear.  So $00
 * whenever no scan is running - before the first POTGO, as reset leaves
 * the latch set, and from the end of a scan until the next POTGO - as
 * Altirra has it (pokey.cpp: mALLPOT = 0 at cold reset and whenever no
 * scan is active; D25).  Space Duel writes POTGO and reads ALLPOT four
 * cycles later ($76DC, $4218, $8492, $84A5) with SKCTL = $07: the load
 * lines are up by then (pot_clock()).  See pot_clock() for the scan. */
uint8_t ad_pokey_read(ad_pokey *p, uint8_t reg)
{
    const uint8_t a = reg & 0x0F;
    switch (a) {
    case R_RANDOM: return read_random(p);
    case R_ALLPOT: return p->pot_load;
    case R_IRQST: {
        /* Pending IRQs read as 0.  Bit 3 is not a latch: it is low
         * whenever the transmitter is idle, whatever IRQEN says. */
        uint8_t v = (uint8_t)(p->IRQST ^ 0xFF);
        if (sdo_idle(p)) v &= (uint8_t)~IRQ_SEROC; else v |= IRQ_SEROC;
        return v;
    }
    case R_SKSTAT: return skstat_read(p);
    case R_KBCODE: return p->KBCODE;
    case R_SERIN:  return p->SERIN;
    default:
        /* POT0-7 share offsets 0x00-0x07 with AUDF1-4/AUDC1-4's write
         * side; on the read side they are the only registers there. */
        if (a <= R_POT0 + 7) {
            /* A loading register read on a clock the counter steps shows
             * the old and new counts ANDed (HRM 5.9, "Reading live
             * counters"); otherwise the register. */
            if (p->pot_stepped && (p->pot_load & (1u << a)))
                return (uint8_t)(p->pot_counter & p->pot_counter_prev);
            return p->POT[a];
        }
        return 0xFF;
    }
}

/* Keyboard: see keyboard_scan_step() - every key reaches KBCODE through
 * the chip's own matrix scanner (D19 removed the host event shortcut). */

/* ------------------------------------------------------------------ */
/* Serial port                                                         */
/* ------------------------------------------------------------------ */
/* Each direction is a ten-stage shift register (start bit, eight data bits
 * LSB first, stop bit) clocked by a toggle on a timer's pulses, so a bit is
 * two pulses.  SKCTL bits 4..6 pick the clocks: the receiver takes timer 4's
 * toggle unless bits 5 and 4 are both clear (BCLK), the transmitter timer 2's
 * with bits 6 and 5 set, timer 4's with either alone, BCLK with both clear.
 * ad_pokey_serial_clock() drives the BCLK pin.
 *
 * Transmit: the shifter takes the data register at its next bit clock and
 * that load is the "output data needed" event (IRQ bit 4).  A second SEROUT
 * during a frame waits in the data register and loads straight after, so a
 * stream is gapless.  "Transmission finished" (IRQ bit 3) is the state
 * machine's idle level, see sdo_idle().
 *
 * Receive: the line is sampled on the receive clock.  A start bit found at a
 * sample starts the frame; the stop bit's sample ends it through the sdiQ1
 * chain: SERIN takes the byte, the input IRQ (bit 5) fires, and if that IRQ
 * was still pending the overrun latch sets.  Asynchronous mode (SKCTL bit 4)
 * holds timers 3+4 in reset until the line falls (timers_running()).  SKSTAT's
 * busy bit is NOT sdiQ1 and its data bit is the line one clock late.  The line
 * comes from a host (ad_pokey_serial_line()) or from the byte source below.
 * Two-tone and force break act on the output cell's level (sdo_line()); IO and
 * clock callbacks expose the pins to the host. */

/* D39-D41 and F-B3 (Lane A): the block below is die/serial.c stage for stage.
 * The comparison with the die (F-B1, F-B3..F-B9, F-B12, F-B14..F-B18) showed
 * that the borrow-counting receiver and transmitter differ from it in every
 * timing that depends on the two clock dividers, so the dividers, both state
 * machines, both shift registers and the async hold latch are now the die's
 * own stages, evaluated once per clock in phase 1 then phase 2.  Field names
 * in ad_ser_stages are the die's node names.  Crops: die/serial.c's CROP_*.
 *
 * Time: the step of clock n is phase 1 and phase 2 of die cycle n.  A register
 * write on cycle w reaches its latch in phase 1 of w+1 (die/bus.c Cell 22),
 * which is the next step reading p->SKCTL / p->SEROUT.  A pin change at n is
 * sampled by a "2" stage in phase 2 of n, after this step ran, so the step of
 * n+1 takes it first (si_b, bt below).  A core timer retirement in the advance
 * to n is the die's Timer line high from phase 2 of n-1 through phase 1 of n. */

enum { SER_FRAME_BORROWS = 20 };     /* the byte source's frame on the line */

static int sdi_timer(const ad_pokey *p)
{
    return (p->SKCTL & 0x30) ? 2 : -1;
}

/* IRQST bit 3 (SEROC) follows the SHIFT REGISTER's state machine only - a byte
 * merely waiting in SEROUT does not clear it.  HRM 5.6: "The serial output
 * complete IRQ (IRQEN/ST bit 3) is asserted whenever the output shift register
 * is idle".  sdo_busy is NOT sdoQ1 (die: nIrqst_3 = "1"(sdoFinish)). */
static bool sdo_idle(const ad_pokey *p)
{
    return !p->sdo_busy;
}

/* Where a byte-source frame sits with `left` borrows still to go: two borrows
 * to a bit cell, cell 0 the start bit, 1..8 the data bits LSB first, 9 the stop. */
static bool frame_line_level(uint8_t byte, uint32_t left)
{
    const uint32_t bit = (SER_FRAME_BORROWS - left) / 2;
    if (bit == 0) return false;                      /* start bit */
    if (bit >= 9) return true;                       /* stop bit */
    return ((byte >> (bit - 1)) & 1u) != 0;
}

/* The internal data level at the shifter's output cell (Cell 16's Q; F-B3:
 * a load lands there in its ssoLoad cycle, a shift three clocks after its
 * sdoClock).  HRM 5.6: force break selects the zero-bit tone in two-tone mode
 * and forces DATA OUT low otherwise; the shifter keeps running underneath. */
static bool sdo_line(const ad_pokey *p)
{
    if (p->SKCTL & SK_BREAKEN)
        return false;
    return (p->ss.soQ & 1u) != 0;
}

static uint8_t skstat_read(const ad_pokey *p)
{
    uint8_t v = ST_ALWAYS_ONE;
    if (!(p->st_latch & ST_FRAME))   v |= ST_FRAME;
    if (!(p->st_latch & ST_OVERRUN)) v |= ST_OVERRUN;
    if (!(p->st_latch & ST_KBERR))   v |= ST_KBERR;
    /* D39, F-B7: bit 4 is siDelay, the line through the "2" and "1" stages
     * (CROP_SID), so one clock late; no serial clock or setting touches it
     * (HRM 5.6, "Direct input"). */
    if (!p->ss.siDelay)              v |= ST_SERIN_DATA;
    if (!p->kb_shift)                v |= ST_SHIFT;
    if (!p->kb_down)                 v |= ST_KEYBD;
    if (!p->sdi_busy)                v |= ST_SERIN_BUSY;
    return v;
}

/* The internal byte -> line source: a host model of the transmitter, not die
 * logic.  A host that only has whole bytes hands one over (serial_in /
 * ad_pokey_serial_receive) and this walks it onto the line, on the clock the
 * frame started on: timer 4's pulses (two to a bit cell, the die shim's rule),
 * or, started with BCLK selected, one bit cell per rising BCLK, half a cycle
 * before the falling edge the die samples on.  A transmitter finishes on its
 * own clock, so a timer frame runs on if the select moves to BCLK; a BCLK frame
 * whose select moves to a timer goes over to timer 4, and one whose BCLK simply
 * stops waits for it.  A host that shifts its own bits uses
 * ad_pokey_serial_line() instead and this stands aside.
 *
 * serial_in is asked only when a byte could start: receiver and source idle,
 * on a timer 4 pulse, on the clock after a rising BCLK (never from inside
 * ad_pokey_serial_clock()), and in the async hold, where timer 4 is stopped,
 * once per timer 4 period, at most SDI_POLL_HELD clocks apart. */
enum { SDI_POLL_HELD = 64 };

static void sdi_source_offer(ad_pokey *p, uint8_t data)
{
    p->sdi_src_busy = true;
    p->sdi_src_byte = data;
    p->sdi_src_left = SER_FRAME_BORROWS;
    p->sdi_line_in  = 0;                 /* the start bit, from this cycle on */
    p->ss.src_from  = p->cycles + 2;
    p->ss.src_bclk  = !(p->SKCTL & 0x30);
    p->ss.settle    = SER_SETTLE;
}

/* `done`: the receiver's setSdiCompl at the end of the last clock.  In async
 * mode timers 3+4 stop there, so a twentieth pulse may never come; the line is
 * already in its stop bit, so the frame ends. */
static void sdi_source_step(ad_pokey *p, uint8_t t4, uint8_t done)
{
    if (!p->sdi_src_busy || p->sdi_host_line) return;
    if (t4 && (!p->ss.src_bclk || (p->SKCTL & 0x30)) &&
        p->cycles >= p->ss.src_from && p->sdi_src_left)
        --p->sdi_src_left;
    if (p->sdi_src_left == 0 || (p->sdi_src_left <= 2 && done)) {
        p->sdi_src_busy = false;
        p->sdi_src_left = 0;
        p->sdi_line_in  = 1;
    } else {
        p->sdi_line_in = frame_line_level(p->sdi_src_byte, p->sdi_src_left) ? 1 : 0;
    }
}

/* BCLK with the receive clock on it: one bit cell per rising edge.  The line
 * moves now, half a BCLK cycle before the falling edge that samples it. */
static void sdi_source_bclk(ad_pokey *p)
{
    if (p->sdi_host_line || !p->rng_enabled || (p->SKCTL & 0x30))
        return;
    if (p->sdi_src_busy && p->ss.src_bclk) {
        p->sdi_src_left = p->sdi_src_left > 2 ? p->sdi_src_left - 2 : 0;
        if (p->sdi_src_left == 0) {
            p->sdi_src_busy = false;
            p->sdi_line_in  = 1;
        } else {
            p->sdi_line_in = frame_line_level(p->sdi_src_byte, p->sdi_src_left) ? 1 : 0;
        }
    }
    p->ss.bclk_poll = 1;                /* serial_step() asks on the next clock */
}

/* Is this a clock on which a byte could start?  held: the async hold's turn. */
static inline bool sdi_poll_due(const ad_pokey *p, uint8_t t4, uint8_t held)
{
    return ((p->SKCTL & 0x30) ? (t4 || held) : p->ss.bclk_poll) &&
           p->rng_enabled && !p->sdi_host_line && !p->sdi_src_busy && !p->sdi_busy &&
           p->host && p->host->serial_in;
}

static void sdi_poll(ad_pokey *p)
{
    const int b = p->host->serial_in(p->host->ctx);
    if (b >= 0)
        sdi_source_offer(p, (uint8_t)b);
}

/* Power-up: as die/serial.c rest_preset(): Init, clock select 000, both state
 * machines idle, the output cell at the stop bit, the input register all ones.
 * The BCLK and SID chains rest at what their pads show: a host that drives a
 * pin goes on driving it through a chip reset, which must not read as an edge. */
static void ser_stages_reset(ad_pokey *p)
{
    ad_ser_stages *const s = &p->ss;
    const uint8_t driven = s->ext_driven;
    memset(s, 0, sizeof *s);
    s->ext_driven = driven;
    {
        const uint8_t pad = bclk_pad(p), line = p->sdi_line_in;
        s->bt = pad; s->b1 = (uint8_t)!pad; s->x2 = pad; s->x2c = pad;
        s->sdib = pad; s->sdic = (uint8_t)!pad;
        s->selq = (uint8_t)!pad; s->selr = (uint8_t)!pad; s->selrb = pad;
        s->siDelay = (uint8_t)!line; s->sd = line;
        s->sd1 = (uint8_t)!line; s->sd1c = (uint8_t)!line;
    }
    s->lw = 1; s->rl1 = 1;
    s->oH1 = 1; s->oH3 = 1; s->oH5 = 1; s->oTr = 1; s->oRecm = 1;
    s->oSc = 1; s->oQ1 = 1; s->oDlA = 1; s->oDl = 1;
    s->soA = 1; s->soQ = 1;
    s->iH1 = 1; s->iH3 = 1; s->iTr = 1; s->iRecm = 1;
    s->c1 = 1; s->c3 = 1;
    s->iSc = 1; s->iQ1 = 1; s->S = 1;
    s->siA = 0x3FF; s->siQ = 0x3FF;
}

/* Cells 15 / 16 / 17 (CROP_SSO): node A takes Shift, REC or LOAD; Q follows A
 * while Transfer is open.  LOAD: Cell 16 to ground, Cell 17 to supply. */
static void ser_out_shift(ad_ser_stages *s, uint8_t serout)
{
    const uint8_t rec = (uint8_t)(s->oRecm && !s->oLoad);   /* ssoLoad: X, direct */
    if (s->oLoad)     s->soA = (uint16_t)(0x200u | ((unsigned)serout << 1));
    else if (s->oSh)  s->soA = (uint16_t)(s->soQ >> 1);
    else if (rec)     s->soA = s->soQ;
    if (s->oTr)       s->soQ = s->soA;
}

/* Cell 25 + nine Cell 17 (CROP_SSI): Shift takes the left neighbour (Cell 25:
 * si.d = NOT siDelay), SET drives the nine Cell 17 to supply. */
static void ser_in_shift(ad_ser_stages *s)
{
    const uint8_t rec = (uint8_t)(s->iRecm && !s->iSet);    /* ssiSet: X, direct */
    if (s->iSh)       s->siA = (uint16_t)((s->siQ >> 1) | ((unsigned)!s->siDelay << 9));
    else if (rec)     s->siA = s->siQ;
    if (s->iSet)      s->siA |= 0x1FFu;
    if (s->iTr)       s->siQ = s->siA;
}

/* The resyncSerClk latch (CROP_RSC): rs = NOR(t2g, NOT Skctls_4, lw),
 * lw = NOR(rs, rsc.in2).  D41: set only through rsc.in2 on an sdiQ1 clock;
 * no Init input (F-B15), so entry waits for a sample (F-B8, F-B9). */
static void ser_hold_settle(ad_ser_stages *s, uint8_t t2g, uint8_t ns4)
{
    for (int i = 0; i < 3; ++i) {
        s->rs = (uint8_t)!(t2g | ns4 | s->lw);
        s->lw = (uint8_t)!(s->rs | s->in2);
    }
}

/* The data-loaded latch (CROP_DLAT): A = NOR(AddrDw, B), B = NOR(A, Init,
 * setSdoCompl).  A SEROUT write takes A low. */
static void ser_dl_settle(ad_ser_stages *s, uint8_t dw, uint8_t init, uint8_t set)
{
    for (int i = 0; i < 3; ++i) {
        s->oDlA = (uint8_t)!(dw | s->oDlB);
        s->oDlB = (uint8_t)!(s->oDlA | init | set);
    }
}

static void serial_stages(ad_pokey *p, uint8_t t4, uint8_t t2)
{
    ad_ser_stages *const s = &p->ss;
    const uint8_t sk = p->SKCTL;
    const uint8_t s4 = (sk >> 4) & 1, s5 = (sk >> 5) & 1, s6 = (sk >> 6) & 1;
    const uint8_t init = (sk & 3) == 0;
    const uint8_t bsel = !(s4 | s5);            /* NOR(Skctls_4, Skctls_5) */
    const uint8_t rst = bsel && !s6;            /* the toggles' R: select 000 */
    const uint8_t was_setI = s->setI;
    const uint8_t in2_old = s->in2;
    /* the pins as phase 2 of the last clock sampled them */
    const uint8_t si_b = p->sdi_line_in;
    s->bt = (uint8_t)(bclk_pad(p) & !s->bg);

    /* ---- phase 1 ---- */

    /* What phase 2 of the last clock put in the IRQ and SKSTAT latches shows
     * now.  D39, F-B1: bit 4 = setSdoCompl ("1" of ssoLoad), then the latch. */
    if (s->skres) { --s->skres; s->pendF = s->pendV = 0; }
    if (s->pendO) fire_irq(p, IRQ_SEROR);
    if (s->pendF) p->st_latch |= ST_FRAME;
    if (s->pendV) p->st_latch |= ST_OVERRUN;
    if (s->pendI) fire_irq(p, IRQ_SERIN);
    s->pendO = s->pendI = s->pendV = s->pendF = 0;

    /* F-B7: siDelay = "1" of the "2" stage on the line */
    s->siDelay = (uint8_t)!si_b;

    /* D41: the hold latch.  t2g is the line's falling edge at siDelay
     * (NOR "2"("1"(sd), sd: X)); it releases the latch. */
    s->sd1 = (uint8_t)!s->sd;
    ser_hold_settle(s, (uint8_t)!(s->sd1c | s->sd), (uint8_t)!s4);
    s->rl1 = (uint8_t)!s->rs;                   /* reload_build "1" */

    /* D39, F-B14: two toggles, each flipping on EVERY pulse of its timer
     * whatever the select; R = select 000 only; timer 4's is preset by the
     * hold (P = resyncSerClk).  Cell 2 (CROP_TOG): s samples D or Q in phase
     * 2 while Timer is high, Q takes it in phase 1. */
    s->q4 = (uint8_t)(((t4 ? !s->q4 : s->q4) | s->rs) & !rst);
    s->q2 = (uint8_t)((t2 ? !s->q2 : s->q2) & !rst);
    const uint8_t tog4 = (uint8_t)!s->q4, tog2 = (uint8_t)!s->q2;
    s->b1 = (uint8_t)!s->bt;
    const uint8_t xm = bsel ? s->b1 : tog4;     /* CROP_BCLK */

    /* The edge detectors (CROP_SEL): a falling x2 makes sdiClock, a falling
     * q makes sdoClock - including a fall made by an SKCTL write that moves
     * the mux (D39, F-B12; at a write on the toggle's own cycle this follows
     * the die's settle order: a race, see the D-entry). */
    s->x2c = s->x2;
    s->sdiClock = (uint8_t)!(s->x2 | s->sdic);
    s->sdib = s->x2;
    s->sdoClock = (uint8_t)!(s->selq | s->selrb);
    s->selr = s->selq;

    /* output control column (CROP_CTL) */
    s->oH1 = (uint8_t)!s->oG;
    const uint8_t n1 = (uint8_t)!s->oH1;
    s->oSh = (uint8_t)!s->oH3;
    s->oK5 = (uint8_t)!s->oH5;
    const uint8_t setO = s->oLoad;              /* setSdoCompl */
    s->pendO = setO;
    ser_out_shift(s, p->SEROUT);
    if (s->oLoad) p->sdo_byte = p->SEROUT;
    s->oEmpty = (s->soQ & 0x3FEu) != 0;         /* the wired NOR, "1" */
    s->oQ1 = (uint8_t)(s->oSc | init);          /* Cell 2, P = Init */
    ser_dl_settle(s, s->dw, init, setO);
    s->dw = 0;
    s->oDl = (uint8_t)!s->oA2;
    p->sdo_busy = !s->oQ1;
    if (s->oDone) {
        /* A frame ended on the last clock's sdoClock (see the PLA below): one
         * serial_out per byte, also when the next byte loaded on that same
         * edge and sdo_busy never fell.  A frame Init abandons never gets
         * here.  The order is the old core's: the byte, then "finished" if
         * the shifter stayed idle; a next byte's IRQ 4 lands a clock later. */
        const bool idle = s->oDone == 2;
        s->oDone = 0;
        if (p->host && p->host->serial_out)
            p->host->serial_out(p->host->ctx, s->oDoneByte);
        if (idle && (p->IRQEN & IRQ_SEROC) && p->host && p->host->raise_irq)
            p->host->raise_irq(p->host->ctx, IRQ_SEROC);
    }
    p->sdo_pending = !s->oDlA;
    p->sdo_idle_level = (s->soQ & 1u) != 0;

    /* input control column and chain (CROP_ICTL, CROP_ICHAIN) */
    s->iSh = (uint8_t)!s->iH1;
    s->iK = (uint8_t)!s->iH3;
    s->c2 = (uint8_t)!s->c1;
    s->Ld = (uint8_t)!s->c3;
    s->setI = s->sdiLoad;                       /* setSdiCompl */
    if (s->setI) {
        s->pendI = 1;
        /* sdiOvrun = NAND(setSdiCompl, nIrqst_5): IRQ 5 still pending now */
        s->pendV = (p->IRQST & IRQ_SERIN) != 0;
    }
    s->pendF = s->feF1;                         /* setFramerr */
    ser_in_shift(s);
    if (s->sdiLoad) p->SERIN = (uint8_t)(s->siQ >> 1);
    s->S = (uint8_t)((s->siQ >> 9) & 1u);       /* sdiStopBit */
    s->B = (uint8_t)!(s->siQ & 1u);             /* sdinStartBit */
    s->iQ1 = (uint8_t)(s->iSc | init);          /* Cell 2, P = Init */
    p->sdi_busy = !s->iQ1;                      /* D40, F-B4: SKSTAT bit 1 */

    /* ---- phase 2 ---- */

    s->x2 = (uint8_t)!xm;
    s->bg = (uint8_t)!(s->x2c | s4 | bsel);     /* BCLK pull-down */
    s->sdic = (uint8_t)!s->sdib;
    s->selq = s6 ? (s5 ? tog2 : tog4) : (s5 ? tog4 : s->b1);   /* CROP_MUX */
    s->selrb = (uint8_t)!s->selr;

    /* SERIAL DATA OUT PLA (CROP_PLA) and the shifter's controls */
    {
        const uint8_t q1 = s->oQ1, dl = s->oDl, e = s->oEmpty;
        const uint8_t r1 = q1 && !dl, r2 = !q1 && e, r3 = !dl && !e;
        const uint8_t d1 = !(r1 | r2 | r3);
        const uint8_t was_tr = s->oTr;
        /* The state machine busy, the shifter empty, an sdoClock: this frame
         * is over.  dl: nothing waiting, so it goes idle; else r3 loads. */
        if (s->sdoClock && !q1 && !e) {
            s->oDone = dl ? 2 : 1;
            s->oDoneByte = p->sdo_byte;
        }
        s->oH3 = (uint8_t)!n1;
        s->oH5 = (uint8_t)!s->oSh;
        s->oTr = (uint8_t)!(s->oSh | n1);
        s->oRecm = (uint8_t)!(s->oK5 | s->oSh | n1);
        s->oLoad = (uint8_t)((r1 | r3) && s->sdoClock);
        s->oG = (uint8_t)(r2 && s->sdoClock);
        s->oSc = s->sdoClock ? d1 : q1;
        ser_out_shift(s, p->SEROUT);            /* F-B3: load open, shift +3 */
        if (s->oLoad) {
            p->sdo_byte = p->SEROUT;
            p->sdo_left = SER_FRAME_BORROWS;
        } else if (s->oTr && !was_tr && p->sdo_left > 2) {
            p->sdo_left -= 2;                   /* a shift landed */
        }
        ser_dl_settle(s, 0, init, setO);
        s->oA2 = (uint8_t)!s->oDlA;
    }

    /* SERIAL DATA IN PLA (CROP_IPLA) and the receiver's controls.  D40: the
     * receiver moves only on its sample clock, through the sdiQ1 chain:
     * F-B4 / F-B17 (a start is taken at a sample, a mark there drops it),
     * F-B5 (frame end after the chain), F-B16 (the die's divider phase). */
    {
        const uint8_t S = s->S, B = s->B, Q = s->iQ1;
        const uint8_t r1 = !S && Q, r2 = !B && !Q, r3 = S && B && !Q;
        const uint8_t r4 = !S && B && !Q, r5 = S && Q;
        const uint8_t d1 = !(r1 | r2);
        s->iH1 = (uint8_t)!s->sdiClock;
        s->iH3 = (uint8_t)!s->iSh;
        s->iTr = (uint8_t)!(s->iSh | s->sdiClock);
        s->iRecm = (uint8_t)!(s->iK | s->iSh | s->sdiClock);
        s->c1 = (uint8_t)!s->iK;
        s->c3 = (uint8_t)!s->c2;
        s->sdiLoad = (uint8_t)((r3 | r4) && s->Ld);
        s->iSet = (uint8_t)(r1 && s->Ld);
        s->feF1 = (uint8_t)(r4 && s->Ld);
        s->in2 = (uint8_t)((r3 | r5) && s->Ld);     /* D41: the hold's only set */
        s->iSc = s->Ld ? d1 : Q;
        ser_in_shift(s);
        /* D40: a read in the phase 2 that loads SERIN: the read line is
         * precharged and only ever pulled low, so the old byte's zeros have
         * already discharged it and the die reads old AND new.  The whole new
         * byte is in from phase 1 of the next clock (above).  A same-phase
         * race; this follows the die. */
        if (s->sdiLoad) p->SERIN &= (uint8_t)(s->siQ >> 1);
    }

    /* the hold latch again, then reload34 ("2" of its "1").  D47, a race the
     * drawing cannot rank: a line edge whose t2g pulse falls in the same phase
     * as the frame's rsc.in2 pulse.  Real chip (HiassofT's logic-analyser tests,
     * third_party/atariage_irq_thread): a start bit at cycle 140 of a divisor 0
     * frame is missed, so t2g falls first and the latch stays held.  So: the
     * new t2g against the old in2, then the new in2. */
    {
        const uint8_t in2_new = s->in2;
        s->sd1c = s->sd1;
        s->sd = (uint8_t)!s->siDelay;
        s->in2 = in2_old;
        ser_hold_settle(s, (uint8_t)!(s->sd1c | s->sd), (uint8_t)!s4);
        s->in2 = in2_new;
        ser_hold_settle(s, (uint8_t)!(s->sd1c | s->sd), (uint8_t)!s4);
    }
    {
        const uint8_t was = s->rl2;
        s->rl2 = (uint8_t)!s->rl1;
        if (s->rl2 && !was) {
            /* D41, F-B8: reload34 forces the borrow NOR u low from this phase.
             * A pulse whose u is already through its "1" stage (Timer4 high
             * now, retiring next clock: delay 1) still happens; one whose u
             * would form in this phase or later never does. */
            if ((p->timer_irq_pending & timer_irq_bit(2)) && p->timer_irq_delay[2] >= 2) {
                p->timer_irq_pending &= (uint8_t)~timer_irq_bit(2);
                p->timer_irq_delay[2] = 0;
            }
        } else if (!s->rl2 && was) {
            /* D41, F-B6 / F-B18: reload34 falls in phase 2 of this clock, as
             * after a STIMER written three clocks ago (Resync Timers falls in
             * phase 2 of write + 3): the counters are at the end of that
             * reload now, the same state advance_clock()'s reload leaves.
             * D45: reload34 is NOR(this chain, Resync Timers) inverted, so a
             * STIMER still in its reload keeps it up until write + 3: the
             * timers then finish that reload instead. */
            const uint64_t resync_end = p->stimer_seen ? p->stimer_last + 3 : 0;
            const uint8_t left = p->cycles < resync_end ? (uint8_t)(resync_end - p->cycles) : 0;
            for (int w = 2; w <= 3; ++w) {
                rearm_timer(p, w);
                if (left) {
                    p->timer_reload_delay[w] = left;
                    continue;
                }
                if (timer_fast_clock(p, w)) p->tcnt[w] -= 3;
                p->timer_reload_delay[w] = 0;
            }
            s->poll_wait = 0;                   /* the next hold asks at once */
        }
    }

    /* ---- the pins' view, and the host's byte source ---- */
    p->clock_out_phase = (uint8_t)!s->selr;     /* OCLK pad, pulled down by r */
    sdi_source_step(p, t4, was_setI);
}

static AD_NOINLINE void serial_step_live(ad_pokey *p, uint8_t timer_completed);

/* Every arcade board, nearly every clock: no serial clock selected, every stage
 * at rest (so the async hold is off too), no byte source, the line still. */
static void serial_step(ad_pokey *p, const uint32_t *borrows, uint8_t timer_completed)
{
    (void)borrows;
    if (!p->ss.settle && !(p->SKCTL & 0x70) && !p->sdi_src_busy &&
        p->sdi_line_in != p->ss.siDelay)
        return;
    serial_step_live(p, timer_completed);
}

static AD_NOINLINE void serial_step_live(ad_pokey *p, uint8_t timer_completed)
{
    ad_ser_stages *const s = &p->ss;
    const uint8_t t4 = (timer_completed & IRQ_TIMR4) != 0;
    const uint8_t t2 = (timer_completed & IRQ_TIMR2) != 0;
    const bool line_moved = p->sdi_line_in != (uint8_t)!s->siDelay;
    /* No pulse into a live toggle, the line still, every stage at rest, no
     * byte source walking: nothing can change, so take it in a few
     * instructions.  Every arcade board is here all the time, a chip with a
     * serial clock selected between its timer pulses.  An installed serial_in
     * does not change that: it is only asked when a byte could start.
     * Timer 4's toggle feeds a mux in every select but 000 (where it is held
     * reset); timer 2's only with bits 6 and 5 set.  In the other selects a
     * timer 2 pulse just flips its toggle (F-B14) and nothing reads it.
     * The clock pins cannot move here either: their sources change only in
     * serial_stages(), an SKCTL write or a BCLK call, each of which reports.
     * A byte source moves only on a timer 4 pulse it counts or a BCLK call. */
    const bool pulse_live =
        (t4 && ((p->SKCTL & 0x70) || (p->sdi_src_busy && !s->src_bclk))) ||
        (t2 && (p->SKCTL & 0x60) == 0x60);
    /* The hold's turn to ask serial_in: once per timer 4 period, capped. */
    uint8_t held = 0;
    if (s->rl2) {
        if (s->poll_wait) {
            --s->poll_wait;
        } else {
            const uint32_t period = p->divisor[timer_channel(2)];
            held = 1;
            s->poll_wait = (uint8_t)((period && period < SDI_POLL_HELD ? period : SDI_POLL_HELD) - 1);
        }
    }
    if (!s->settle && !line_moved && !pulse_live) {
        if (t2 && (p->SKCTL & 0x70))
            s->q2 = (uint8_t)!s->q2;
        if (held && sdi_poll_due(p, 0, 1))
            sdi_poll(p);
        return;
    }
    if (line_moved || pulse_live)
        s->settle = SER_SETTLE;
    else if (s->settle)
        --s->settle;
    serial_stages(p, t4, t2);
    if (sdi_poll_due(p, t4, held))
        sdi_poll(p);
    s->bclk_poll = 0;
    notify_clocks(p, false);
}

/* The BCLK pin.  The level is sampled by the chain's "2" stage on the clocks
 * that follow, so an edge needs machine time to act (die: BCLK -> b1 -> mux ->
 * edge detector); two calls with no advance between them leave only the last
 * level.  Output moves on a rising BCLK (q = NOT BCLK falling), input samples
 * on a falling one (x2 = BCLK falling), as drawn (CROP_BCLK, CROP_SEL).  Until
 * the first call the pin is at its pull-up, high, so a first call of 1 is not
 * an edge.  The IRQ and SOD pads move on the clocks after (D42, D43). */
void ad_pokey_serial_clock(ad_pokey *p, int high)
{
    const uint8_t was = bclk_pad(p), level = high ? 1 : 0;
    p->ss.ext_driven = 1;               /* from here the host, not the pull-up */
    p->external_clock = level;
    if (level == was) return;
    p->ss.settle = SER_SETTLE;
    notify_clocks(p, false);
    if (level)
        sdi_source_bclk(p);
}

/* A byte from the host, outside the serial_in() poll: POKEY shifts it onto
 * the input line itself.  Dropped if a frame is already on the line, if the
 * host has taken the line over with ad_pokey_serial_line(), or if there is no
 * receive clock to shift it with. */
void ad_pokey_serial_receive(ad_pokey *p, uint8_t data)
{
    if (!p->rng_enabled || p->sdi_host_line || p->sdi_src_busy || p->sdi_busy || sdi_timer(p) < 0)
        return;
    sdi_source_offer(p, data);
}

/* Drive the serial input line directly, for a host that shifts its own bits.
 * From the first call POKEY stops synthesising the line from whole bytes; the
 * receiver reads what the host puts here, and so does SKSTAT bit 4, one clock
 * later (D39, F-B7) - "even if all clocks are stopped" (HRM 5.6, "Direct
 * input"), which is the case acid800 pokey_serdirect measures. */
void ad_pokey_serial_line(ad_pokey *p, int mark)
{
    p->sdi_host_line = 1;
    p->sdi_line_in   = mark ? 1u : 0u;
    p->ss.settle     = SER_SETTLE;
}

/* ------------------------------------------------------------------ */
/* Audio                                                               */
/* ------------------------------------------------------------------ */
/* Cycle audio: ad_pokey_advance() integrates the DAC level over every
 * half clock into a sample queue at sys_freq (cycle_audio_sample() and
 * friends below); ad_pokey_audio_read()/ad_pokey_render() drain it. */

/* Drop queued PCM and the integrator/DC-tracker state; the oscillators,
 * latches and registers are untouched. */
static void audio_queue_clear(ad_pokey *p)
{
    p->audio_phase = p->audio_dropped = 0;
    p->audio_area = 0;
    p->audio_head = p->audio_count = 0;
    p->audio_dc = 0;
}

/* The playback stage after the DAC curve: a one-pole DC block at dc_hz
 * (0 = none, the unipolar DAC signal) and a gain, both at sys_freq. */
/* Configuration time only: the two doubles become fixed-point constants
 * here, and nothing downstream touches floating point again.  gain is
 * capped at 4096x so the Q16 product in cycle_audio_integrate() cannot
 * overflow 64 bits. */
static void audio_playback_config(ad_pokey *p, double dc_hz, double gain)
{
    if (!(isfinite(gain) && gain >= 0)) gain = 1.0;
    if (gain > 4096.0) gain = 4096.0;
    p->audio_gain = (uint32_t)(gain * 65536.0 + 0.5);

    double decay = isfinite(dc_hz) && dc_hz > 0 ?
        exp(-6.283185307179586 * dc_hz / p->sys_freq) : 1.0;
    p->audio_dc_alpha = (uint32_t)((1.0 - decay) * 1073741824.0 + 0.5); /* Q30 */
}

void ad_pokey_audio_clear(ad_pokey *p)
{
    audio_queue_clear(p);
}

void ad_pokey_set_measured_audio(ad_pokey *p, double dc_hz, double gain)
{
    audio_playback_config(p, dc_hz, gain);
    audio_queue_clear(p);
}

uint32_t ad_pokey_audio_available(const ad_pokey *p) { return p->audio_count; }
uint64_t ad_pokey_audio_overruns(const ad_pokey *p) { return p->audio_dropped; }

int ad_pokey_audio_read(ad_pokey *p, int16_t *dst, int n)
{
    if (!dst || n <= 0) return 0;
    if ((uint32_t)n > p->audio_count) n = (int)p->audio_count;
    for (int i = 0; i < n; ++i) {
        dst[i] = p->audio_queue[p->audio_head];
        p->audio_head = (p->audio_head + 1) & (AD_POKEY_AUDIO_CAPACITY - 1);
    }
    p->audio_count -= n;
    return n;
}

/* The DAC level for the current channel outputs, latches and volumes:
 * each channel whose output is high adds its AUDC volume's weight (the
 * four measured bit drops .12/.26/.56/1.12 V in .02 V units, summed per
 * nibble), and the shared curve turns the total into PCM. */
static int32_t cycle_audio_level(const ad_pokey *p)
{
    static const uint8_t weights[16] = {
        0,6,13,19,28,34,41,47,56,62,69,75,84,90,97,103
    };
    unsigned sum = 0;
    for (int i = 0; i < 4; ++i) {
        uint8_t bit = p->out[i];
        if (i < 2) bit ^= p->highpass_latch[i];
        if (p->AUDC[i] & AUDC_VOLONLY) bit = 1;
        if (bit) sum += weights[p->AUDC[i] & AUDC_VOLMASK];
    }
    return p->dac_table[sum];
}

static void audio_level_refresh(ad_pokey *p)
{
    p->audio_level = cycle_audio_level(p);
}

void ad_pokey_set_dac_table(ad_pokey *p, const int16_t *table)
{
    p->dac_table = table ? table : g_dac_curve;
    audio_level_refresh(p);
    audio_queue_clear(p);
}

/* Integrate `level` over `halves` half clocks into the sample queue.
 * Integration runs in half clocks, as the high-pass delay counts them. Each
 * half clock contributes sample_rate units to a 2*clock_hz sample. */
static void cycle_audio_integrate(ad_pokey *p, int32_t level, uint32_t halves)
{
    const uint64_t sample_span = (uint64_t)p->base_clock * 2;
    uint64_t remaining = (uint64_t)halves * p->sys_freq;
    while (remaining) {
        uint64_t span = sample_span - p->audio_phase;
        if (span > remaining) span = remaining;
        p->audio_area += (int64_t)level * (int64_t)span;
        p->audio_phase += span;
        remaining -= span;
        if (p->audio_phase == sample_span) {
            /* The bias rides through the nonlinear DAC and the integration;
             * only the playback stage removes DC and scales gain.  All
             * fixed point: raw is the sample mean in Q16.16 (rounded,
             * |area| <= 32767 * span so area * 65536 fits int64), the DC
             * tracker is a one-pole with its coefficient in Q30, and the
             * gain is Q16.16.  The result rounds to the nearest PCM step. */
            int64_t raw = p->audio_area * 65536;
            raw = raw >= 0 ? (raw + (int64_t)(sample_span >> 1)) / (int64_t)sample_span
                           : -((-raw + (int64_t)(sample_span >> 1)) / (int64_t)sample_span);
            int64_t diff = raw - p->audio_dc;
            int64_t output = (diff * (int64_t)p->audio_gain) >> 16;   /* Q16.16 */
            p->audio_dc += (diff * (int64_t)p->audio_dc_alpha) >> 30;
            output = (output + 32768) >> 16;                           /* to PCM */
            if (output > 32767) output = 32767;
            if (output < -32768) output = -32768;
            int64_t value = output;
            if (p->audio_count == AD_POKEY_AUDIO_CAPACITY) {
                p->audio_head = (p->audio_head + 1) & (AD_POKEY_AUDIO_CAPACITY - 1);
                --p->audio_count;
                ++p->audio_dropped;
            }
            p->audio_queue[(p->audio_head + p->audio_count++) & (AD_POKEY_AUDIO_CAPACITY - 1)] = (int16_t)value;
            p->audio_area = 0;
            p->audio_phase = 0;
        }
    }
}

/* One half clock of audio: integrate the current level, then retire the
 * high-pass delays (six half clocks from the filter clock's raw borrow). */
static void cycle_audio_sample(ad_pokey *p)
{
    cycle_audio_integrate(p, p->audio_level, 1);
    bool changed = false;
    for (int i = 0; i < 2; ++i)
        if (p->highpass_delay[i] && --p->highpass_delay[i] == 0) {
            changed |= p->highpass_latch[i] != p->out[i];
            p->highpass_latch[i] = p->out[i];
        }
    if (changed) audio_level_refresh(p);
}

/* One clock of the poly counters and the noise histories the channel
 * outputs sample at their borrows.  Bit N of each history is what
 * channel N+1 sees: the die delays all three poly outputs one clock per
 * channel. */
static void cycle_audio_noise_clock(ad_pokey *p)
{
    p->noise4_history = (uint8_t)((p->noise4_history << 1) | (p->p4 & 1u));
    p->noise5_history = (uint8_t)((p->noise5_history << 1) | (p->p5 & 1u));
    p->noise917_history = (uint8_t)((p->noise917_history << 1) | (p->rng.l9 & 1));
}

static inline void cycle_audio_step(ad_pokey *p, const uint32_t *borrows)
{
    cycle_audio_noise_clock(p);
    bool changed = false;

    /* Four-clock borrow-to-toggle pipeline (see audio_pipe in c012294.h). */
    const uint32_t raw = (borrows[0] & 1u) | (borrows[1] & 1u) << 1 | (borrows[2] & 1u) << 2 | (borrows[3] & 1u) << 3;
    p->audio_pipe = ((p->audio_pipe << 4) | raw) & 0xFFFFFu;
    const uint32_t due = (p->audio_pipe >> 16) & 0xFu;

    /* STIMER's output reset, three clocks after the write. */
    if (p->audio_reset_delay && --p->audio_reset_delay == 0) {
        for (int i = 0; i < 4; ++i) { changed |= p->out[i] != 1; p->out[i] = 1; }
    }

    for (int w = 0; w < 4; ++w) {
        if (!((due >> w) & 1u)) continue;
        int ch = timer_channel(w);
        uint8_t control = p->AUDC[ch];
        /* All three polys reach channel N through N one-clock delay
         * stages (PokeyReSchem p.5: a "2"/"1" pair per channel boundary on
         * each of poly4Out, poly5Out and poly17Out; the three unused tail
         * flops after channel 4 are their ends), hence `>> ch` on every
         * history.  tests/test_poly_delay.c pins this per channel. */
        /* The poly5 gate reaches each channel one clock later than the
         * poly4/poly17 bits do (hence `>> (ch + 1)`): Altirra's measured
         * init offsets (pokeyrenderer.cpp, "specifically set so that the
         * audio output patterns are correctly timed") place poly4 and the
         * 9/17 bit exactly where the die's register structure puts them,
         * and the poly5 gate one clock later.  The schematic shows the
         * extra stage: poly5Out leaves its register through an output
         * inverter (a dynamic stage) that poly4Out/poly17Out do not have. */
        if ((control & AUDC_NOTPOLY5) || ((p->noise5_history >> (ch + 1)) & 1)) {
            uint8_t was = p->out[ch];
            if (control & AUDC_PURE) p->out[ch] ^= 1;
            else if (control & AUDC_POLY4) p->out[ch] = (p->noise4_history >> ch) & 1;
            else p->out[ch] = (p->noise917_history >> ch) & 1;
            changed |= p->out[ch] != was;
        }
    }
    /* High-pass latches (D51).  Cell 2 on page 5 loads the channel's output
     * on the filter clock's pulse, and the DAC input is the output XOR the
     * latch, so a pulse between the two is a whole number of clocks wide.
     * With the filter clock's raw borrow at clock t and its toggle at t+4,
     * the latch takes the channel's output as it stands at t+3: six half
     * clocks from here, sampled at expiry in cycle_audio_sample().  This
     * matches the page 5 stages run on the die model at every lead tested
     * (tests/test_highpass_latch.c).  Atari's datasheet (sheet 28) times the
     * AUD pin from one clock edge.  Unmeasured on silicon. */
    for (int i = 0; i < 2; ++i) {
        if (!(p->AUDCTL & (i ? CTL_CH2_FILTER : CTL_CH1_FILTER))) {
            changed |= p->highpass_latch[i] != 1;
            p->highpass_latch[i] = 1;
            p->highpass_delay[i] = 0;
        } else if (borrows[i ? 2 : 3]) {
            p->highpass_delay[i] = 6;
        }
    }
    if (changed) audio_level_refresh(p);
}

void ad_pokey_render(ad_pokey *p, int16_t *dst, int n)
{
    if (!dst || n <= 0)
        return;
    int got = ad_pokey_audio_read(p, dst, n);
    memset(dst + got, 0, (size_t)(n - got) * sizeof *dst);
}
