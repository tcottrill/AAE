// -----------------------------------------------------------------------------
// YM2151 (OPM) sound chip for AAE: host glue (AAE-original file).
//
// The synthesis core (ym2151_core.cpp) is a port of the MAME 0.77 YM2151
// emulator by Jarek Burczynski; this file is not derived from MAME code. It
// connects the core to AAE:
//   - one stereo mixer stream per chip at the chip's native rate (clock / 64),
//     resampled by the mixer;
//   - mid-frame catch-up: the core is rendered up to the current point in the
//     frame before every register access;
//   - the chip's two timers on AAE's timer.cpp, counting the clock of the CPU
//     that drives the chip (periodic timers, see "Timers" below).
//
// Licence: GPL v2 or later, like the rest of AAE.
// See docs/superpowers/specs/2026-11-25-ym2151-design.md.
// -----------------------------------------------------------------------------
#include "ym2151.h"
#include "ym2151_core.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include "mixer.h"
#include "sys_log.h"
#include "timer.h"
#include "cpu_control.h"   // cpu_scale_by_cycles

namespace {

struct Chip {
    int      mixer_ch      = -1;
    int      timer_id[2]   = { -1, -1 };     // A, B. -1 until allocated; hooks ignore ids < 0
    double   armed_period[2] = { 0.0, 0.0 }; // seconds of the period each timer repeats at
    int16_t* stream        = nullptr;        // interleaved L,R; frame_len frames
    uint8_t  reg_latch     = 0;              // last value written to the address port
};

struct Bank {
    bool     active    = false;
    bool     core_up   = false;
    int      num_chips = 0;
    int      clock     = 0;
    int      cpu       = 0;
    int      frame_len = 0;                  // stereo frames per mixer frame
    int      sample_pos = 0;                 // frames rendered so far this frame
    int16_t* left      = nullptr;            // scratch, frame_len
    int16_t* right     = nullptr;
    Chip     chip[MAX_2151];
};
Bank g_bank;

int timer_param(int chip, int which) { return chip * 2 + which; }

// ---- timer hooks -------------------------------------------------------------
// The core starts a timer on every $14 start-bit write and expects a running
// timer to be left alone, as MAME's "if (!timer_enable(t,1)) timer_adjust(...)"
// did. AAE's timer_enable returns 1 for any existing timer (not the previous
// state), so the start hook checks timer_is_timer_enabled() itself.
//
// Timers are armed with a period (timer_adjust(id, s, param, s)) so they repeat
// on AAE's periodic path, which carries each firing's overshoot into the next
// period. No drift against the CPU clock.
void hook_start(void*, int chip, int which, double seconds)
{
    const int id = g_bank.chip[chip].timer_id[which];
    if (id < 0) return;
    if (timer_is_timer_enabled(id)) return;
    timer_adjust(id, seconds, timer_param(chip, which), seconds);
    g_bank.chip[chip].armed_period[which] = seconds;
}

void hook_stop(void*, int chip, int which)
{
    const int id = g_bank.chip[chip].timer_id[which];
    if (id < 0) return;
    timer_enable(id, 0);
}

// Called from inside opm_timer_over: the next firing is `seconds` after this
// one. Only re-adjust when the core's index (registers $10-$12) changed.
// A period change goes through timer_adjust, which zeroes the count and so
// drops that one firing's overshoot (a few CPU cycles); accepted.
void hook_next(void*, int chip, int which, double seconds)
{
    Chip& c = g_bank.chip[chip];
    const int id = c.timer_id[which];
    if (id < 0) return;
    if (seconds == c.armed_period[which]) return;
    timer_adjust(id, seconds, timer_param(chip, which), seconds);
    c.armed_period[which] = seconds;
}

// Bumped on every start and stop (kept outside Bank so g_bank = Bank() leaves it
// alone). A timer carries the generation it was allocated in; stale ones are inert.
uint32_t g_start_gen = 0;

void timer_fired(uint32_t gen, int param)
{
    if (gen != g_start_gen || !g_bank.core_up) return;
    opm_timer_over(param >> 1, param & 1);
}

OpmTimerHooks g_hooks = { nullptr, hook_start, hook_stop, hook_next };

// ---- rendering ---------------------------------------------------------------
void render_chip(int chip, int from, int count)
{
    if (count <= 0) return;
    opm_update(chip, g_bank.left, g_bank.right, count);
    int16_t* dst = g_bank.chip[chip].stream + 2 * from;
    for (int i = 0; i < count; ++i) {
        dst[2 * i]     = g_bank.left[i];
        dst[2 * i + 1] = g_bank.right[i];
    }
}

// Render every chip up to the current point of the frame. Any gap > 0 is
// rendered: YM2151 music writes registers in quick bursts.
void catch_up()
{
    if (!g_bank.active) return;
    int newpos = cpu_scale_by_cycles(g_bank.frame_len, 0);
    if (newpos > g_bank.frame_len) newpos = g_bank.frame_len;
    if (newpos < 0) newpos = 0;
    const int delta = newpos - g_bank.sample_pos;
    if (delta <= 0) return;
    for (int i = 0; i < g_bank.num_chips; ++i)
        render_chip(i, g_bank.sample_pos, delta);
    g_bank.sample_pos = newpos;
}

} // namespace

