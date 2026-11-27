// pcb_audio.h -- what each game's PCB does to POKEY's audio pin.
//
// POKEY's AUD pin (37) only sinks current, so the DAC curve depends on what the
// board connects to it, and each board filters the result differently. Those
// are board facts, so they live here and not in the chip core (c012294.c).
//
// To add a game: read its schematic and add one entry to the table at the top
// of pcb_audio.cpp. A game with no entry uses the Default profile.
#ifndef PCB_AUDIO_H
#define PCB_AUDIO_H

#include <cstdint>

constexpr int PCB_CURVE_SIZE = 413;     // the core's summed channel weights, 0..412
constexpr int PCB_MAX_CHIPS = 4;
constexpr int PCB_MAX_FILTERS = 4;
constexpr int PCB_MAX_GAMES = 8;

// PcbChip::pullup_ohms: a resistance to +5 V, or one of these.
constexpr double PCB_CURVE_BUILTIN = -1.0;  // keep the core's curve (2026 Altirra manual)
constexpr double PCB_CURVE_LINEAR = 0.0;    // an op-amp holds the pin, so currents add

enum class PcbFilterType { LowPass, HighPass };

struct PcbFilter {
	PcbFilterType type;
	double hz;
};

struct PcbChip {
	double    pullup_ohms;
	double    gain;         // level relative to the board's loudest chip
	int       num_filters;  // 0 = no board stage: the core keeps its own DC removal
	PcbFilter filters[PCB_MAX_FILTERS];
};

struct PcbAudio {
	const char* name;
	const char* games[PCB_MAX_GAMES];   // AAE driver names, unused slots null
	int         num_chips;
	PcbChip     chip[PCB_MAX_CHIPS];
};

// The profile for an AAE driver name. Never null: unlisted games get Default.
const PcbAudio* pcb_audio_find(const char* game);

// A chip of a profile. An index the profile does not define gets the default chip.
const PcbChip* pcb_audio_chip(const PcbAudio* board, int index);

// Build the chip's level table for ad_pokey_set_dac_table(). Returns false,
// leaving the table alone, when the chip keeps the core's built-in curve.
bool pcb_audio_build_curve(const PcbChip* chip, int16_t table[PCB_CURVE_SIZE]);

struct PcbFilterSection {
	double b0, b1, a1;
	double x1, y1;
};

struct PcbFilterState {
	int              num;
	double           gain;
	PcbFilterSection section[PCB_MAX_FILTERS];
};

void pcb_filter_init(PcbFilterState* state, const PcbChip* chip, double sample_rate);

// Filter a block in place. Splitting a stream into blocks does not change it.
void pcb_filter_run(PcbFilterState* state, int16_t* samples, int count);

#endif // PCB_AUDIO_H
