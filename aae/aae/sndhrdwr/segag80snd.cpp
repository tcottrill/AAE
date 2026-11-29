// -----------------------------------------------------------------------------
// Legacy MAME-Derived Module
// This file contains code originally developed as part of the M.A.M.E.(TM) Project.
// Portions of this file remain under the copyright of the original MAME authors
// and contributors. It has since been adapted and merged into the AAE (Another
// Arcade Emulator) project.
//
// Integration:
//   This module is now part of the **AAE (Another Arcade Emulator)** codebase
//   and is integrated with its rendering, input, and emulation subsystems.
//
// Licensing Notice:
//   - Original portions of this code remain @ the M.A.M.E.(TM) Project and its
//     respective contributors under their original terms of distribution.
//   - Redistribution must preserve both this notice and the original MAME
//     copyright acknowledgement.
//
// License:
//   This program is free software: you can redistribute it and/or modify
//   it under the terms of the GNU General Public License as published by
//   the Free Software Foundation, either version 3 of the License, or
//   (at your option) any later version.
//
//   This program is distributed in the hope that it will be useful,
//   but WITHOUT ANY WARRANTY; without even the implied warranty of
//   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
//   GNU General Public License for more details.
//
//   You should have received a copy of the GNU General Public License
//   along with this program. If not, see <https://www.gnu.org/licenses/>.
//
// Original Copyright:
//   This file is originally part of and copyright the M.A.M.E.(TM) Project.
//   For more information about MAME licensing, see the original MAME source
//   distribution and its associated license files.
//
// -----------------------------------------------------------------------------

/* History:
 * 4/25/99 Tac-Scan now makes Credit Noises with $2c                    (Jim Hernandez)
 * 4/9/99 Zektor Discrete Sound Support mixed with voice samples.       (Jim Hernandez)
		  Zektor uses some Eliminator sounds.

 * 2/5/99 Extra Life sound constant found $1C after fixing main driver. (Jim Hernandez)
 * 1/29/99 Supports Tac Scan new 44.1 kHz sample set.                    (Jim Hernandez)

 * -Stuff to do -
 * Find hex bit for warp.wav sound calls.
 *
 * 2/05/98 now using the new sample_*() functions. BW
 *
 */

#include "segag80.h"
#include "segag80snd.h"
#include "aae_mame_driver.h"
#include "mixer.h"
#include "sys_dialog.h"  // allegro_message; no longer pulled in via aae_mame_driver.h
#include "cpu_control.h" // get_exact_cyclecount, cpu_set_reset_callback
#include "memory.h"      // memory_region, REGION_SOUND1
#include "segaspeech.h"
#include "segausb.h"
#include "g80_level.h"
#include <memory>
#include <vector>


#define MAX_SPEECH	16		/* Number of speech samples which can be queued */
#define NOT_PLAYING	-1		/* The queue holds the sample # so -1 will indicate no sample */

static int queue[MAX_SPEECH];
static int queuePtr = 0;

int sega_sh_start(void) {
	int i;

	for (i = 0; i < MAX_SPEECH; i++)
		queue[i] = NOT_PLAYING;

	return 0;
}

/* ---------------------------------------------------------------------------
 * The Sega G80 sound boards, emulated, used instead of samples:
 *   - the speech board (8035 + SP0250):  Space Fury, Zektor, Star Trek
 *   - the Universal Sound Board (8035 + 8253s): Star Trek, Tac/Scan
 *
 * Both boards share one mixer stream, one frame buffer and one output
 * limiter (g80_level.h). The Z80 port writes (OUT 38h/3Bh to the speech
 * board, OUT/IN 3Fh and D000-DFFF to the USB) first bring the boards' audio
 * up to the moment of the access, then hand over the byte, so a word or a
 * status read lands at the right point inside the video frame. Once a frame
 * sega_sh_update() fills the rest of the frame and pushes it to the mixer.
 *
 * Levels: each board renders at its own (MAME) level, full scale = 1.0, and
 * the limiter only rounds off what would clip. The one exception is the
 * speech board, raised by SPEECH_BOARD_VOLUME before the limiter.
 * ------------------------------------------------------------------------- */
/* Speech board volume, the same for every speech game (Space Fury, Zektor,
 * Star Trek). 1.0 = MAME's level, 1.25 = 25% louder. Not the USB. */