int ym2151_sh_start(const YM2151Config* cfg)
{
    if (!cfg) {
        LOG_ERROR("ym2151_sh_start: null config");
        return 1;
    }
    if (cfg->num_chips < 1 || cfg->num_chips > MAX_2151) {
        LOG_ERROR("ym2151_sh_start: num_chips out of range (%d)", cfg->num_chips);
        return 1;
    }
    if (cfg->clock < 64) {
        LOG_ERROR("ym2151_sh_start: clock must be >= 64 Hz");
        return 1;
    }
    if (g_bank.active || g_bank.core_up) {
        // AAE's timer_init() wipes every timer between games, so the old timer ids
        // (and mixer channels) may now belong to another device: forget them and
        // never call timer_remove/stream_stop on them. Only our own state is freed.
        // After a same-game restart (no timer_init) the old timers stay allocated
        // but are inert: their callbacks carry the old generation (g_start_gen).
        LOG_WARN("ym2151_sh_start called while already active; dropping previous bank");
        if (g_bank.core_up) opm_shutdown();
        for (int i = 0; i < MAX_2151; ++i) std::free(g_bank.chip[i].stream);
        std::free(g_bank.left);
        std::free(g_bank.right);
        g_bank = Bank();
    }
    if (Machine == nullptr || Machine->gamedrv == nullptr || Machine->gamedrv->fps <= 0) {
        LOG_ERROR("ym2151_sh_start: invalid Machine/fps state");
        return 1;
    }

    ++g_start_gen;
    const uint32_t gen = g_start_gen;
    const int fps  = Machine->gamedrv->fps;
    const int rate = cfg->clock / 64;                   // native rate, 55930 at 3579580
    g_bank = Bank();
    g_bank.num_chips = cfg->num_chips;
    g_bank.clock     = cfg->clock;
    g_bank.cpu       = cfg->cpu;
    g_bank.frame_len = rate / fps;
    if (g_bank.frame_len < 1) {
        LOG_ERROR("ym2151_sh_start: frame too short");
        return 1;
    }
    // The mixer sizes a native-rate stream buffer as floor(floor(rate_out/fps) *
    // native / rate_out), which equals frame_len only when fps divides the mixer
    // output rate. Still start (a small glitch beats silence), but say so.
    {
        const int out = mixer_get_output_rate();
        if (out > 0 && out % fps != 0)
            LOG_ERROR("YM2151 stream needs an fps that divides the mixer rate; got fps %d, rate %d", fps, out);
    }

    const size_t frames = static_cast<size_t>(g_bank.frame_len);
    g_bank.left  = static_cast<int16_t*>(std::calloc(frames, sizeof(int16_t)));
    g_bank.right = static_cast<int16_t*>(std::calloc(frames, sizeof(int16_t)));
    if (!g_bank.left || !g_bank.right) {
        LOG_ERROR("ym2151_sh_start: scratch alloc failed");
        ym2151_sh_stop();
        return 1;
    }

    for (int i = 0; i < g_bank.num_chips; ++i) {
        Chip& c = g_bank.chip[i];
        c.stream = static_cast<int16_t*>(std::calloc(frames * 2, sizeof(int16_t)));
        if (!c.stream) {
            LOG_ERROR("ym2151_sh_start: stream alloc failed for chip %d", i);
            ym2151_sh_stop();
            return 1;
        }
        // Timers first: opm_init resets each chip, and the reset calls the stop
        // hook, which must find this chip's own ids (never a zeroed id that would
        // belong to some other device's timer).
        for (int w = 0; w < 2; ++w)
        {
            c.timer_id[w] = timer_alloc([gen](int p) { timer_fired(gen, p); }, cfg->cpu);
            if (c.timer_id[w] < 0) {
                LOG_ERROR("ym2151_sh_start: timer_alloc failed for chip %d", i);
                ym2151_sh_stop();
                return 1;
            }
        }
    }

    if (opm_init(g_bank.num_chips, cfg->clock, rate, &g_hooks) != 0) {
        LOG_ERROR("ym2151_sh_start: opm_init failed");
        ym2151_sh_stop();
        return 1;
    }
    g_bank.core_up = true;

    for (int i = 0; i < g_bank.num_chips; ++i) {
        Chip& c = g_bank.chip[i];
        opm_set_irq_handler(i, cfg->irq_handler[i]);
        opm_set_port_write_handler(i, cfg->port_write[i]);

        c.mixer_ch = mixer_alloc_channel(MIXER_CHIP_STREAM_RANGE_LOW, MIXER_FIRST_RESERVED_CHANNEL);
        if (c.mixer_ch < 0) {
            LOG_ERROR("ym2151_sh_start: no free mixer channel for chip %d", i);
            ym2151_sh_stop();
            return 1;
        }
        stream_start(c.mixer_ch, 0, 16, fps, true);
        // Declare exactly the frames pushed per frame times fps, not clock/64: the
        // mixer consumes native*out/fps source frames per pass, and a fractional
        // overshoot wraps the read every few frames (audible tick). Same reasoning
        // as exidy440_sound.cpp. The core still runs at clock/64; shift ~0.02 %.
        stream_set_native_rate(c.mixer_ch, g_bank.frame_len * fps);
        sample_set_volume_mixer(c.mixer_ch, cfg->mixing_level[i]);
    }

    g_bank.active = true;
    return 0;
}

