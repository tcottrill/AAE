//==============================================================================
// vgmplay_main.cpp -- play a .vgm file's YM2151 commands through AAE's YM2151
// core (ym2151_core.cpp) and the real AAE mixer / audio backend.
//
// Purpose: listen to Galaga '88 / Pac-Mania style music before any Namco
// System 1 driver exists. Usage:
//   aae_vgmplay <file.vgm> [--loops N] [--seconds S]
// Exit 0 on a normal end, 1 on any error (message on stderr).
//
// Timing: the VGM position is kept in 44,100 Hz samples. A write at VGM sample
// v is applied before core sample floor(v * rate / 44100) is rendered, where
// rate = clock / 64 is the chip's native rate. The output is one stereo stream
// at that native rate, (rate / 60) frames per mixer update, paced against
// steady_clock deadlines at 1/60 s.
//==============================================================================
#include "mixer.h"
#include "sys_log.h"
#include "ym2151_core.h"
#include "vgm_reader.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

static bool read_file(const char* path, std::vector<uint8_t>* out)
{
	FILE* f = fopen(path, "rb");
	if (!f) return false;
	uint8_t buf[65536];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
		out->insert(out->end(), buf, buf + n);
	fclose(f);
	return true;
}

static int16_t sat16(int v)
{
	return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}

static int fail(const char* msg)
{
	fprintf(stderr, "aae_vgmplay: %s\n", msg);
	return 1;
}

