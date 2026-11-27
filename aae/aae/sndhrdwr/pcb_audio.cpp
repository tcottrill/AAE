// pcb_audio.cpp -- per-PCB POKEY output curves and filters. See pcb_audio.h.
// Design: POKEY_VERSIONS_2026 docs/superpowers/specs/2026-11-22-aae-pcb-audio-design.md
#include "pcb_audio.h"

#include <cmath>
#include <cstring>

namespace {

constexpr double PI = 3.14159265358979323846;

constexpr double parallel(double a, double b) { return a * b / (a + b); }
constexpr double rc_hz(double ohms, double farads) { return 1.0 / (2.0 * PI * ohms * farads); }

constexpr PcbFilterType LP = PcbFilterType::LowPass;
constexpr PcbFilterType HP = PcbFilterType::HighPass;

// ---------------------------------------------------------------------------
// The PCB table. Add a game here when its schematic has been read.
// ---------------------------------------------------------------------------

// Any game without a schematic yet: no board stage, as MAME's default POKEY output
// has no filter. The chip keeps the core's built-in curve and its 20 Hz DC removal,
// so these games sound as they did before this file existed.
constexpr PcbChip CHIP_DEFAULT = { PCB_CURVE_BUILTIN, 1.0, 0, {} };

const PcbAudio BOARD_DEFAULT = {
	"Default", { nullptr }, 4,
	{ CHIP_DEFAULT, CHIP_DEFAULT, CHIP_DEFAULT, CHIP_DEFAULT },
};

const PcbAudio BOARDS[] = {
	// Space Duel, "Option Switch Input And Audio Output". Pin 37 is the inverting
	// input of an LM324 with 1k feedback and +5 V on the other input, so there is
	// no pull-up and the channels' currents add. Peak stage gains as drawn:
	// B3 3.66 V/mA, C/D3 0.80 V/mA.
	// ASSUMED: AAE chip 0 is C/D3 (/I/O0) and chip 1 is B3 (/I/O1). The address
	// decode sheet has not been read.
	{
		"Space Duel", { "spacduel", "spacduel0", "spacduel1" }, 2,
		{
			// C/D3: R50 1k || C32 .22 uF, then C31 .22 uF + R48 3.9k.
			{ PCB_CURVE_LINEAR, 0.796 / 3.663, 2,
			  { { LP, rc_hz(1e3, 0.22e-6) }, { HP, rc_hz(3.9e3, 0.22e-6) } } },
			// B3: C30 .22 uF + R44 100k, R42 1M || C27 .001 uF, R43 1M || C28 .001 uF.
			{ PCB_CURVE_LINEAR, 1.0, 3,
			  { { HP, rc_hz(100e3, 0.22e-6) }, { LP, rc_hz(1e6, 0.001e-6) }, { LP, rc_hz(1e6, 0.001e-6) } } },
		},
	},
	// Asteroids Deluxe. R67 10k to +5 V, and R69 100k into an op-amp input held at
	// +5 V, with C30 .015 uF on the pin. The capacitor is treated as a fixed filter.
	{
		"Asteroids Deluxe", { "astdelux", "astdelux1", "astdelux2" }, 1,
		{
			{ parallel(10e3, 100e3), 1.0, 2,
			  { { LP, rc_hz(parallel(10e3, 100e3), 0.015e-6) }, { HP, 20.0 } } },
		},
	},
};

// ---------------------------------------------------------------------------
// The sink transistors on a pull-up: square law, gate at 5 V.
// ---------------------------------------------------------------------------
constexpr double VDD = 5.0;
constexpr double OVERDRIVE = VDD - 0.79;    // gate minus threshold, fitted to the manual's curve

double sink_shape(double volts)
{
	return volts >= OVERDRIVE ? OVERDRIVE * OVERDRIVE / 2.0
	                          : OVERDRIVE * volts - volts * volts / 2.0;
}

// Amps per weight unit per sink_shape volt^2: the weakest chip datasheet sheet 27
// allows, the 80/10 device (weight 56) pulling a 10k load from 4.75 V to 1.2 V.
// Real readings from a board should replace this.
double strength()
{
	return ((4.75 - 1.2) / 10e3) / (56.0 * sink_shape(1.2));
}

double pin_volts(double weight, double pullup_ohms)
{
	const double a = strength() * pullup_ohms * weight;
	double lo = 0.0, hi = VDD;
	for (int i = 0; i < 60; ++i) {
		const double mid = (lo + hi) / 2.0;
		if (VDD - mid > a * sink_shape(mid)) lo = mid;
		else hi = mid;
	}
	return (lo + hi) / 2.0;
}

} // namespace

const PcbAudio* pcb_audio_find(const char* game)
{
	if (game) {
		for (const PcbAudio& board : BOARDS)
			for (const char* name : board.games)
				if (name && !std::strcmp(name, game))
					return &board;
	}
	return &BOARD_DEFAULT;
}

const PcbChip* pcb_audio_chip(const PcbAudio* board, int index)
{
	if (board && index >= 0 && index < board->num_chips)
		return &board->chip[index];
	return &BOARD_DEFAULT.chip[0];
}

bool pcb_audio_build_curve(const PcbChip* chip, int16_t table[PCB_CURVE_SIZE])
{
	if (chip->pullup_ohms < 0.0)
		return false;
	const int top = PCB_CURVE_SIZE - 1;
	const double full = chip->pullup_ohms > 0.0 ? VDD - pin_volts(top, chip->pullup_ohms) : 0.0;
	for (int i = 0; i <= top; ++i) {
		const double y = chip->pullup_ohms > 0.0
			? (VDD - pin_volts(i, chip->pullup_ohms)) / full
			: (double)i / top;
		table[i] = (int16_t)-(int32_t)(32767.0 * y + 0.5);   // negative-going, as the core's
	}
	return true;
}

void pcb_filter_init(PcbFilterState* state, const PcbChip* chip, double sample_rate)
{
	std::memset(state, 0, sizeof *state);
	state->gain = chip->gain;
	state->num = chip->num_filters;
	for (int i = 0; i < state->num; ++i) {
		double hz = chip->filters[i].hz;
		if (hz > 0.45 * sample_rate) hz = 0.45 * sample_rate;   // keep the corner below Nyquist
		const double k = std::tan(PI * hz / sample_rate);
		PcbFilterSection& s = state->section[i];
		s.a1 = (k - 1.0) / (k + 1.0);
		if (chip->filters[i].type == PcbFilterType::LowPass) {
			s.b0 = k / (1.0 + k);
			s.b1 = s.b0;
		} else {
			s.b0 = 1.0 / (1.0 + k);
			s.b1 = -s.b0;
		}
	}
}

void pcb_filter_run(PcbFilterState* state, int16_t* samples, int count)
{
	for (int n = 0; n < count; ++n) {
		double v = samples[n];
		for (int i = 0; i < state->num; ++i) {
			PcbFilterSection& s = state->section[i];
			double y = s.b0 * v + s.b1 * s.x1 - s.a1 * s.y1;
			if (std::fabs(y) < 1e-12) y = 0.0;      // no denormals during silence
			s.x1 = v;
			s.y1 = y;
			v = y;
		}
		v = std::floor(v * state->gain + 0.5);
		samples[n] = v > 32767.0 ? (int16_t)32767 : v < -32768.0 ? (int16_t)-32768 : (int16_t)v;
	}
}