static constexpr double SPEECH_BOARD_VOLUME = 1.50;
static std::unique_ptr<segaspeech::Board> speech_board;	/* no global Board objects: their constructors allocate a CPU core */
static std::unique_ptr<segausb::Board> usb_board;
static G80Limiter board_limiter;
static double usb_board_volume = 1.0;			/* per game, from sega_boards_start(): 1.0 = the board's own level */
static int board_channel = -1;				/* mixer channel, -1 when none */
static std::vector<int16_t> board_frame;		/* one video frame of mono audio */
static std::vector<double> speech_scratch;		/* one frame of the speech board's raw output */
static std::vector<float> usb_scratch;			/* one frame of the USB's output */
static int board_pos = 0;				/* samples of board_frame already rendered */
static bool board_reset_hooked = false;			/* reset callback registered (see sega_sh_update) */

static bool boards_present(void)
{
	return speech_board || usb_board;
}

/* A machine reset of the main Z80 resets the boards and the limiter too. */
static void boards_cpu_reset_cb(void)
{
	if (speech_board) speech_board->reset();
	if (usb_board) usb_board->reset();
	board_limiter.reset();
}

/* Render the boards' audio up to sample 'target' of this frame. */
static void boards_catch_up(int target)
{
	const int len = (int)board_frame.size();
	if (target < 0) target = 0;
	if (target > len) target = len;
	if (target <= board_pos) return;

	const int n = target - board_pos;
	/* The boards' sample rate is the frame length times fps, so they advance
	 * exactly 1/fps of board time per video frame and stay in step with the
	 * Z80. (44100 Hz at 40 fps is 1102.5 samples a frame: using samplerate
	 * itself would leave the boards half a sample further behind each frame.) */
	int fps = Machine->gamedrv->fps;
	if (fps <= 0) fps = 60;
	const int rate = len * fps;
	bool usb_in = false;	/* does the USB reach the output? */

	if (speech_board)
		speech_board->render_raw(speech_scratch.data(), n, rate);
	if (usb_board)
		usb_board->render(usb_scratch.data(), n, rate);
	/* with both boards, the USB enters the speech board's off-board input */
	usb_in = usb_board && (!speech_board || speech_board->ext_on());

	const double sp_scale = segaspeech::Board::OUTPUT_SCALE / 32767.0 * SPEECH_BOARD_VOLUME;
	for (int i = 0; i < n; i++)
	{
		double mixed = 0.0;
		if (speech_board) mixed += speech_scratch[i] * sp_scale;
		if (usb_in) mixed += (double)usb_scratch[i] * usb_board_volume;
		board_frame[board_pos + i] = board_limiter.process(mixed);
	}
	board_pos = target;
}

/* Where in this frame's audio the running Z80 is right now. */
static int boards_now(void)
{
	int fps = Machine->gamedrv->fps;
	if (fps <= 0) fps = 60;
	const int64_t per_frame = (int64_t)Machine->gamedrv->cpu[CPU0].cpu_freq / fps;
	if (per_frame <= 0) return 0;
	/* get_exact_cyclecount includes the cycles of the slice that is running */
	const int64_t cyc = get_exact_cyclecount(CPU0);
	return (int)(cyc * (int64_t)board_frame.size() / per_frame);
}

void sega_boards_start(bool speech, bool usb, double usb_engine_gain, double usb_volume)
{
	sega_sh_stop();	/* release any previous boards and channel */

	if (speech)
	{
		unsigned char* rom = memory_region(REGION_SOUND1);
		if (!rom)
			LOG_ERROR("G80 speech board: speech ROM region missing, speech is silent");
		else
		{
			speech_board.reset(new segaspeech::Board());
			speech_board->load(rom, 0x800, rom + 0x1000, 0x3000);
			/* The speech 8035 is held in reset for 150 ms after power-on (a chosen default). */
			speech_board->set_power_on_hold((uint64_t)(0.150 * segaspeech::Board::MASTER_HZ));
			speech_board->reset();
		}
	}
	if (usb)
	{
		usb_board.reset(new segausb::Board());
		usb_board->set_group_gain(2, usb_engine_gain);	/* the engine/background drone */
		usb_board_volume = usb_volume;
		usb_board->reset();
	}
	if (!boards_present())
		return;

	int fps = Machine->gamedrv->fps;
	if (fps <= 0) fps = 60;
	/* same frame length as stream_start() allocates */
	const int len = config.samplerate / fps;
	board_frame.assign(len, 0);
	speech_scratch.assign(len, 0.0);
	usb_scratch.assign(len, 0.0f);
	board_pos = 0;
	board_limiter.set_rate(config.samplerate);	/* also resets it */

	/* Not the first stream channel (9): Zektor_AY8910_w holds its "ping" sample
	 * back while sample_playing(9), which a stream would report for ever. */
	board_channel = mixer_alloc_channel(MIXER_CHIP_STREAM_RANGE_LOW + 1, MIXER_FIRST_RESERVED_CHANNEL);
	if (board_channel < 0)
		LOG_ERROR("G80 sound boards: no free mixer channel, they are silent");
	else
		stream_start(board_channel, 0, 16, fps, false);

	/* The reset callback cannot be registered here: init_cpu_config() runs
	 * after the driver's init_game() and would clear it. It is registered
	 * from sega_sh_update() instead. */
	board_reset_hooked = false;
}