int main(int argc, char** argv)
{
	const char* path = nullptr;
	int loops = 1;
	double max_seconds = 0.0;   // 0 = no limit

	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--loops") && i + 1 < argc) {
			loops = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
			max_seconds = atof(argv[++i]);
		} else if (argv[i][0] == '-' && argv[i][1] == '-') {
			fprintf(stderr, "aae_vgmplay: unknown option %s\n", argv[i]);
			return 1;
		} else if (!path) {
			path = argv[i];
		} else {
			return fail("more than one input file given");
		}
	}
	if (!path || loops < 1 || max_seconds < 0.0) {
		fprintf(stderr, "usage: aae_vgmplay <file.vgm> [--loops N] [--seconds S]\n");
		return 1;
	}

	std::vector<uint8_t> data;
	if (!read_file(path, &data)) return fail("cannot read input file");

	VgmHeader hdr;
	std::string err;
	if (!vgm_parse_header(data.data(), data.size(), &hdr, &err)) {
		fprintf(stderr, "aae_vgmplay: %s\n", err.c_str());
		return 1;
	}
	if (hdr.ym2151_clock == 0) return fail("no YM2151 in this file");
	// The header parse does not clamp offsets.
	if (hdr.data_offset < 0x40 || hdr.data_offset >= data.size())
		return fail("bad data offset in VGM header");
	if (hdr.loop_offset != 0 &&
	    (hdr.loop_offset < 0x40 || hdr.loop_offset >= data.size()))
		return fail("bad loop offset in VGM header");

	const int clock = (int)hdr.ym2151_clock;
	const int rate = clock / 64;
	const int frames_per_update = rate / 60;
	if (rate <= 0 || frames_per_update <= 0) return fail("bad YM2151 clock");

	// Log to file only: see audiotest_main.cpp (console output would detach stdout on Windows).
	Log::open("vgmplay.log");
	if (mixer_init(44100, 60) == 0) {
		fprintf(stderr, "aae_vgmplay: mixer_init failed - no audio backend?\n");
		Log::close();
		return 1;
	}
	const int ch = mixer_alloc_channel();
	if (ch < 0) {
		mixer_end();
		Log::close();
		return fail("mixer_alloc_channel failed");
	}
	// 2 chips covers the dual-chip flag the reader masks off the clock.
	if (opm_init(2, clock, rate, nullptr) != 0) {
		mixer_end();
		Log::close();
		return fail("opm_init failed");
	}
	stream_start(ch, 0, 16, 60, true);
	// Exact multiple of 60 = frames pushed per update (see ym2151.cpp / exidy440_sound.cpp).
	stream_set_native_rate(ch, frames_per_update * 60);

	printf("aae_vgmplay: %s  YM2151 clock %d Hz, native rate %d Hz, %d frames/update, loops %d\n",
	       path, clock, rate, frames_per_update, loops);

	std::vector<short> pcm((size_t)frames_per_update * 2);
	std::vector<int16_t> lbuf[2], rbuf[2];
	for (int c = 0; c < 2; ++c) {
		lbuf[c].assign((size_t)frames_per_update, 0);
		rbuf[c].assign((size_t)frames_per_update, 0);
	}

	size_t pos = hdr.data_offset;
	uint64_t vt = 0;          // VGM time of the next command, 44.1 kHz samples
	uint64_t core = 0;        // core samples rendered so far
	int plays_done = 0;
	bool ended = false;
	int tail_frames = 60;     // 1 s of release tail after the data ends
	bool parse_error = false;

	using clk = std::chrono::steady_clock;
	const auto t0 = clk::now();
	const auto frame_dur = std::chrono::nanoseconds(1000000000LL / 60);
	auto deadline = t0;
	long frame = 0;
	int peak = 0;
	long last_report = 0;

	while (true) {
		if (max_seconds > 0.0 && (double)frame / 60.0 >= max_seconds) break;
		if (ended && tail_frames-- <= 0) break;

		int filled = 0;
		while (filled < frames_per_update) {
			if (!ended) {
				const uint64_t target = vt * (uint64_t)rate / 44100ULL;
				if (target <= core) {
					VgmEvent ev;
					if (!vgm_next(data.data(), data.size(), hdr.version, &pos, &ev)) {
						parse_error = true;
						ended = true;
						continue;
					}
					if (ev.kind == VgmEvKind::Ym2151Write) {
						opm_write_reg(ev.chip & 1, ev.reg, ev.value);
					} else if (ev.kind == VgmEvKind::Wait) {
						vt += ev.wait_samples;
					} else {   // End
						++plays_done;
						if (hdr.loop_offset != 0 && plays_done < loops)
							pos = hdr.loop_offset;
						else
							ended = true;
					}
					continue;
				}
				uint64_t room = target - core;
				int k = frames_per_update - filled;
				if ((uint64_t)k > room) k = (int)room;
				for (int c = 0; c < 2; ++c)
					opm_update(c, lbuf[c].data() + filled, rbuf[c].data() + filled, k);
				// sum both chips into the interleaved stream
				for (int i = filled; i < filled + k; ++i) {
					pcm[(size_t)i * 2]     = sat16((int)lbuf[0][i] + (int)lbuf[1][i]);
					pcm[(size_t)i * 2 + 1] = sat16((int)rbuf[0][i] + (int)rbuf[1][i]);
				}
				filled += k;
				core += (uint64_t)k;
			} else {
				int k = frames_per_update - filled;
				for (int c = 0; c < 2; ++c)
					opm_update(c, lbuf[c].data() + filled, rbuf[c].data() + filled, k);
				for (int i = filled; i < filled + k; ++i) {
					pcm[(size_t)i * 2]     = sat16((int)lbuf[0][i] + (int)lbuf[1][i]);
					pcm[(size_t)i * 2 + 1] = sat16((int)rbuf[0][i] + (int)rbuf[1][i]);
				}
				filled += k;
				core += (uint64_t)k;
			}
		}

		for (size_t i = 0; i < pcm.size(); ++i) {
			int a = pcm[i] < 0 ? -(int)pcm[i] : (int)pcm[i];
			if (a > peak) peak = a;
		}

		stream_update(ch, pcm.data());
		mixer_update();
		++frame;

		if (frame - last_report >= 60) {
			last_report = frame;
			const double el = std::chrono::duration<double>(clk::now() - t0).count();
			printf("t=%6.1f s  peak=%d\n", el, peak);
			fflush(stdout);
			peak = 0;
		}

		deadline += frame_dur;
		std::this_thread::sleep_until(deadline);
	}

	stream_stop(ch, 0);
	opm_shutdown();
	mixer_end();
	Log::close();

	if (parse_error) return fail("truncated or unrecognised VGM command data");
	return 0;
}
