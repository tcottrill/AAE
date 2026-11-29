// machine_clock.h - DISPLAY SYNC: board speed, or the whole machine underclocked
// so it fits a 60 Hz display.
//
// Atari's vector boards built on the 12.096 MHz crystal (Asteroids, Asteroids
// Deluxe, Tempest, Black Widow, Gravitar, Space Duel, Lunar Battle, Quantum)
// interrupt the CPU from the 3 kHz clock divided by 12:
//     12,096,000 / 4096 / 12 = 246.09375 Hz, one every 6144 cycles of a
//     1.512 MHz 6502,
// and draw one picture per four interrupts: 61.52 pictures a second. A 60 Hz
// display cannot show that without dropping a picture about every 40 frames.
// The Battlezone board (bzone.cpp) has the same interrupt as its NMI: Red Baron
// draws per four NMIs like the rest, Battlezone and Bradley Trainer per six
// (41.02 pictures a second, presented at 40 fps).
//
// [main] display_sync (per game, VIDEO SETUP > DISPLAY SYNC) picks one of:
//
//   lock60 (default)  The whole board is underclocked by 240 / 246.09375
//                     (2.5%): CPU, POKEYs and the vector generator all slow
//                     together, as if the crystal were 11,796,480 Hz. Every
//                     ratio on the board is kept, an interrupt is still 6144
//                     CPU cycles, and four of them are exactly one 60 Hz frame
//                     (24,576 cycles). No dropped pictures; the game plays
//                     2.5% slow and POKEY sound is 2.5% flat.
//   board             The board's real clocks. Timing and pitch are exact; the
//                     picture skips on a fixed 60 Hz display.
//
// The old arrangement slowed only the interrupt (240 Hz against full-speed
// CPU, POKEY and vector generator). That changed how many POKEY clocks and
// how much vector time fit between interrupts, which is what made Space Duel's
// shield sound wrong.
//
// How a driver takes part: its init calls mclock::declare_246hz_board() before
// it creates any timer. Drivers that take their interrupt from the scheduler
// (ipf 4 with an int callback: Asteroids, Tempest, Quantum) need nothing else:
// in lock60 four passes of a 24,576-cycle frame are 6144 cycles apart, and in
// board mode after_init() replaces the passes with a 246.09375 Hz timer.
// Drivers with their own interrupt timer (bwidow.cpp) arm it at
// mclock::irq_hz(). The POKEY adapter and the vector generator multiply their
// clocks by mclock::scale().
//
// Driver tables are const, so the scaled clocks live in a working copy of the
// running driver that Machine->gamedrv points at for the rest of the game.
// Header-only so it needs no project file changes.
#ifndef AAE_MACHINE_CLOCK_H
#define AAE_MACHINE_CLOCK_H

#include <cmath>
#include "aae_mame_driver.h"
#include "config.h"
#include "timer.h"
#include "sys_log.h"

namespace mclock {

constexpr double kBoardIrqHz  = 12096000.0 / 4096 / 12;   // 246.09375
constexpr double kLock60Scale = 240.0 / kBoardIrqHz;      // 0.975238...

inline double     g_scale = 1.0;
inline bool       g_declared = false;
inline AAEDriver* g_live = nullptr;     // working copy of the running driver

// 1.0 at board speed, kLock60Scale when the machine is underclocked.
inline double scale() { return g_scale; }

// The 3 kHz / 12 interrupt rate in real time: 246.09375 or 240.
inline double irq_hz() { return kBoardIrqHz * g_scale; }

// A board clock in Hz as this session runs it.
inline int scaled_hz(int board_hz) { return (int)std::lround((double)board_hz * g_scale); }

// Core: every game load, before timer_init() and the driver's init.
inline void begin_game()
{
	g_scale = 1.0;
	g_declared = false;
	config.display_sync_selectable = 0;
}

// Driver init, before any timer is created.
inline void declare_246hz_board()
{
	if (g_declared || !Machine || !Machine->gamedrv) return;
	g_declared = true;
	config.display_sync_selectable = 1;
	if (config.display_sync != DISPLAY_SYNC_LOCK60 && config.display_sync != DISPLAY_SYNC_BOARD)
		config.display_sync = DISPLAY_SYNC_LOCK60;
	config.display_sync_pending = config.display_sync;

	delete g_live;
	g_live = new AAEDriver(*Machine->gamedrv);
	Machine->gamedrv = g_live;
	Machine->drv = g_live;

	if (config.display_sync == DISPLAY_SYNC_LOCK60)
	{
		g_scale = kLock60Scale;
		for (int i = 0; i < MAX_CPU; ++i)
		{
			if (g_live->cpu[i].cpu_freq <= 0) continue;
			g_live->cpu[i].cpu_freq = scaled_hz(g_live->cpu[i].cpu_freq);
			// timer_init() ran before the driver's init and cached the board clock.
			sec_to_cycles[i] = g_live->cpu[i].cpu_freq;
			cycles_to_sec[i] = 1.0 / sec_to_cycles[i];
		}
	}
	LOG_INFO("DISPLAY SYNC: %s, CPU 0 %d Hz, interrupt %.5f Hz",
		(config.display_sync == DISPLAY_SYNC_LOCK60) ? "lock60 (underclocked 2.5%)" : "board",
		g_live->cpu[0].cpu_freq, irq_hz());
}

// Core: right after the driver's init.
inline void after_init()
{
	if (!g_declared || config.display_sync != DISPLAY_SYNC_BOARD) return;
	// Board speed: 246.09375 interrupts a second do not divide a 60 Hz frame,
	// so take CPU 0's interrupt from a timer instead of the scheduler's passes.
	MachineCPU& c = g_live->cpu[0];
	if (c.cpu_intpass_per_frame > 0 && c.int_cpu)
	{
		c.cpu_intpass_per_frame = 0;
		timer_set(TIME_IN_HZ(kBoardIrqHz), CPU0, [](int) {
			if (Machine->gamedrv->cpu[0].int_cpu) Machine->gamedrv->cpu[0].int_cpu();
		});
	}
}

} // namespace mclock

#endif // AAE_MACHINE_CLOCK_H