void sega_speech_data_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	if (!speech_board) return;
	boards_catch_up(boards_now());
	speech_board->data_w(data);
}

void sega_speech_control_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	if (!speech_board) return;
	boards_catch_up(boards_now());
	speech_board->control_w(data);
}

void sega_usb_data_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	if (!usb_board) return;
	boards_catch_up(boards_now());
	usb_board->data_w(data);
}

UINT16 sega_usb_status_r(UINT16 port, struct z80PortRead* pPR)
{
	if (!usb_board) return 0x80;
	boards_catch_up(boards_now());
	return usb_board->status_r();
}

void sega_usb_ram_w(unsigned offset, UINT8 data)
{
	if (!usb_board) return;
	boards_catch_up(boards_now());
	usb_board->ram_w((uint16_t)offset, data);
}

UINT8 sega_usb_ram_r(unsigned offset)
{
	if (!usb_board) return 0;
	return usb_board->ram_r((uint16_t)offset);
}

void sega_sh_update(void) {
	int sound;

	if (boards_present())
	{
		/* init_cpu_config() runs after the driver's init and clears reset
		 * callbacks, so one registered in sega_boards_start() would be
		 * lost; register it here instead, once the CPUs are set up. */
		if (!board_reset_hooked)
		{
			cpu_set_reset_callback(CPU0, boards_cpu_reset_cb);
			board_reset_hooked = true;
		}
		boards_catch_up((int)board_frame.size());
		if (board_channel >= 0)
			stream_update(board_channel, board_frame.data());
		board_pos = 0;
		return;
	}

	/* if a sound is playing, return */
	if (sample_playing(9))
	{
		return;
	}

	/* Check the queue position. If a sound is scheduled, play it */
	if (queue[queuePtr] != NOT_PLAYING)
	{
		sound = queue[queuePtr];
		 LOG_INFO("Sound Played %d",(sound));
		sound = sound - 1;
		sample_start(9, sound, 0);

		/* Update the queue pointer to the next one */
		queue[queuePtr] = NOT_PLAYING;
		++queuePtr;
		if (queuePtr >= MAX_SPEECH)
			queuePtr = 0;
	}
}

void sega_sh_stop()
{
	/* Release the boards, so other G80 games (which share sega_sh_update)
	 * go back to the sample path after a game switch. */
	if (board_channel >= 0)
		stream_stop(board_channel, 0);
	board_channel = -1;
	speech_board.reset();
	usb_board.reset();
	board_pos = 0;
	board_reset_hooked = false;
}

void sega_sh_speech_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	static int sound = 0;
	static int newPtr = 0;
	static int soundlatch = 0;

	if (data > 0x17)
	{
		soundlatch = data; return;
	}

	if (soundlatch == 0xbf || soundlatch == 0x8a)
	{
		return;
	}
	/* The sound numbers start at 1 but the sample name array starts at 0 */
	if (soundlatch == 0x88 || soundlatch > 0x96) { ; }
	if (data == 0x0a && soundlatch != 0x8c) { return; }

	/* Queue the new sound */
	sound = data;
	if (sound > NUM_SPEECH_SAMPLES) { return; }

	newPtr = queuePtr;
	while (queue[newPtr] != NOT_PLAYING) {
		newPtr++;
		if (newPtr >= MAX_SPEECH)
			newPtr = 0;
		if (newPtr == queuePtr) {
			/* The queue has overflowed. Oops. */
			allegro_message("WARNING","Queue overflow");
			return;
		}
	}

	queue[newPtr] = sound;
}
void spacfury1_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	/* Edge detection for the two looped channels: a level test guarded by
	   sample_playing() misses a re-press that lands during the release fade
	   (the channel still counts as playing while it fades), which would leave
	   the loop silenced with the bit held. */
	static UINT8 last = 0;

	data ^= 0xff;

	/* craft growing */
	if (data & 0x01)
		sample_start(1, 0x15, 0);

	/* craft moving. Looped on the software-mixer path so the release fades
	   to silence instead of clicking. */
	if ((data & 0x02) && !(last & 0x02))
		sample_start_mixer(2, 0x16, 1);
	if (!(data & 0x02) && (last & 0x02))
		sample_end_mixer(2);

	/* Thrust: same treatment. */
	if ((data & 0x04) && !(last & 0x04))
		sample_start_mixer(3, 0x19, 1);
	if (!(data & 0x04) && (last & 0x04))
		sample_end_mixer(3);

	/* star spin */
	if (data & 0x40)
		sample_start(4, 0x1d, 0);

	/* partial warship? */
	if (data & 0x80)
		sample_start(4, 0x1e, 0);

	last = data;
}

