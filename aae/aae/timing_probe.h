// timing_probe.h - optional timing log for measuring emulation drift.
//
// Off unless the environment variable AAE_TIMING_PROBE names a file. Then the
// hooks below write one line per event, timed in CPU 0 cycles on a counter
// that never resets (completed frames' cycles plus the cycles run so far in
// this frame). tools/timing_probe_report.py turns the log into a report.
//
//   F <t> <cycles> <pokey0>   frame end: cycles CPU 0 ran this frame, and the
//                             clocks POKEY 0 was advanced this frame
//   I <t>                     the driver's IRQ/NMI timer fired
//   G <t>                     vector generator started (VGGO)
//   H <t>                     vector generator halted
//   W <t> <reg> <value>       write to POKEY 0
//
// Header-only so it needs no project file changes.
#ifndef AAE_TIMING_PROBE_H
#define AAE_TIMING_PROBE_H

#include <cstdio>
#include <cstdlib>
#include <cstdint>

int get_exact_cyclecount(int cpu);   // cpu_control.cpp

namespace tprobe {

inline FILE*    g_file = nullptr;
inline bool     g_opened = false;
inline uint64_t g_base = 0;          // CPU 0 cycles in completed frames
inline uint64_t g_pokey0 = 0;        // POKEY 0 clocks advanced this frame

inline FILE* file()
{
	if (!g_opened) {
		g_opened = true;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
		const char* path = std::getenv("AAE_TIMING_PROBE");
		if (path && *path) g_file = std::fopen(path, "w");
#ifdef _MSC_VER
#pragma warning(pop)
#endif
	}
	return g_file;
}

inline bool on() { return file() != nullptr; }

inline uint64_t now() { return g_base + (uint64_t)get_exact_cyclecount(0); }

// Driver init strobes the hooks before the CPU cores exist; cpu_run() sets
// this on its first call and nothing is logged before then.
inline bool g_ready = false;

inline void event(char tag)
{
	if (!g_ready) return;
	if (FILE* f = file()) std::fprintf(f, "%c %llu\n", tag, (unsigned long long)now());
}

inline void pokey_write(int chip, int reg, int value)
{
	if (chip != 0 || !g_ready) return;
	if (FILE* f = file())
		std::fprintf(f, "W %llu %d %d\n", (unsigned long long)now(), reg & 0x0F, value & 0xFF);
}

inline void pokey_advance(int chip, uint32_t clocks)
{
	if (chip == 0 && g_opened && g_file) g_pokey0 += clocks;
}

// Call with CPU 0's cycle count for the frame just before it is reset, and
// the value it is about to be reset to (the overshoot carried into the next
// frame). The count started this frame at the previous carry.
inline int g_carry_in = 0;

inline void frame_end(int cpu0_count, int carry_out)
{
	FILE* f = file();
	if (!f) return;
	const int ran = cpu0_count - g_carry_in;
	std::fprintf(f, "F %llu %d %llu\n", (unsigned long long)(g_base + (uint64_t)g_carry_in), ran,
	             (unsigned long long)g_pokey0);
	g_base += (uint64_t)(cpu0_count - carry_out);   // so base + next count is continuous
	g_carry_in = carry_out;
	g_pokey0 = 0;
}

inline void close()
{
	if (g_file) { std::fclose(g_file); g_file = nullptr; }
}

} // namespace tprobe

#endif // AAE_TIMING_PROBE_H