void ym2151_sh_stop(void)
{
    // Timers go first: opm_timer_over has no null check, so no callback may
    // reach the core after opm_shutdown.
    ++g_start_gen;
    for (int i = 0; i < MAX_2151; ++i) {
        Chip& c = g_bank.chip[i];
        for (int w = 0; w < 2; ++w) {
            if (c.timer_id[w] >= 0) {
                timer_remove(c.timer_id[w]);
                c.timer_id[w] = -1;
            }
        }
    }
    g_bank.active = false;
    for (int i = 0; i < MAX_2151; ++i) {
        Chip& c = g_bank.chip[i];
        if (c.mixer_ch >= 0) {
            stream_stop(c.mixer_ch, 0);
            c.mixer_ch = -1;
        }
    }
    if (g_bank.core_up) {
        opm_shutdown();
        g_bank.core_up = false;
    }
    for (int i = 0; i < MAX_2151; ++i) {
        std::free(g_bank.chip[i].stream);
        g_bank.chip[i].stream = nullptr;
    }
    std::free(g_bank.left);  g_bank.left  = nullptr;
    std::free(g_bank.right); g_bank.right = nullptr;
    g_bank.num_chips = 0;
    g_bank.frame_len = 0;
    g_bank.sample_pos = 0;
}

void ym2151_sh_update(void)
{
    if (!g_bank.active) return;
    const int remains = g_bank.frame_len - g_bank.sample_pos;
    if (remains > 0) {
        for (int i = 0; i < g_bank.num_chips; ++i)
            render_chip(i, g_bank.sample_pos, remains);
    }
    for (int i = 0; i < g_bank.num_chips; ++i) {
        if (g_bank.chip[i].mixer_ch >= 0)
            stream_update(g_bank.chip[i].mixer_ch, g_bank.chip[i].stream);
    }
    g_bank.sample_pos = 0;
}

void ym2151_reset(int chip)
{
    if (!g_bank.active) return;
    catch_up();
    if (chip == -1) {
        for (int i = 0; i < g_bank.num_chips; ++i) opm_reset(i);
        return;
    }
    if (chip < 0 || chip >= g_bank.num_chips) return;
    opm_reset(chip);
}

uint8_t ym2151_status_r(int chip)
{
    if (!g_bank.active || chip < 0 || chip >= g_bank.num_chips) return 0;
    return static_cast<uint8_t>(opm_read_status(chip));
}

void ym2151_register_w(int chip, uint8_t reg)
{
    if (!g_bank.active || chip < 0 || chip >= g_bank.num_chips) return;
    catch_up();
    g_bank.chip[chip].reg_latch = reg;
}

void ym2151_data_w(int chip, uint8_t data)
{
    if (!g_bank.active || chip < 0 || chip >= g_bank.num_chips) return;
    catch_up();
    opm_write_reg(chip, g_bank.chip[chip].reg_latch, data);
}

// MEM_ADDR trampolines: the address (relative to the handler's lowAddr) is ignored.
uint8_t ym2151_status_port_0_r  (uint32_t, MemoryReadByte*)           { return ym2151_status_r(0); }
void    ym2151_register_port_0_w(uint32_t, uint8_t d, MemoryWriteByte*) { ym2151_register_w(0, d); }
void    ym2151_data_port_0_w    (uint32_t, uint8_t d, MemoryWriteByte*) { ym2151_data_w(0, d); }
uint8_t ym2151_status_port_1_r  (uint32_t, MemoryReadByte*)           { return ym2151_status_r(1); }
void    ym2151_register_port_1_w(uint32_t, uint8_t d, MemoryWriteByte*) { ym2151_register_w(1, d); }
void    ym2151_data_port_1_w    (uint32_t, uint8_t d, MemoryWriteByte*) { ym2151_data_w(1, d); }
