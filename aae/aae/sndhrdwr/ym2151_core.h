// -----------------------------------------------------------------------------
// YM2151 (OPM) synthesis core for AAE: public interface.
//
// Port of the MAME 0.77 YM2151 emulator (sound/ym2151.c, Jarek Burczynski,
// version 2.150 final beta). See ym2151_core.cpp for attribution, licence and
// the list of changes. No AAE headers, no timers, no mixer: the caller supplies
// the chip's two timers through OpmTimerHooks.
// -----------------------------------------------------------------------------
#pragma once
#include <cstdint>

constexpr int OPM_MAX_CHIPS = 2;

struct OpmTimerHooks {
    void* ctx;
    // $14 start bit. If timer `which` (0 = A, 1 = B) of `chip` is idle, start it to
    // fire after `seconds`; if it is running, leave it alone.
    void (*start)(void* ctx, int chip, int which, double seconds);
    // $14 stop bit, and chip reset.
    void (*stop)(void* ctx, int chip, int which);
    // Called from opm_timer_over: the next firing is `seconds` after this one.
    void (*next)(void* ctx, int chip, int which, double seconds);
};

// 0 = ok. `hooks` may be null (timers off; the hooks are copied). `rate` is the
// output sample rate (clock / 64 to match MAME's native rate).
int  opm_init(int num, int clock, int rate, const OpmTimerHooks* hooks);
void opm_shutdown();
void opm_reset(int chip);
void opm_write_reg(int chip, int reg, int value);
int  opm_read_status(int chip);
void opm_update(int chip, int16_t* left, int16_t* right, int length);
void opm_set_irq_handler(int chip, void (*handler)(int state));
void opm_set_port_write_handler(int chip, void (*handler)(int data));
void opm_timer_over(int chip, int which);   // body of 0.77 timer_callback_a / _b