void spacfury2_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	data ^= 0xff;

	/* craft joining */
	if (data & 0x01)
		sample_start(5, 0x17, 0);

	/* ship firing */
	if (data & 0x02)
	{
		if (sample_playing(6))
			sample_stop(6);
		sample_start(6, 0x18, 0);
	}

	/* fireball */
	if (data & 0x04)
		sample_start(7, 0x1b, 0);

	/* small explosion */
	if (data & 0x08)
		sample_start(7, 0x1b, 0);
	/* large explosion */
	if (data & 0x10)
		sample_start(7, 0x1a, 0);

	/* docking bang */
	if (data & 0x20)
		sample_start(8, 0x1c, 0);
}

void elim1_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	data ^= 0xff;

	/* Play fireball sample */
	if (data & 0x02)
		sample_start(0, 0, 0);

	/* Play explosion samples */
	if (data & 0x04)
		sample_start(1, 10, 0);
	if (data & 0x08)
		sample_start(1, 9, 0);
	if (data & 0x10)
		sample_start(1, 8, 0);

	/* Play bounce sample */
	if (data & 0x20)
	{
		if (sample_playing(2))
			sample_stop(2);
		sample_start(2, 1, 0);
	}

	/* Play lazer sample */
	if (data & 0xc0)
	{
		if (sample_playing(3))
			sample_stop(3);
		sample_start(3, 5, 0);
	}
}

void elim2_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	data ^= 0xff;

	/* Play thrust sample */
	if (data & 0x0f)
		sample_start(4, 6, 0);
	else
		sample_stop(4);

	/* Play skitter sample */
	if (data & 0x10)
		sample_start(5, 2, 0);

	/* Play eliminator sample */
	if (data & 0x20)
		sample_start(6, 3, 0);

	/* Play electron samples */
	if (data & 0x40)
		sample_start(7, 7, 0);
	if (data & 0x80)
		sample_start(7, 4, 0);
}

void Zektor_AY8910_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	static int soundlatch = 0;
	static int lastdata = 0;
	static int toggle = 0;

	if (data != soundlatch)
	{
		soundlatch = data; toggle = 0; lastdata = data; return;
	}
	else
	{
		if (data == 8 && toggle == 0)
		{
			if (!sample_playing(8)) { sample_start(8, 30, 0); data = 0; toggle = 1; }
		}

		if (data == 9 && toggle == 0)
		{
			if (!sample_playing(9)) { sample_start(8, 31, 0); data = 0; toggle = 1; }
		}
	}
}

void Zektor1_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	data ^= 0xff;

	/* Play fireball sample */
	if (data & 0x02)
		sample_start(0, 19, 0);

	/* Play explosion samples */
	if (data & 0x04)
		sample_start(1, 29, 0);
	if (data & 0x08)
		sample_start(1, 28, 0);
	if (data & 0x10)
		sample_start(1, 27, 0);

	/* Play bounce sample */
	if (data & 0x20)
	{
		if (sample_playing(2))
			sample_stop(2);
		sample_start(2, 20, 0);
	}

	/* Play lazer sample */
	if (data & 0xc0)
	{
		if (sample_playing(3))
			sample_stop(3);
		sample_start(3, 24, 0);
	}
}
void Zektor2_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW)
{
	static int lastdata = 0;

	data ^= 0xff;

	/* Play thrust sample. Looped on the software-mixer path so the release
	   fades to silence (sample_end_mixer) instead of stopping at whatever
	   amplitude the wav holds at its end. */
	if (data & 0x0f)
	{
		if (data != lastdata) { sample_start_mixer(4, 25, 1); lastdata = data; }
	}
	else
	{
		sample_end_mixer(4); lastdata = data;
	}

	/* Play skitter sample */
	if (data & 0x10)
		sample_start(5, 21, 0);

	/* Play eliminator sample */
	if (data & 0x20)
		sample_start(6, 22, 0);

	/* Play electron samples */
	if (data & 0x40)
		sample_start(7, 40, 0);
	if (data & 0x80)
		sample_start(7, 41, 0);
}
